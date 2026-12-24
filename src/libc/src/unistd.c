/* unistd.c - POSIX file I/O over FS IPC: open/read/write/close/lseek/stat etc.;
 * the FILE streams over them are stream.c.
 * File-descriptor operations funnel through libc_fs_exchange (libc_fs_request
 * for the common two-word answer), which talks to the FS manager service, with
 * the data in a transfer buffer the caller owns. The three standard descriptors are the exception:
 * read on STDIN_FILENO and write on STDOUT_FILENO/STDERR_FILENO go straight to the console host
 * calls and never reach the FS manager.
 *
 * Every function here returns its failure as a packed code from
 * abi/errors.yaml (negative), never a bare -1, so a caller testing `< 0` is
 * served as POSIX promises and one that wants the reason has it. */
#include "fcntl.h"
#include "stdio.h"
#include "string.h"
#include "unistd.h"
#include "wasmos/api.h"
#include "wasmos/ipc.h"
#include "wasmos/libsys.h"
#include "wasmos_driver_abi.h"

#include <stddef.h>
#include <stdint.h>

/* libc's filesystem client (docs/architecture/14-libsys-and-service-runtime.md,
 * "libc File Calls"): an endpoint libc owns, the libsys event loop over it, and
 * the one FS request in flight. The endpoint is libc's alone, so the loop
 * receives nothing but fs-manager's answers and the kernel's hangup of it: a
 * message for any other purpose arrives on an endpoint of the caller's and is
 * never taken here. */
static int32_t g_fs_reply_endpoint = -1;
static wasmos_sys_event_loop_t g_fs_loop;
static uint8_t g_fs_loop_ready;
static wasmos_sys_wasm_fs_request_t g_fs_request;
/* &g_fs_request while a call waits for its answer, NULL between calls. */
static wasmos_sys_wasm_fs_request_t* g_fs_in_flight;

/* fs-manager ended (WASMOS_IPC_HANGUP naming it in arg0, from the kernel): the
 * request waiting on it is rejected with WASMOS_PEER_GONE, as its answer cannot
 * come. A hangup delivered between calls finds nothing in flight. */
static void libc_fs_on_hangup(void* user, const wasmos_ipc_message_t* msg) {
    (void)user;
    if (g_fs_in_flight && (int32_t)msg->arg0 == g_fs_in_flight->fs_endpoint) {
        wasmos_sys_wasm_ipc_future_cancel(&g_fs_in_flight->ipc, WASMOS_PEER_GONE);
    }
}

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
    if (g_fs_loop.select_id <= 0 ||
        wasmos_sys_event_register(&g_fs_loop, WASMOS_IPC_HANGUP, libc_fs_on_hangup, 0) != 0) {
        return WASMOS_ERR_FS_NOT_READY;
    }
    g_fs_loop_ready = 1;
    return 0;
}

static int32_t libc_fs_endpoint(void) {
    return wasmos_fs_endpoint();
}

/* Owner-push grant: the client owns `buffer_id` and grants the FS manager R|W
 * over it for one request, returning the borrow_id to ship in arg3. fs-manager
 * reborrows this to the backend and unborrows it before replying, so the
 * client's release() afterwards finds no active borrows. Returns b1 (>0) or the
 * borrow's negative code.
 * TODO: narrow rights per op (READ needs W, WRITE needs R) once profiled. */
static int32_t libc_fs_grant(int32_t buffer_id) {
    return wasmos_xfer_buffer_borrow(
        libc_fs_endpoint(), buffer_id, WASMOS_BUFFER_GRANT_READ | WASMOS_BUFFER_GRANT_WRITE);
}

/* Acquire a per-operation transfer buffer, write the NUL-terminated path into
 * it, and return the buffer_id, or WASMOS_ERR_FS_BAD_ARGS for a NULL or empty
 * path, WASMOS_ERR_FS_PATH_TOO_LONG for one the buffer cannot hold, the
 * acquire's code, or WASMOS_ERR_FS_BUFFER when the path cannot be written. The
 * caller owns the buffer, passes the buffer_id in arg2 of the FS request (the
 * FS side borrows it), and must release it with wasmos_xfer_buffer_release once
 * the reply is received. *out_len is set to the path length (excluding the
 * NUL) for the request's path_len arg. */
