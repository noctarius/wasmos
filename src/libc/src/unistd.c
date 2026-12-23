/* unistd.c - POSIX file I/O over FS IPC: open/read/write/close/lseek/stat etc.;
 * the FILE streams over them are stream.c.
 * File-descriptor operations funnel through libc_fs_exchange (libc_fs_request
 * for the common two-word answer), which talks to the FS manager service, with
 * the data in a transfer buffer the caller owns. The three standard descriptors are the exception:
 * read on STDIN_FILENO and write on STDOUT_FILENO/STDERR_FILENO go straight to the console host
 * calls and never reach the FS manager. */
#include "fcntl.h"
#include "stdio.h"
#include "string.h"
#include "unistd.h"
#include "wasmos/api.h"
#include "wasmos/ipc.h"
#include "wasmos_driver_abi.h"

#include <stddef.h>
#include <stdint.h>

static int32_t g_fs_reply_endpoint = -1;
static int32_t g_fs_request_id = 1;

static int32_t libc_fs_reply_endpoint(void) {
    if (g_fs_reply_endpoint >= 0) {
        return g_fs_reply_endpoint;
    }

    g_fs_reply_endpoint = wasmos_ipc_create_endpoint();
    return g_fs_reply_endpoint;
}

static int32_t libc_fs_endpoint(void) {
    return wasmos_fs_endpoint();
}

/* Owner-push grant: the client owns `buffer_id` and grants the FS manager R|W
 * over it for one request, returning the borrow_id to ship in arg3. fs-manager
 * reborrows this to the backend and unborrows it before replying, so the
 * client's release() afterwards finds no active borrows. Returns b1 (>0) or <0.
 * TODO: narrow rights per op (READ needs W, WRITE needs R) once profiled. */
static int32_t libc_fs_grant(int32_t buffer_id) {
    return wasmos_xfer_buffer_borrow(
        libc_fs_endpoint(), buffer_id, WASMOS_BUFFER_GRANT_READ | WASMOS_BUFFER_GRANT_WRITE);
}

/* Acquire a per-operation transfer buffer, write the NUL-terminated path into
 * it, and return the buffer_id (or -1). The caller owns the buffer, passes the
 * buffer_id in arg2 of the FS request (the FS side borrows it), and must release
 * it with wasmos_xfer_buffer_release once the reply is received. *out_len is set
 * to the path length (excluding the NUL) for the request's path_len arg. */
static int32_t libc_fs_stage_path(const char* path, size_t* out_len) {
    size_t path_len;
    int32_t bid;

    if (!path) {
        return -1;
    }

    path_len = strlen(path);
    if (path_len == 0 || path_len >= (size_t)wasmos_xfer_buffer_size()) {
        return -1;
    }
    bid = wasmos_xfer_buffer_acquire((int32_t)(path_len + 1u));
    if (bid < 0) {
        return -1;
    }
    if (wasmos_xfer_buffer_write(bid, path, (int32_t)(path_len + 1u), 0) != 0) {
        (void)wasmos_xfer_buffer_release(bid);
        return -1;
    }
    if (out_len) {
        *out_len = path_len;
    }
    return bid;
}

/* Attempts of a request the backend refused as BUSY, one scheduler yield apart.
 *
 * WASMOS_ERR_FS_BUSY means the backend had no free op-context or task slot --
 * abi/errors.yaml marks it retryable for exactly this reason, and fs_wfs raises
 * it from every site where wasmos_async_start cannot get one. It is a transient
 * shortage under concurrent load, not a property of the request, so a client
 * that gives up on it turns someone else's busy moment into its own failure.
 * The bound is a livelock guard, not a latency budget: the backend only has to
 * be scheduled once to free a slot. */
#define LIBC_FS_BUSY_RETRY_LIMIT 256

