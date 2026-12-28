/* unistd.c - POSIX file I/O on the libsys fs layer: open/read/write/close/
 * lseek/stat etc.; the FILE streams over them are stream.c.
 * Every file call is one request of the libsys fs layer (wasmos/libsys.h,
 * "The libsys fs layer") on libc's own event loop, waited on by polling that
 * loop, so each goes over the loop's fs channel to fs-manager
 * (docs/architecture/33-completion-ports.md, "First User: fs-manager"). The
 * three standard descriptors are the exception: read on STDIN_FILENO and
 * write on STDOUT_FILENO/STDERR_FILENO go straight to the console host calls
 * and never reach the FS manager.
 *
 * Every function here returns its failure as a packed code from
 * abi/errors.yaml (negative), never a bare -1, so a caller testing `< 0` is
 * served as POSIX promises and one that wants the reason has it. */
#include "fcntl.h"
#include "stdio.h"
#include "stdlib.h"
#include "string.h"
#include "unistd.h"
#include "wasmos/api.h"
#include "wasmos/ipc.h"
#include "wasmos/libsys.h"
#include "wasmos_driver_abi.h"

#include <stddef.h>
#include <stdint.h>

/* libc's filesystem client (docs/architecture/14-libsys-and-service-runtime.md,
 * "libc File Calls"): an endpoint libc owns, the libsys event loop over it,
 * and the one request in flight. The loop's fs channel is opened by its first
 * request. The endpoint is libc's alone, so the loop receives nothing but the
 * kernel's hangup of fs-manager, which ends the channel and fails the request
 * in flight with WASMOS_PEER_GONE: a message for any other purpose arrives on
 * an endpoint of the caller's and is never taken here. */
static int32_t g_fs_reply_endpoint = -1;
static wasmos_sys_event_loop_t g_fs_loop;
static uint8_t g_fs_loop_ready;
static wasmos_sys_wasm_fs_request_t g_fs_request;

/* Create the endpoint and the loop on first use. Returns 0, or
 * WASMOS_ERR_FS_NOT_READY when the endpoint or the loop's select set cannot be
 * created: without the set the loop cannot park, and waiting would spin. A
 * failed attempt is made again by the next call; the endpoint is kept. */
static int32_t libc_fs_client_ready(void) {
    if (g_fs_loop_ready) {
        return 0;
    }
    if (g_fs_reply_endpoint < 0) {
        g_fs_reply_endpoint = wasmos_ipc_create_endpoint();
        if (g_fs_reply_endpoint < 0) {
            g_fs_reply_endpoint = -1;
            return WASMOS_ERR_FS_NOT_READY;
        }
    }
    wasmos_sys_event_loop_init(&g_fs_loop, g_fs_reply_endpoint, 1);
    if (g_fs_loop.select_id <= 0) {
        return WASMOS_ERR_FS_NOT_READY;
    }
    g_fs_loop_ready = 1;
    return 0;
}

/* Wait for the request a sender started on g_fs_request (NULL when the record
 * was refused) by polling libc's loop, which parks on its select set (the
 * fs channel's doorbell among it) until something arrives. Returns 0 with the
 * reply in *out_reply (may be NULL), or the packed code the request rejected
 * with: fs-manager's answer, WASMOS_PEER_GONE when fs-manager ends first, the
 * channel open's code. */
static int libc_fs_wait(wasmos_future_t* future, wasmos_ipc_message_t* out_reply) {
    int32_t status = 0;
    uintptr_t value = 0;
    if (!future) {
        return WASMOS_ERR_FS_BAD_ARGS;
    }
    while (!wasmos_future_poll(future, &status, &value)) {
        (void)wasmos_sys_event_loop_poll(&g_fs_loop, 1);
    }
    if (status != 0) {
        return status;
    }
    if (out_reply) {
        *out_reply = *wasmos_sys_wasm_fs_request_reply(&g_fs_request);
    }
    return 0;
}

/* Set up libc's client and name fs-manager's endpoint for a call. Returns the
 * endpoint, or WASMOS_ERR_FS_NOT_READY when there is no fs-manager or the
 * client cannot be set up. */