static int32_t libc_fs_stage_path(const char* path, size_t* out_len) {
    size_t path_len;
    int32_t bid;

    if (!path) {
        return WASMOS_ERR_FS_BAD_ARGS;
    }

    path_len = strlen(path);
    if (path_len == 0) {
        return WASMOS_ERR_FS_BAD_ARGS;
    }
    if (path_len >= (size_t)wasmos_xfer_buffer_size()) {
        return WASMOS_ERR_FS_PATH_TOO_LONG;
    }
    bid = wasmos_xfer_buffer_acquire((int32_t)(path_len + 1u));
    if (bid < 0) {
        return bid;
    }
    if (wasmos_xfer_buffer_write(bid, path, (int32_t)(path_len + 1u), 0) != 0) {
        (void)wasmos_xfer_buffer_release(bid);
        return WASMOS_ERR_FS_BUFFER;
    }
    if (out_len) {
        *out_len = path_len;
    }
    return bid;
}

/* Send an FS IPC request and wait for its FS_IPC_RESP.
 *
 * The request is a libsys FS request future (wasmos_sys_wasm_fs_request_t,
 * docs/architecture/32-coroutines-futures-promises.md, section 51) sent from
 * libc's endpoint, and the call waits for it by polling libc's loop, which
 * parks on the loop's select set until a message arrives. The future keeps the
 * exchange's rules: a WASMOS_ERR_FS_BUSY answer says nothing about the request
 * and is sent again, a yield apart (WASMOS_SYS_FS_BUSY_RETRY_LIMIT tries); an
 * answer carrying another request's id is a leftover of a call that already
 * returned and settles nothing. A send that finds fs-manager's queue full
 * rejects the future with WASMOS_FULL; the request is then sent again from
 * this wait loop, a yield apart -- never from inside a loop callback -- up to
 * WASMOS_SYS_FS_SEND_RETRY_LIMIT sends.
 *
 * Before each send the endpoint awaits fs-manager (wasmos_ipc_peer_await), so
 * the kernel reports fs-manager's end even when it never answered this
 * endpoint (docs/architecture/09-process-and-ipc.md, "Peer Hangup").
 *
 * Returns 0 and copies the response to *out_reply. On failure returns the
 * PACKED reason (a negative WASMOS_ERR_*), never a bare -1: the code an
 * FS_IPC_ERROR carries (BUSY once the retries are spent), WASMOS_PEER_GONE when
 * fs-manager has ended or ends before it answers (a send that finds its
 * endpoint gone included), WASMOS_ERR_FS_BACKEND_IPC for a send that failed
 * otherwise, a queue still full after the last send, or an answer that is
 * neither, WASMOS_ERR_FS_NOT_READY when there is no fs-manager or libc's
 * client cannot be set up. */