/* Send an FS IPC request and wait for FS_IPC_RESP; skips unmatched messages.
 *
 * Returns 0 on success and copies the response to *out_reply. On failure
 * returns the PACKED reason the backend sent (a negative WASMOS_ERR_*), never a
 * bare -1: the reason arrives in FS_IPC_ERROR.arg0 and discarding it left every
 * caller reporting "it failed" for a missing file, a full open-file table and a
 * transient slot shortage alike. Callers may still test the result against zero.
 *
 * A BUSY reply is retried here rather than reported, because it says nothing
 * about the request -- see LIBC_FS_BUSY_RETRY_LIMIT.
 *
 * TODO(#673): a synchronous request/reply. Every libc file call blocks here
 * until fs-manager answers and receives nothing else meanwhile; a component that
 * fs-manager waits on cannot use these calls without closing a deadlock loop. */
static int libc_fs_exchange(int32_t type, int32_t arg0, int32_t arg1, int32_t arg2, int32_t arg3,
                            wasmos_ipc_message_t* out_reply) {
    int32_t fs_endpoint = libc_fs_endpoint();
    int32_t reply_endpoint = libc_fs_reply_endpoint();
    wasmos_ipc_message_t reply;
    int32_t request_id;
    int32_t busy_tries = 0;

    if (fs_endpoint < 0 || reply_endpoint < 0) {
        return WASMOS_ERR_FS_NOT_READY;
    }

    for (;;) {
        int32_t send_rc;

        request_id = g_fs_request_id++;
        if (g_fs_request_id < 1) {
            g_fs_request_id = 1;
        }

        /* Retry a full destination queue rather than failing the call. Every
         * service in the tree sends this way; this path did not, so a burst of
         * concurrent FS traffic surfaced as a failed read or write. */
        send_rc = wasmos_ipc_send_retry(
            fs_endpoint, reply_endpoint, type, request_id, arg0, arg1, arg2, arg3, 0);
        if (send_rc != 0) {
            return WASMOS_ERR_FS_BACKEND_IPC;
        }

        for (;;) {
            if (wasmos_ipc_recv_message(reply_endpoint, &reply) < 0) {
                return WASMOS_ERR_FS_BACKEND_IPC;
            }
            /* A reply carrying another request's id is a leftover from a call
             * that already returned; drop it and keep waiting for ours. */
            if (reply.request_id != request_id) {
                continue;
            }
            break;
        }

        if (reply.type == FS_IPC_RESP) {
            break;
        }
        if (reply.arg0 == WASMOS_ERR_FS_BUSY && ++busy_tries < LIBC_FS_BUSY_RETRY_LIMIT) {
            /* Give the backend a chance to retire whatever holds the slot. */
            (void)wasmos_sched_yield();
            continue;
        }
        /* Anything else is the backend's verdict on this request; hand the
         * caller the reason rather than the fact of failure. */
        return (reply.arg0 != 0) ? reply.arg0 : WASMOS_ERR_FS_BACKEND_IPC;
    }
    *out_reply = reply;
    return 0;
}

/* libc_fs_exchange, reporting the response's arg0 and arg1 (either may be
 * NULL). */
static int libc_fs_request(int32_t type, int32_t arg0, int32_t arg1, int32_t arg2, int32_t arg3,
                           int32_t* out_arg0, int32_t* out_arg1) {
    wasmos_ipc_message_t reply;
    const int rc = libc_fs_exchange(type, arg0, arg1, arg2, arg3, &reply);
    if (rc != 0) {
        return rc;
    }
    if (out_arg0) {
        *out_arg0 = reply.arg0;
    }
    if (out_arg1) {
        *out_arg1 = reply.arg1;
    }
    return 0;
}