static int32_t libc_fs_begin(void) {
    const int32_t fs_endpoint = wasmos_fs_endpoint();
    if (fs_endpoint < 0) {
        return WASMOS_ERR_FS_NOT_READY;
    }
    int32_t rc = libc_fs_client_ready();
    if (rc != 0) {
        return rc;
    }
    /* What arrived since the last call -- a hangup -- is delivered first,
     * with nothing in flight to take it. */
    while (wasmos_sys_event_loop_drain(&g_fs_loop, 8) > 0) {
    }
    return fs_endpoint;
}

/* One request of `opcode` with `payload` (doc 33 "Request payloads") and a
 * result of at most `result_max` bytes into `dst`. Returns 0 with the reply in
 * *out_reply, or the packed reason. */
static int libc_fs_call(uint32_t opcode, const void* payload, uint32_t length, void* dst,
                        uint32_t result_max, wasmos_ipc_message_t* out_reply) {
    const int32_t fs_endpoint = libc_fs_begin();
    if (fs_endpoint < 0) {
        return fs_endpoint;
    }
    return libc_fs_wait(
        wasmos_sys_wasm_fs_request_send(
            &g_fs_loop, &g_fs_request, fs_endpoint, opcode, payload, length, dst, result_max),
        out_reply);
}

/* A path request: a wasmos_fs_path_req_t (`flags`, and `second`, a RENAME's
 * destination or a SYMLINK's target, after a NUL) and the path, with a result
 * of at most `result_max` bytes into `dst`. Returns 0 with the reply in
 * *out_reply (may be NULL), or the packed reason: WASMOS_ERR_FS_BAD_ARGS for a
 * NULL or empty path, WASMOS_ERR_FS_PATH_TOO_LONG for paths the request cannot
 * carry. */
static int libc_fs_path_call(uint32_t opcode, const char* path, const char* second, uint32_t flags,
                             void* dst, uint32_t result_max, wasmos_ipc_message_t* out_reply) {
    const size_t len = path ? strlen(path) : 0u;
    const size_t second_len = second ? strlen(second) : 0u;
    if (len == 0u || (second && second_len == 0u)) {
        return WASMOS_ERR_FS_BAD_ARGS;
    }
    const size_t total = sizeof(wasmos_fs_path_req_t) + len + (second ? 1u + second_len : 0u);
    if (total > WASMOS_SYS_FS_CHAN_MAX_REQUEST) {
        return WASMOS_ERR_FS_PATH_TOO_LONG;
    }
    uint8_t* rec = malloc(total);
    if (!rec) {
        return WASMOS_NOMEM;
    }
    const wasmos_fs_path_req_t p = {
        .path_len = (uint32_t)len, .flags = flags, .second_len = (uint32_t)second_len};
    memcpy(rec, &p, sizeof(p));
    memcpy(rec + sizeof(p), path, len);
    if (second) {
        rec[sizeof(p) + len] = 0;
        memcpy(rec + sizeof(p) + len + 1u, second, second_len);
    }
    wasmos_ipc_message_t reply;
    int rc = libc_fs_call(opcode, rec, (uint32_t)total, dst, result_max, &reply);
    free(rec);
    if (rc == 0 && out_reply) {
        *out_reply = reply;
    }
    return rc;
}

/* An fd request (READ's count is in result_max, SEEK's offset and whence in
 * arg1 and arg2). */
static int libc_fs_fd_call(uint32_t opcode, int fd, uint32_t arg1, uint32_t arg2, void* dst,
                           uint32_t result_max, wasmos_ipc_message_t* out_reply) {
    const wasmos_fs_fd_req_t f = {.fd = (uint32_t)fd, .arg1 = arg1, .arg2 = arg2};
    return libc_fs_call(opcode, &f, (uint32_t)sizeof(f), dst, result_max, out_reply);
}