static int libc_fs_exchange(int32_t type, int32_t arg0, int32_t arg1, int32_t arg2, int32_t arg3,
                            wasmos_ipc_message_t* out_reply) {
    const int32_t fs_endpoint = libc_fs_endpoint();
    wasmos_future_t* future;
    int32_t status = 0;
    uintptr_t value = 0;
    int32_t rc;

    if (fs_endpoint < 0) {
        return WASMOS_ERR_FS_NOT_READY;
    }
    rc = libc_fs_client_ready();
    if (rc != 0) {
        return rc;
    }
    /* What arrived since the last call -- an answer to a request that already
     * returned, a hangup -- is delivered first, with nothing in flight to take
     * it. */
    while (wasmos_sys_event_loop_drain(&g_fs_loop, 8) > 0) {
    }
    if (wasmos_ipc_peer_await(g_fs_reply_endpoint, fs_endpoint) == WASMOS_NOENT) {
        return WASMOS_PEER_GONE;
    }
    for (int32_t sends = 1;; ++sends) {
        wasmos_sys_wasm_fs_request_init(&g_fs_request);
        future = wasmos_sys_wasm_fs_request_send(&g_fs_loop,
                                                 &g_fs_request,
                                                 fs_endpoint,
                                                 g_fs_reply_endpoint,
                                                 type,
                                                 arg0,
                                                 arg1,
                                                 arg2,
                                                 arg3,
                                                 0);
        if (!future) {
            return WASMOS_ERR_FS_BACKEND_IPC;
        }
        g_fs_in_flight = &g_fs_request;
        while (!wasmos_future_poll(future, &status, &value)) {
            (void)wasmos_sys_event_loop_poll(&g_fs_loop, 1);
        }
        g_fs_in_flight = 0;
        if (status != WASMOS_FULL) {
            break;
        }
        if (sends >= WASMOS_SYS_FS_SEND_RETRY_LIMIT) {
            return WASMOS_ERR_FS_BACKEND_IPC;
        }
        /* fs-manager's queue was full: it is given a turn before the send. */
        (void)wasmos_sched_yield();
    }
    if (status != 0) {
        return status;
    }
    *out_reply = *wasmos_sys_wasm_fs_request_reply(&g_fs_request);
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
        return WASMOS_ERR_FS_BAD_ARGS;
    }
    if (access_mode != O_RDONLY && access_mode != O_WRONLY && access_mode != O_RDWR) {
        return WASMOS_ERR_FS_BAD_ARGS;
    }
    if ((flags & (O_APPEND | O_TRUNC)) && access_mode == O_RDONLY) {
        return WASMOS_ERR_FS_BAD_ARGS;
    }

    bid = libc_fs_stage_path(path, &path_len);
    if (bid < 0) {
        return bid;
    }
    b1 = libc_fs_grant(bid);
    if (b1 < 0) {
        (void)wasmos_xfer_buffer_release(bid);
        return b1;
    }
    rc = libc_fs_request(FS_IPC_OPEN_REQ, (int32_t)path_len, flags, bid, b1, &fd, NULL);
    (void)wasmos_xfer_buffer_release(bid);
    if (rc != 0) {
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
    int32_t failed = 0;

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

    chunk_max = (size_t)wasmos_xfer_buffer_size();
    if (chunk_max == 0) {
        return WASMOS_ERR_FS_BUFFER;
    }
    buffer_cap = count < chunk_max ? count : chunk_max;
    /* Own one buffer and grant the FS manager once; reuse both across the whole
     * chunk loop (no re-grant per chunk). release() at the end cascade-revokes
     * the grant — the client never unborrows. */
    bid = wasmos_xfer_buffer_acquire((int32_t)buffer_cap);
    if (bid < 0) {
        return bid;
    }
    b1 = libc_fs_grant(bid);
    if (b1 < 0) {
        (void)wasmos_xfer_buffer_release(bid);
        return b1;
    }

    while (done < count) {
        size_t chunk = count - done;
        int32_t got = 0;
        if (chunk > chunk_max) {
            chunk = chunk_max;
        }
        failed = libc_fs_request(FS_IPC_READ_REQ, fd, (int32_t)chunk, bid, b1, &got, NULL);
        if (failed == 0 && (got < 0 || (size_t)got > chunk)) {
            failed = WASMOS_ERR_FS_BACKEND_IPC;
        }
        if (failed != 0 || got == 0) {
            break;
        }
        if (wasmos_xfer_buffer_read(bid, dst + done, got, 0) != 0) {
            failed = WASMOS_ERR_FS_BUFFER;
            break;
        }
        done += (size_t)got;
        if ((size_t)got < chunk) {
            break;
        }
    }

    (void)wasmos_xfer_buffer_release(bid);
    if (failed != 0 && done == 0) {
        return (ssize_t)failed;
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
    int32_t failed = 0;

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

    chunk_max = (size_t)wasmos_xfer_buffer_size();
    if (chunk_max == 0) {
        return WASMOS_ERR_FS_BUFFER;
    }
    buffer_cap = count < chunk_max ? count : chunk_max;
    /* Own one buffer and grant the FS manager once; reuse both across the whole
     * chunk loop. release() at the end cascade-revokes the grant. */
    bid = wasmos_xfer_buffer_acquire((int32_t)buffer_cap);
    if (bid < 0) {
        return bid;
    }
    b1 = libc_fs_grant(bid);
    if (b1 < 0) {
        (void)wasmos_xfer_buffer_release(bid);
        return b1;
    }

    while (done < count) {
        size_t chunk = count - done;
        int32_t wrote = 0;
        if (chunk > chunk_max) {
            chunk = chunk_max;
        }
        if (wasmos_xfer_buffer_write(bid, src + done, (int32_t)chunk, 0) != 0) {
            failed = WASMOS_ERR_FS_BUFFER;
            break;
        }
        failed = libc_fs_request(FS_IPC_WRITE_REQ, fd, (int32_t)chunk, bid, b1, &wrote, NULL);
        if (failed == 0 && (wrote < 0 || (size_t)wrote > chunk)) {
            failed = WASMOS_ERR_FS_BACKEND_IPC;
        }
        if (failed != 0 || wrote == 0) {
            break;
        }
        done += (size_t)wrote;
        if ((size_t)wrote < chunk) {
            break;
        }
    }

    (void)wasmos_xfer_buffer_release(bid);
    if (failed != 0 && done == 0) {
        return (ssize_t)failed;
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
        return (off_t)WASMOS_ERR_FS_RANGE;
    }
    seek_rc = libc_fs_request(FS_IPC_SEEK_REQ, fd, (int32_t)offset, whence, 0, &result, NULL);
    if (seek_rc != 0) {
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
        return WASMOS_ERR_FS_BAD_ARGS;
    }

    bid = libc_fs_stage_path(path, &path_len);
    if (bid < 0) {
        return bid;
    }
    b1 = libc_fs_grant(bid);
    if (b1 < 0) {
        (void)wasmos_xfer_buffer_release(bid);
        return b1;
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
        return WASMOS_ERR_FS_BAD_ARGS;
    }
    link_len = strlen(link_path);
    target_len = strlen(target);
    if (link_len == 0 || target_len == 0) {
        return WASMOS_ERR_FS_BAD_ARGS;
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

    if (!path || !buf || size == 0) {
        return WASMOS_ERR_FS_BAD_ARGS;
    }
    if (cap <= 0) {
        return WASMOS_ERR_FS_BUFFER;
    }
    path_len = strlen(path);
    if (path_len == 0) {
        return WASMOS_ERR_FS_BAD_ARGS;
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
        return bid;
    }
    b1 = libc_fs_grant(bid);
    if (b1 < 0) {
        (void)wasmos_xfer_buffer_release(bid);
        return b1;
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
        return WASMOS_ERR_FS_BAD_ARGS;
    }
    old_len = strlen(old_path);
    new_len = strlen(new_path);
    if (old_len == 0 || new_len == 0) {
        return WASMOS_ERR_FS_BAD_ARGS;
    }
    /* Both paths travel in one buffer, each NUL-terminated: source at 0,
     * destination at old_len + 1.  fat_op_rename derives the second offset
     * rather than being told it, so the two cannot disagree. */
    if (old_len + new_len + 2u > (size_t)wasmos_xfer_buffer_size()) {
        return WASMOS_ERR_FS_PATH_TOO_LONG;
    }
    bid = wasmos_xfer_buffer_acquire((int32_t)(old_len + new_len + 2u));
    if (bid < 0) {
        return bid;
    }
    if (wasmos_xfer_buffer_write(bid, old_path, (int32_t)(old_len + 1u), 0) != 0 ||
        wasmos_xfer_buffer_write(bid, new_path, (int32_t)(new_len + 1u), (int32_t)(old_len + 1u)) !=
            0) {
        (void)wasmos_xfer_buffer_release(bid);
        return WASMOS_ERR_FS_BUFFER;
    }
    b1 = libc_fs_grant(bid);
    if (b1 < 0) {
        (void)wasmos_xfer_buffer_release(bid);
        return b1;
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
    int32_t failed = 0;
    const size_t chunk_max = (size_t)wasmos_xfer_buffer_size();

    if (!buf || count == 0) {
        return WASMOS_ERR_FS_BAD_ARGS;
    }
    if (chunk_max == 0) {
        return WASMOS_ERR_FS_BUFFER;
    }
    /* One buffer, lent WRITE once, for every chunk of the listing: fs-manager
     * reborrows it to the backend, which writes whole lines into it. release()
     * at the end revokes the grant. */
    bid = wasmos_xfer_buffer_acquire((int32_t)chunk_max);
    if (bid < 0) {
        return bid;
    }
    grant = libc_fs_grant(bid);
    if (grant < 0) {
        (void)wasmos_xfer_buffer_release(bid);
        return grant;
    }
    for (;;) {
        wasmos_ipc_message_t reply;
        failed =
            libc_fs_exchange(FS_IPC_READDIR_REQ, cursor, (int32_t)chunk_max, bid, grant, &reply);
        if (failed == 0 && (reply.arg1 < 0 || (size_t)reply.arg1 > chunk_max || reply.arg3 < 0)) {
            failed = WASMOS_ERR_FS_BACKEND_IPC;
        }
        if (failed != 0) {
            break;
        }
        size_t take = (size_t)reply.arg1;
        if (take > count - 1u - done) {
            take = count - 1u - done;
        }
        if (take > 0 && wasmos_xfer_buffer_read(bid, buf + done, (int32_t)take, 0) != 0) {
            failed = WASMOS_ERR_FS_BUFFER;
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