int open(const char* path, int flags, ...) {
    size_t path_len;
    int32_t fd = -1;
    int32_t bid;
    int32_t b1;
    int rc;
    int access_mode;

    access_mode = flags & (O_WRONLY | O_RDWR);
    if ((flags & ~(O_WRONLY | O_RDWR | O_CREAT | O_APPEND | O_TRUNC | O_NOFOLLOW)) != 0) {
        return -1;
    }
    if (access_mode != O_RDONLY && access_mode != O_WRONLY && access_mode != O_RDWR) {
        return -1;
    }
    if ((flags & (O_APPEND | O_TRUNC)) && access_mode == O_RDONLY) {
        return -1;
    }

    bid = libc_fs_stage_path(path, &path_len);
    if (bid < 0) {
        return -1;
    }
    b1 = libc_fs_grant(bid);
    if (b1 < 0) {
        (void)wasmos_xfer_buffer_release(bid);
        return -1;
    }
    rc = libc_fs_request(FS_IPC_OPEN_REQ, (int32_t)path_len, flags, bid, b1, &fd, NULL);
    (void)wasmos_xfer_buffer_release(bid);
    if (rc != 0) {
        /* The packed reason, not a bare -1: it is already negative, so a caller
         * testing `fd < 0` is unaffected and one that wants to know WHY now can. */
        return (int)rc;
    }
    return (int)fd;
}

ssize_t read(int fd, void* buf, size_t count) {
    uint8_t* dst = (uint8_t*)buf;
    size_t done = 0;
    size_t chunk_max;
    size_t buffer_cap;
    int32_t bid;
    int32_t b1;
    int failed = 0;

    if (!buf) {
        return -1;
    }
    if (count == 0) {
        return 0;
    }
    if (fd == STDIN_FILENO) {
        int32_t got = wasmos_console_read(addr_cast(int32_t, buf), (int32_t)count);
        if (got < 0) {
            return -1;
        }
        return (ssize_t)got;
    }
    if (fd == STDOUT_FILENO || fd == STDERR_FILENO) {
        return -1;
    }

    chunk_max = (size_t)wasmos_xfer_buffer_size();
    if (chunk_max == 0) {
        return -1;
    }
    buffer_cap = count < chunk_max ? count : chunk_max;
    /* Own one buffer and grant the FS manager once; reuse both across the whole
     * chunk loop (no re-grant per chunk). release() at the end cascade-revokes
     * the grant — the client never unborrows. */
    bid = wasmos_xfer_buffer_acquire((int32_t)buffer_cap);
    if (bid < 0) {
        return -1;
    }
    b1 = libc_fs_grant(bid);
    if (b1 < 0) {
        (void)wasmos_xfer_buffer_release(bid);
        return -1;
    }

    while (done < count) {
        size_t chunk = count - done;
        int32_t got = 0;
        if (chunk > chunk_max) {
            chunk = chunk_max;
        }
        if (libc_fs_request(FS_IPC_READ_REQ, fd, (int32_t)chunk, bid, b1, &got, NULL) != 0 ||
            got < 0 || (size_t)got > chunk) {
            failed = 1;
            break;
        }
        if (got == 0) {
            break;
        }
        if (wasmos_xfer_buffer_read(bid, dst + done, got, 0) != 0) {
            failed = 1;
            break;
        }
        done += (size_t)got;
        if ((size_t)got < chunk) {
            break;
        }
    }

    (void)wasmos_xfer_buffer_release(bid);
    if (failed && done == 0) {
        return -1;
    }
    return (ssize_t)done;
}