int open(const char* path, int flags, ...) {
    wasmos_ipc_message_t reply;
    int access_mode;
    int rc;

    access_mode = flags & (O_WRONLY | O_RDWR);
    if ((flags & ~(O_WRONLY | O_RDWR | O_CREAT | O_APPEND | O_TRUNC | O_NOFOLLOW)) != 0) {
        return WASMOS_ERR_FS_BAD_ARGS;
    }
    if (access_mode != O_RDONLY && access_mode != O_WRONLY && access_mode != O_RDWR) {
        return WASMOS_ERR_FS_BAD_ARGS;
    }
    if ((flags & (O_APPEND | O_TRUNC)) && access_mode == O_RDONLY) {
        return WASMOS_ERR_FS_BAD_ARGS;
    }
    rc = libc_fs_path_call(FS_IPC_OPEN_REQ, path, NULL, (uint32_t)flags, NULL, 0, &reply);
    if (rc != 0) {
        return rc;
    }
    return (int)reply.arg0;
}

/* read() and write() move at most WASMOS_SYS_FS_IO_MAX bytes per request and
 * go on with the next while each moves all it asked for: a short count is the
 * end of the file or of what a stream has. */
ssize_t read(int fd, void* buf, size_t count) {
    uint8_t* dst = (uint8_t*)buf;
    size_t done = 0;
    int failed = 0;

    if (!buf) {
        return WASMOS_ERR_FS_BAD_ARGS;
    }
    if (count == 0) {
        return 0;
    }
    if (fd == STDIN_FILENO) {
        return (ssize_t)wasmos_console_read(addr_cast(int32_t, buf), (int32_t)count);
    }
    if (fd == STDOUT_FILENO || fd == STDERR_FILENO) {
        return WASMOS_ERR_FS_BAD_FD;
    }
    while (done < count) {
        size_t chunk = count - done;
        wasmos_ipc_message_t reply;
        if (chunk > WASMOS_SYS_FS_IO_MAX) {
            chunk = WASMOS_SYS_FS_IO_MAX;
        }
        const int32_t fs_endpoint = libc_fs_begin();
        if (fs_endpoint < 0) {
            failed = fs_endpoint;
            break;
        }
        failed = libc_fs_wait(
            wasmos_sys_wasm_fs_read_async(
                &g_fs_loop, &g_fs_request, fs_endpoint, fd, dst + done, (int32_t)chunk),
            &reply);
        if (failed == 0 && (reply.arg0 < 0 || (size_t)reply.arg0 > chunk)) {
            failed = WASMOS_ERR_FS_BACKEND_IPC;
        }
        if (failed != 0 || reply.arg0 == 0) {
            break;
        }
        done += (size_t)reply.arg0;
        if ((size_t)reply.arg0 < chunk) {
            break;
        }
    }
    if (failed != 0 && done == 0) {
        return (ssize_t)failed;
    }
    return (ssize_t)done;
}

ssize_t write(int fd, const void* buf, size_t count) {
    const uint8_t* src = (const uint8_t*)buf;
    size_t done = 0;
    int failed = 0;

    if (!buf) {
        return WASMOS_ERR_FS_BAD_ARGS;
    }
    if (count == 0) {
        return 0;
    }
    if (fd == STDOUT_FILENO || fd == STDERR_FILENO) {
        int32_t wrote = wasmos_console_write(addr_cast(int32_t, buf), (int32_t)count);
        if (wrote < 0) {
            return (ssize_t)wrote;
        }
        return (ssize_t)count;
    }
    if (fd == STDIN_FILENO) {
        return WASMOS_ERR_FS_BAD_FD;
    }
    while (done < count) {
        size_t chunk = count - done;
        wasmos_ipc_message_t reply;
        if (chunk > WASMOS_SYS_FS_IO_MAX) {
            chunk = WASMOS_SYS_FS_IO_MAX;
        }
        const int32_t fs_endpoint = libc_fs_begin();
        if (fs_endpoint < 0) {
            failed = fs_endpoint;
            break;
        }
        failed = libc_fs_wait(
            wasmos_sys_wasm_fs_write_async(
                &g_fs_loop, &g_fs_request, fs_endpoint, fd, src + done, (int32_t)chunk),
            &reply);
        if (failed == 0 && (reply.arg0 < 0 || (size_t)reply.arg0 > chunk)) {
            failed = WASMOS_ERR_FS_BACKEND_IPC;
        }
        if (failed != 0 || reply.arg0 == 0) {
            break;
        }
        done += (size_t)reply.arg0;
    }
    if (failed != 0 && done == 0) {
        return (ssize_t)failed;
    }
    return (ssize_t)done;
}