ssize_t write(int fd, const void* buf, size_t count) {
    const uint8_t* src = (const uint8_t*)buf;
    size_t done = 0;
    size_t chunk_max;
    size_t buffer_cap;
    int32_t bid;
    int32_t b1;
    int failed = 0;

    if (!buf) {
        return -1;
    }
    if (count == 0) {
        return 0;
    }
    if (fd == STDOUT_FILENO || fd == STDERR_FILENO) {
        int32_t wrote = wasmos_console_write(addr_cast(int32_t, buf), (int32_t)count);
        if (wrote < 0) {
            return -1;
        }
        return (ssize_t)count;
    }
    if (fd == STDIN_FILENO) {
        return -1;
    }

    chunk_max = (size_t)wasmos_xfer_buffer_size();
    if (chunk_max == 0) {
        return -1;
    }
    buffer_cap = count < chunk_max ? count : chunk_max;
    /* Own one buffer and grant the FS manager once; reuse both across the whole
     * chunk loop. release() at the end cascade-revokes the grant. */
    bid = wasmos_xfer_buffer_acquire((int32_t)buffer_cap);
    if (bid < 0) {
        return -1;
    }
    b1 = libc_fs_grant(bid);
    if (b1 < 0) {
        (void)wasmos_xfer_buffer_release(bid);
        return -1;
    }

    while (done < count) {
        size_t chunk = count - done;
        int32_t wrote = 0;
        if (chunk > chunk_max) {
            chunk = chunk_max;
        }
        if (wasmos_xfer_buffer_write(bid, src + done, (int32_t)chunk, 0) != 0) {
            failed = 1;
            break;
        }
        if (libc_fs_request(FS_IPC_WRITE_REQ, fd, (int32_t)chunk, bid, b1, &wrote, NULL) != 0 ||
            wrote < 0 || (size_t)wrote > chunk) {
            failed = 1;
            break;
        }
        if (wrote == 0) {
            break;
        }
        done += (size_t)wrote;
        if ((size_t)wrote < chunk) {
            break;
        }
    }

    (void)wasmos_xfer_buffer_release(bid);
    if (failed && done == 0) {
        return -1;
    }
    return (ssize_t)done;
}

int close(int fd) {
    return libc_fs_request(FS_IPC_CLOSE_REQ, fd, 0, 0, 0, NULL, NULL);
}

off_t lseek(int fd, off_t offset, int whence) {
    int32_t result = -1;
    int seek_rc;

    if (offset < (off_t)INT32_MIN || offset > (off_t)INT32_MAX) {
        return (off_t)-1;
    }
    seek_rc = libc_fs_request(FS_IPC_SEEK_REQ, fd, (int32_t)offset, whence, 0, &result, NULL);
    if (seek_rc != 0) {
        /* The packed reason, already negative, rather than a bare -1. */
        return (off_t)seek_rc;
    }
    return (off_t)result;
}

/* STAT `path` with `flags` (FS_PATH_NOFOLLOW or 0) into *st. */
static int libc_fs_stat(const char* path, struct stat* st, int32_t flags) {
    size_t path_len;
    int32_t size = 0;
    int32_t mode = 0;
    int32_t bid;
    int32_t b1;
    int rc;

    if (!path || !st) {
        return -1;
    }

    bid = libc_fs_stage_path(path, &path_len);
    if (bid < 0) {
        return -1;
    }
    b1 = libc_fs_grant(bid);
    if (b1 < 0) {
        (void)wasmos_xfer_buffer_release(bid);
        return -1;
    }
    rc = libc_fs_request(FS_IPC_STAT_REQ, (int32_t)path_len, flags, bid, b1, &size, &mode);
    (void)wasmos_xfer_buffer_release(bid);
    if (rc != 0) {
        return rc;
    }

    st->st_size = (uint32_t)size;
    st->st_mode = (uint32_t)mode;
    return 0;
}

int stat(const char* path, struct stat* st) {
    return libc_fs_stat(path, st, 0);
}

int lstat(const char* path, struct stat* st) {
    return libc_fs_stat(path, st, FS_PATH_NOFOLLOW);
}