int close(int fd) {
    return libc_fs_fd_call(FS_IPC_CLOSE_REQ, fd, 0, 0, NULL, 0, NULL);
}

off_t lseek(int fd, off_t offset, int whence) {
    wasmos_ipc_message_t reply;
    int rc;

    if (offset < (off_t)INT32_MIN || offset > (off_t)INT32_MAX) {
        return (off_t)WASMOS_ERR_FS_RANGE;
    }
    rc = libc_fs_fd_call(
        FS_IPC_SEEK_REQ, fd, (uint32_t)(int32_t)offset, (uint32_t)whence, NULL, 0, &reply);
    if (rc != 0) {
        return (off_t)rc;
    }
    return (off_t)reply.arg0;
}

/* STAT `path` with `flags` (FS_PATH_NOFOLLOW or 0) into *st. */
static int libc_fs_stat(const char* path, struct stat* st, uint32_t flags) {
    wasmos_ipc_message_t reply;
    int rc;

    if (!path || !st) {
        return WASMOS_ERR_FS_BAD_ARGS;
    }
    rc = libc_fs_path_call(FS_IPC_STAT_REQ, path, NULL, flags, NULL, 0, &reply);
    if (rc != 0) {
        return rc;
    }
    st->st_size = (uint32_t)reply.arg0;
    st->st_mode = (uint32_t)reply.arg1;
    return 0;
}

int stat(const char* path, struct stat* st) {
    return libc_fs_stat(path, st, 0);
}

int lstat(const char* path, struct stat* st) {
    return libc_fs_stat(path, st, FS_PATH_NOFOLLOW);
}

int symlink(const char* target, const char* link_path) {
    if (!target || !link_path) {
        return WASMOS_ERR_FS_BAD_ARGS;
    }
    return libc_fs_path_call(FS_IPC_SYMLINK_REQ, link_path, target, 0, NULL, 0, NULL);
}

/* The longest path fs-manager resolves, its FSMGR_PATH_MAX: a link target
 * read in full fits, so a target longer than `size` is truncated as POSIX
 * asks rather than refused RESULT_TOO_LARGE. */
#define LIBC_FS_PATH_MAX 1024u

ssize_t readlink(const char* path, char* buf, size_t size) {
    wasmos_ipc_message_t reply;
    char* target;
    int rc;

    if (!path || !buf || size == 0) {
        return WASMOS_ERR_FS_BAD_ARGS;
    }
    target = malloc(LIBC_FS_PATH_MAX);
    if (!target) {
        return WASMOS_NOMEM;
    }
    rc = libc_fs_path_call(FS_IPC_READLINK_REQ, path, NULL, 0, target, LIBC_FS_PATH_MAX, &reply);
    if (rc == 0 && (reply.arg0 < 0 || (uint32_t)reply.arg0 > LIBC_FS_PATH_MAX)) {
        rc = WASMOS_ERR_FS_BACKEND_IPC;
    }
    int32_t len = rc == 0 ? reply.arg0 : 0;
    if (rc == 0) {
        if ((size_t)len > size) {
            len = (int32_t)size;
        }
        memcpy(buf, target, (size_t)len);
    }
    free(target);
    return rc != 0 ? (ssize_t)rc : (ssize_t)len;
}

int unlink(const char* path) {
    return libc_fs_path_call(FS_IPC_UNLINK_REQ, path, NULL, 0, NULL, 0, NULL);
}

int rename(const char* old_path, const char* new_path) {
    if (!old_path || !new_path) {
        return WASMOS_ERR_FS_BAD_ARGS;
    }
    return libc_fs_path_call(FS_IPC_RENAME_REQ, old_path, new_path, 0, NULL, 0, NULL);
}

int mkdir(const char* path, mode_t mode) {
    /* TODO: Honor mode bits if WASMOS grows real permission semantics. */
    (void)mode;

    return libc_fs_path_call(FS_IPC_MKDIR_REQ, path, NULL, 0, NULL, 0, NULL);
}

int rmdir(const char* path) {
    return libc_fs_path_call(FS_IPC_RMDIR_REQ, path, NULL, 0, NULL, 0, NULL);
}

ssize_t listdir(char* buf, size_t count) {
    size_t done = 0;
    uint32_t cursor = 0;
    int failed = 0;

    if (!buf || count == 0) {
        return WASMOS_ERR_FS_BAD_ARGS;
    }
    /* Each READDIR writes whole lines of the working directory's listing
     * straight into the rest of `buf`; the cursor says where the next
     * starts. */
    while (done < count - 1u) {
        wasmos_ipc_message_t reply;
        const wasmos_fs_readdir_req_t r = {.cursor = cursor};
        size_t room = count - 1u - done;
        if (room > WASMOS_SYS_FS_IO_MAX) {
            room = WASMOS_SYS_FS_IO_MAX;
        }
        failed = libc_fs_call(
            FS_IPC_READDIR_REQ, &r, (uint32_t)sizeof(r), buf + done, (uint32_t)room, &reply);
        if (failed == 0 && (reply.arg1 < 0 || (size_t)reply.arg1 > room || reply.arg3 < 0)) {
            failed = WASMOS_ERR_FS_BACKEND_IPC;
        }
        if (failed != 0) {
            break;
        }
        done += (size_t)reply.arg1;
        /* Done when the backend says so; a chunk that brought nothing while
         * the listing goes on means the next line does not fit. */
        if (reply.arg3 == 0 || reply.arg1 == 0) {
            break;
        }
        cursor = (uint32_t)reply.arg3;
    }
    if (failed != 0) {
        return (ssize_t)failed;
    }
    buf[done] = '\0';
    return (ssize_t)done;
}

int getchar(void) {
    unsigned char ch = 0;
    ssize_t rc = read(STDIN_FILENO, &ch, 1u);

    if (rc <= 0) {
        return EOF;
    }
    return (int)ch;
}

int putchar(int ch) {
    unsigned char out = (unsigned char)ch;
    ssize_t rc = write(STDOUT_FILENO, &out, 1u);

    if (rc != 1) {
        return EOF;
    }
    return (int)out;
}

int readline(char* s, int size) {
    int pos = 0;

    if (!s || size <= 1) {
        return WASMOS_ERR_FS_BAD_ARGS;
    }

    while (pos + 1 < size) {
        unsigned char ch = 0;
        ssize_t rc = read(STDIN_FILENO, &ch, 1u);
        if (rc < 0) {
            s[0] = '\0';
            return (int)rc;
        }
        if (rc == 0) {
            break;
        }
        s[pos++] = (char)ch;
        if (ch == '\n') {
            break;
        }
    }
    s[pos] = '\0';
    return pos;
}

int remove(const char* path) {
    return unlink(path);
}

/* The host call takes a non-negative i32 of milliseconds, so a longer request is
 * slept in chunks of at most INT32_MAX ms (about 24.8 days). */
static void libc_sleep_ms(uint64_t ms) {
    do {
        const int32_t chunk = ms > (uint64_t)INT32_MAX ? INT32_MAX : (int32_t)ms;
        (void)wasmos_sched_sleep_ms(chunk);
        ms -= (uint64_t)chunk;
    } while (ms > 0u);
}

unsigned int sleep(unsigned int seconds) {
    libc_sleep_ms((uint64_t)seconds * 1000u);
    return 0;
}

int usleep(useconds_t usec) {
    libc_sleep_ms(((uint64_t)usec + 999u) / 1000u);
    return 0;
}