int symlink(const char* target, const char* link_path) {
    size_t link_len;
    size_t target_len;
    int32_t bid;
    int32_t b1;
    int rc;

    if (!target || !link_path) {
        return -1;
    }
    link_len = strlen(link_path);
    target_len = strlen(target);
    if (link_len == 0 || target_len == 0) {
        return -1;
    }
    /* The link path at 0 and the target at link_len + 1, each NUL-terminated:
     * FS_IPC_SYMLINK_REQ's layout, which is RENAME's. */
    if (link_len + target_len + 2u > (size_t)wasmos_xfer_buffer_size()) {
        return WASMOS_ERR_FS_PATH_TOO_LONG;
    }
    bid = wasmos_xfer_buffer_acquire((int32_t)(link_len + target_len + 2u));
    if (bid < 0) {
        return bid;
    }
    if (wasmos_xfer_buffer_write(bid, link_path, (int32_t)(link_len + 1u), 0) != 0 ||
        wasmos_xfer_buffer_write(
            bid, target, (int32_t)(target_len + 1u), (int32_t)(link_len + 1u)) != 0) {
        (void)wasmos_xfer_buffer_release(bid);
        return WASMOS_ERR_FS_BUFFER;
    }
    b1 = libc_fs_grant(bid);
    if (b1 < 0) {
        (void)wasmos_xfer_buffer_release(bid);
        return b1;
    }
    rc = libc_fs_request(
        FS_IPC_SYMLINK_REQ, (int32_t)link_len, (int32_t)target_len, bid, b1, NULL, NULL);
    (void)wasmos_xfer_buffer_release(bid);
    return rc;
}

ssize_t readlink(const char* path, char* buf, size_t size) {
    const int32_t cap = wasmos_xfer_buffer_size();
    size_t path_len;
    int32_t len = 0;
    int32_t bid;
    int32_t b1;
    int rc;

    if (!path || !buf || size == 0 || cap <= 0) {
        return -1;
    }
    path_len = strlen(path);
    if (path_len == 0) {
        return -1;
    }
    if (path_len >= (size_t)cap) {
        return WASMOS_ERR_FS_PATH_TOO_LONG;
    }
    /* One buffer of the full transfer size carries the path in and the target
     * out, so every target fs-manager can resolve fits; it is lent R|W, and
     * fs-manager requires the WRITE half. */
    bid = wasmos_xfer_buffer_acquire(cap);
    if (bid < 0) {
        return bid;
    }
    if (wasmos_xfer_buffer_write(bid, path, (int32_t)(path_len + 1u), 0) != 0) {
        (void)wasmos_xfer_buffer_release(bid);
        return WASMOS_ERR_FS_BUFFER;
    }
    b1 = libc_fs_grant(bid);
    if (b1 < 0) {
        (void)wasmos_xfer_buffer_release(bid);
        return b1;
    }
    rc = libc_fs_request(FS_IPC_READLINK_REQ, (int32_t)path_len, cap, bid, b1, &len, NULL);
    if (rc == 0 && (len < 0 || len > cap)) {
        rc = WASMOS_ERR_FS_BACKEND_IPC;
    }
    if (rc == 0) {
        if ((size_t)len > size) {
            len = (int32_t)size;
        }
        if (len > 0 && wasmos_xfer_buffer_read(bid, buf, len, 0) != 0) {
            rc = WASMOS_ERR_FS_BUFFER;
        }
    }
    (void)wasmos_xfer_buffer_release(bid);
    return rc != 0 ? (ssize_t)rc : (ssize_t)len;
}

/* Send a path-only FS request (unlink/mkdir/rmdir): stage the path into an owned
 * buffer, pass its buffer_id in arg2, release after the reply. */
static int libc_fs_path_op(int32_t type, const char* path) {
    size_t path_len;
    int32_t bid;
    int32_t b1;
    int rc;

    bid = libc_fs_stage_path(path, &path_len);
    if (bid < 0) {
        return -1;
    }
    b1 = libc_fs_grant(bid);
    if (b1 < 0) {
        (void)wasmos_xfer_buffer_release(bid);
        return -1;
    }
    rc = libc_fs_request(type, (int32_t)path_len, 0, bid, b1, NULL, NULL);
    (void)wasmos_xfer_buffer_release(bid);
    return rc;
}

int unlink(const char* path) {
    return libc_fs_path_op(FS_IPC_UNLINK_REQ, path);
}

int rename(const char* old_path, const char* new_path) {
    size_t old_len;
    size_t new_len;
    int32_t bid;
    int32_t b1;
    int rc;

    if (!old_path || !new_path) {
        return -1;
    }
    old_len = strlen(old_path);
    new_len = strlen(new_path);
    if (old_len == 0 || new_len == 0) {
        return -1;
    }
    /* Both paths travel in one buffer, each NUL-terminated: source at 0,
     * destination at old_len + 1.  fat_op_rename derives the second offset
     * rather than being told it, so the two cannot disagree. */
    if (old_len + new_len + 2u > (size_t)wasmos_xfer_buffer_size()) {
        return -1;
    }
    bid = wasmos_xfer_buffer_acquire((int32_t)(old_len + new_len + 2u));
    if (bid < 0) {
        return -1;
    }
    if (wasmos_xfer_buffer_write(bid, old_path, (int32_t)(old_len + 1u), 0) != 0 ||
        wasmos_xfer_buffer_write(bid, new_path, (int32_t)(new_len + 1u), (int32_t)(old_len + 1u)) !=
            0) {
        (void)wasmos_xfer_buffer_release(bid);
        return -1;
    }
    b1 = libc_fs_grant(bid);
    if (b1 < 0) {
        (void)wasmos_xfer_buffer_release(bid);
        return -1;
    }
    rc =
        libc_fs_request(FS_IPC_RENAME_REQ, (int32_t)old_len, (int32_t)new_len, bid, b1, NULL, NULL);
    (void)wasmos_xfer_buffer_release(bid);
    return rc;
}

int mkdir(const char* path, mode_t mode) {
    /* TODO: Honor mode bits if WASMOS grows real permission semantics. */
    (void)mode;

    return libc_fs_path_op(FS_IPC_MKDIR_REQ, path);
}

int rmdir(const char* path) {
    return libc_fs_path_op(FS_IPC_RMDIR_REQ, path);
}

ssize_t listdir(char* buf, size_t count) {
    size_t done = 0;
    int32_t cursor = 0;
    int32_t bid;
    int32_t grant;
    int failed = 0;
    const size_t chunk_max = (size_t)wasmos_xfer_buffer_size();

    if (!buf || count == 0 || chunk_max == 0) {
        return -1;
    }
    /* One buffer, lent WRITE once, for every chunk of the listing: fs-manager
     * reborrows it to the backend, which writes whole lines into it. release()
     * at the end revokes the grant. */
    bid = wasmos_xfer_buffer_acquire((int32_t)chunk_max);
    if (bid < 0) {
        return -1;
    }
    grant = libc_fs_grant(bid);
    if (grant < 0) {
        (void)wasmos_xfer_buffer_release(bid);
        return -1;
    }
    for (;;) {
        wasmos_ipc_message_t reply;
        if (libc_fs_exchange(FS_IPC_READDIR_REQ, cursor, (int32_t)chunk_max, bid, grant, &reply) !=
                0 ||
            reply.arg1 < 0 || (size_t)reply.arg1 > chunk_max || reply.arg3 < 0) {
            failed = 1;
            break;
        }
        size_t take = (size_t)reply.arg1;
        if (take > count - 1u - done) {
            take = count - 1u - done;
        }
        if (take > 0 && wasmos_xfer_buffer_read(bid, buf + done, (int32_t)take, 0) != 0) {
            failed = 1;
            break;
        }
        done += take;
        /* Done when the backend says so, or when `buf` is full: the rest of the
         * listing is not asked for. */
        if (reply.arg3 == 0 || done == count - 1u) {
            break;
        }
        cursor = reply.arg3;
    }
    (void)wasmos_xfer_buffer_release(bid);
    if (failed) {
        return -1;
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
        return -1;
    }

    while (pos + 1 < size) {
        unsigned char ch = 0;
        ssize_t rc = read(STDIN_FILENO, &ch, 1u);
        if (rc < 0) {
            s[0] = '\0';
            return -1;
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
