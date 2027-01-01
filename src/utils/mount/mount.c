/* mount.c - report the VFS namespace, or add a filesystem to it.
 *
 *   mount
 *   mount -t <type> [-o ro] <path> [source]
 *
 * With no operands, prints fs-manager's mount table: one line per mount, giving
 * the absolute path it occupies and the filesystem serving it, plus the PCI
 * address, class and unit of the block device behind a disk-backed one. The table
 * is fs-manager's and is asked for whole (FSMGR_IPC_QUERY_MOUNTS_REQ) rather than
 * assembled here, so what this prints is what routing actually uses -- a listing
 * built from any other source could disagree with it.
 *
 * With `-t`, asks fs-manager to place a filesystem (FSMGR_IPC_MOUNT_REQ). The
 * request carries a `key=value` DESCRIPTOR rather than packed arguments, because
 * what a filesystem needs in order to be placed differs per type.
 *
 * `source` names the volume for a type that has a device (`fat`, `wfs`), by its
 * canonical block id as `blkinfo` prints it -- `block:ata:0p1`. It is REQUIRED
 * for those types and refused for `tmpfs`, which has no device: a mount that
 * picked its own volume would not be the one that was asked for, and there would
 * be no way to find out which one it got.
 *
 * `-o ro` places the filesystem read-only: the descriptor carries `ro=1`, and
 * fs-manager refuses it for a type whose backend has no read-only mode
 * (fs.MOUNT_FSTYPE; docs/architecture/18-filesystem-stack.md, "Read-Only
 * Mounts").
 *
 * On success the mount is already in the table, so a following `mount` shows it.
 *
 * The listing travels in a transfer buffer this tool OWNS and grants fs-manager
 * WRITE, which is the owner-push shape every buffer-carrying request uses: the
 * client of an exchange owns the buffer and the server is a transient grantee
 * (docs/architecture/12-dma-transfers.md).
 *
 * Each request is a future on one task, sent on a libsys event loop: this tool
 * adds no synchronous request/reply (AGENTS.md, #139). The future is rejected
 * when fs-manager ends before answering (the IPC-future bridge awaits the
 * endpoint each request goes to, docs/architecture/32-coroutines-futures-
 * promises.md §51) or has not answered within the request's bound, so a shell
 * running `mount` in the foreground always gets its prompt back (#1251).
 *
 * Failures print the error's SYMBOLIC name ("fs.NO_BACKEND"), not its
 * description: the descriptions in abi/errors.yaml are reference documentation
 * several sentences long, which is not a shell message.
 */
#include <stdint.h>

#include "stdio.h"
#include "string.h"
#include "wasmos/api.h"
#include "wasmos/ipc.h"
#include "wasmos/libsys.h"
#include "wasmos/startup.h"

/* Largest listing accepted in one reply. fs-manager assembles the table into a
 * buffer of its own before writing it out, and refusing to grow past that
 * costs nothing: a bigger buffer here would be written short anyway. */
#define MOUNT_LISTING_MAX 512

/* Longest descriptor built here. fs-manager refuses a longer one
 * (FSMGR_MOUNT_DESC_MAX), so a descriptor that does not fit is refused here
 * rather than sent cut: a cut descriptor could lose `ro=1` or name another
 * path. */
#define MOUNT_DESC_MAX 256

#define MOUNT_EXIT_OK 0
#define MOUNT_EXIT_USAGE 1
#define MOUNT_EXIT_FAILED 2

/* How long each request may go unanswered. fs-manager answers a listing at
 * once, from its own table; a mount only once the backend has registered or its
 * FSMGR_MOUNT_TIMEOUT_MS (15 s) bound has passed, so the mount bound lies
 * beyond that one. */
#define MOUNT_QUERY_TIMEOUT_MS 5000
#define MOUNT_PLACE_TIMEOUT_MS 20000

enum {
    MOUNT_PC_START = 0,
    MOUNT_PC_ANSWERED,
};

/* One request to fs-manager and its answer. */
typedef struct {
    uint32_t pc;
    int32_t fs_endpoint;
    int32_t type;
    int32_t arg0;
    int32_t arg1;
    int32_t arg2;
    int32_t arg3;
    int32_t timeout_ms;
    wasmos_sys_timer_t deadline;
    wasmos_sys_wasm_ipc_future_t ipc;
    wasmos_ipc_message_t reply;
} mount_req_t;

static wasmos_wasm_runtime_t g_runtime;
static wasmos_sys_event_loop_t g_loop;
static int32_t g_reply_endpoint = -1;

static void fail(const char* what, int32_t code) {
    printf("mount: %s: %s\n", what, wasmos_error_code_name((wasmos_error_code_t)code));
}

static void usage(void) {
    puts("usage: mount");
    puts("       mount -t <tmpfs|fat|wfs> [-o ro] <path> [source]");
}

/* Copy the next whitespace-delimited token out of `args` starting at *pos.
 * Returns 0 when none is left, -1 when the token does not fit. */
static int next_token(const char* args, uint32_t* pos, char* out, uint32_t out_cap) {
    uint32_t i = *pos;
    uint32_t n = 0;

    while (args[i] == ' ' || args[i] == '\t') {
        i++;
    }
    if (args[i] == '\0') {
        *pos = i;
        return 0;
    }
    while (args[i] != '\0' && args[i] != ' ' && args[i] != '\t') {
        if (n + 1u >= out_cap) {
            *pos = i;
            return -1;
        }
        out[n++] = args[i++];
    }
    out[n] = '\0';
    *pos = i;
    return 1;
}

/* The request's task: send it as a future and keep the answer. A stackless
 * task re-enters from the top, so its resume point lives in the record. */
static int32_t mount_task(void* user, uintptr_t* out_value) {
    mount_req_t* r = (mount_req_t*)user;
    const wasmos_ipc_message_t* reply;

    if (out_value) {
        *out_value = 0;
    }
    if (r->pc == MOUNT_PC_START) {
        wasmos_future_t* f;
        uintptr_t v = 0;
        wasmos_sys_wasm_ipc_future_init(&r->ipc, 0, 0);
        f = wasmos_sys_wasm_ipc_future_send(&g_loop,
                                            &r->ipc,
                                            r->fs_endpoint,
                                            g_reply_endpoint,
                                            r->type,
                                            r->arg0,
                                            r->arg1,
                                            r->arg2,
                                            r->arg3,
                                            0);
        r->pc = MOUNT_PC_ANSWERED;
        if (!f) {
            return WASMOS_ERR_FS_BACKEND_IPC;
        }
        if (wasmos_future_await(f, &v) == WASMOS_WASM_AWAIT_PENDING) {
            return WASMOS_WASM_TASK_YIELDED;
        }
    }
    if (r->ipc.future.state == WASMOS_FUTURE_FAILED) {
        return r->ipc.future.status < 0 ? r->ipc.future.status : WASMOS_ERR_FS_BACKEND_IPC;
    }
    reply = wasmos_sys_wasm_ipc_future_reply(&r->ipc);
    if (!reply) {
        return WASMOS_ERR_FS_BACKEND_IPC;
    }
    r->reply = *reply;
    return 0;
}

/* The request's deadline passed (its loop timer, armed once when the request
 * starts): a future still waiting is rejected WASMOS_TIMEOUT. Messages that
 * arrive meanwhile do not move the deadline. */
static void mount_on_deadline(void* user) {
    mount_req_t* r = (mount_req_t*)user;
    wasmos_sys_wasm_ipc_future_cancel(&r->ipc, WASMOS_TIMEOUT);
}

/* Send one request to fs-manager and wait for its answer in r->reply, at most
 * r->timeout_ms from the start. Each poll parks on the loop's select set until
 * a message arrives or the deadline timer is due (the loop has one; main
 * refuses to run without it). Returns 0 on an answer, or the packed code of
 * the failure: fs-manager's end (WASMOS_PEER_GONE), no answer by the deadline
 * (WASMOS_TIMEOUT), or a send that could not go out. */
static int32_t mount_request(mount_req_t* r) {
    wasmos_wasm_coroutine_t task;
    int32_t rc;
    memset(&task, 0, sizeof(task));
    r->pc = MOUNT_PC_START;
    rc =
        wasmos_sys_event_loop_add_timer(&g_loop, &r->deadline, r->timeout_ms, mount_on_deadline, r);
    if (rc != 0) {
        return rc;
    }
    if (!wasmos_async_start(&g_runtime, &task, mount_task, r)) {
        wasmos_sys_event_loop_cancel_timer(&g_loop, &r->deadline);
        return WASMOS_ERR_FS_BACKEND_IPC;
    }
    for (;;) {
        int32_t status = 0;
        (void)wasmos_wasm_coroutine_run_budget(&g_runtime, 32u);
        if (task.state == WASMOS_WASM_COROUTINE_DEAD) {
            wasmos_sys_event_loop_cancel_timer(&g_loop, &r->deadline);
            return wasmos_wasm_coroutine_join(&task, &status);
        }
        (void)wasmos_sys_event_loop_poll(&g_loop, 8);
    }
}

/* Send one FSMGR_IPC_MOUNT_REQ carrying `desc`.
 *
 * The descriptor travels in a buffer this tool OWNS and grants fs-manager READ,
 * the same owner-push shape the listing path uses in the other direction. */
static int do_mount(int32_t fs_endpoint, const char* desc) {
    mount_req_t req;
    int32_t len = (int32_t)strlen(desc);
    int32_t bid;
    int32_t grant;
    int32_t rc;

    bid = wasmos_xfer_buffer_acquire(len);
    if (bid < 0) {
        fail("buffer", bid);
        return MOUNT_EXIT_FAILED;
    }
    if (wasmos_xfer_buffer_write(bid, (const uint8_t*)desc, len, 0) != 0) {
        (void)wasmos_xfer_buffer_release(bid);
        fail("buffer", WASMOS_ERR_FS_BUFFER);
        return MOUNT_EXIT_FAILED;
    }
    grant = wasmos_xfer_buffer_borrow(fs_endpoint, bid, WASMOS_BUFFER_GRANT_READ);
    if (grant < 0) {
        (void)wasmos_xfer_buffer_release(bid);
        fail("grant", grant);
        return MOUNT_EXIT_FAILED;
    }
    memset(&req, 0, sizeof(req));
    req.fs_endpoint = fs_endpoint;
    req.type = FSMGR_IPC_MOUNT_REQ;
    req.arg0 = len;
    req.arg2 = bid;
    req.arg3 = grant;
    req.timeout_ms = MOUNT_PLACE_TIMEOUT_MS;
    rc = mount_request(&req);
    /* Releasing the buffer this tool owns tears the grant down with it. */
    (void)wasmos_xfer_buffer_release(bid);
    if (rc != 0) {
        fail("mount", rc);
        return MOUNT_EXIT_FAILED;
    }
    if ((int32_t)req.reply.type != FSMGR_IPC_MOUNT_RESP || req.reply.arg0 != 0) {
        int32_t code = req.reply.arg0 != 0 ? req.reply.arg0 : (int32_t)WASMOS_ERR_FS_BACKEND_IPC;
        fail("mount", code);
        return MOUNT_EXIT_FAILED;
    }
    /* The pid is the driver serving the mount, which is what `ps` shows and what
     * an unmount later quiesces. */
    printf("mount: mounted, driver pid %d\n", (int)req.reply.arg1);
    return MOUNT_EXIT_OK;
}

int main(void) {
    char args[MOUNT_DESC_MAX];
    char desc[MOUNT_DESC_MAX];
    char token[128];
    char type[16];
    char path[128];
    char src[128];
    uint32_t pos = 0;
    int read_only = 0;
    char listing[MOUNT_LISTING_MAX];
    mount_req_t req;
    int32_t fs_endpoint;
    int32_t bid;
    int32_t grant;
    int32_t rc;
    int32_t len;

    args[0] = '\0';
    type[0] = '\0';
    path[0] = '\0';
    src[0] = '\0';
    (void)wasmos_startup_args(args, sizeof(args));

    /* `-t <type>` first, then an optional `-o ro`, then the path, then an
     * optional source. The flags are accepted only before the operands. */
    while (next_token(args, &pos, token, sizeof(token)) == 1) {
        if (type[0] == '\0' && path[0] == '\0' && strcmp(token, "-t") == 0) {
            if (next_token(args, &pos, type, sizeof(type)) != 1) {
                usage();
                return MOUNT_EXIT_USAGE;
            }
            continue;
        }
        if (type[0] != '\0' && path[0] == '\0' && strcmp(token, "-o") == 0) {
            if (next_token(args, &pos, token, sizeof(token)) != 1 || strcmp(token, "ro") != 0) {
                usage();
                return MOUNT_EXIT_USAGE;
            }
            read_only = 1;
            continue;
        }
        if (type[0] == '\0') {
            usage();
            return MOUNT_EXIT_USAGE;
        }
        if (path[0] == '\0') {
            str_copy(path, sizeof(path), token);
            continue;
        }
        if (src[0] == '\0') {
            str_copy(src, sizeof(src), token);
            continue;
        }
        usage();
        return MOUNT_EXIT_USAGE;
    }
    if (type[0] != '\0' && path[0] == '\0') {
        usage();
        return MOUNT_EXIT_USAGE;
    }

    if (type[0] != '\0') {
        const int n = snprintf(desc,
                               sizeof(desc),
                               "type=%s mount=%s%s%s%s",
                               type,
                               path,
                               src[0] != '\0' ? " source=" : "",
                               src,
                               read_only ? " ro=1" : "");
        if (n < 0 || (uint32_t)n >= sizeof(desc)) {
            fail("descriptor", WASMOS_ERR_FS_PATH_TOO_LONG);
            return MOUNT_EXIT_FAILED;
        }
    }

    g_reply_endpoint = wasmos_ipc_create_endpoint();
    if (g_reply_endpoint < 0) {
        fail("endpoint", g_reply_endpoint);
        return MOUNT_EXIT_FAILED;
    }
    fs_endpoint = wasmos_fs_endpoint();
    if (fs_endpoint < 0) {
        puts("mount: no filesystem service");
        return MOUNT_EXIT_FAILED;
    }
    wasmos_wasm_runtime_init(&g_runtime);
    wasmos_sys_event_loop_init(&g_loop, g_reply_endpoint, 0x4d00);
    /* Without a select set a poll cannot park, and the wait would spin
     * (docs/architecture/14-libsys-and-service-runtime.md, "Polling"). */
    if (g_loop.select_id < 0) {
        fail("event loop", WASMOS_ERR_LIBSYS_NO_SELECT_SET);
        return MOUNT_EXIT_FAILED;
    }

    if (type[0] != '\0') {
        return do_mount(fs_endpoint, desc);
    }

    bid = wasmos_xfer_buffer_acquire((int32_t)sizeof(listing));
    if (bid < 0) {
        fail("buffer", bid);
        return MOUNT_EXIT_FAILED;
    }
    /* WRITE, not READ: fs-manager is the one filling this buffer. */
    grant = wasmos_xfer_buffer_borrow(fs_endpoint, bid, WASMOS_BUFFER_GRANT_WRITE);
    if (grant < 0) {
        (void)wasmos_xfer_buffer_release(bid);
        fail("grant", grant);
        return MOUNT_EXIT_FAILED;
    }
    memset(&req, 0, sizeof(req));
    req.fs_endpoint = fs_endpoint;
    req.type = FSMGR_IPC_QUERY_MOUNTS_REQ;
    req.arg2 = bid;
    req.arg3 = grant;
    req.timeout_ms = MOUNT_QUERY_TIMEOUT_MS;
    rc = mount_request(&req);
    /* The grant is torn down by releasing the buffer this tool owns; a client
     * never unborrows a grant it lent (the borrower would have to). */
    if (rc != 0) {
        (void)wasmos_xfer_buffer_release(bid);
        fail("query", rc);
        return MOUNT_EXIT_FAILED;
    }
    if ((int32_t)req.reply.type != FSMGR_IPC_QUERY_MOUNTS_RESP) {
        (void)wasmos_xfer_buffer_release(bid);
        fail("query", req.reply.arg0 != 0 ? req.reply.arg0 : (int32_t)WASMOS_ERR_FS_BACKEND_IPC);
        return MOUNT_EXIT_FAILED;
    }
    len = req.reply.arg0;
    if (len <= 0 || len >= (int32_t)sizeof(listing)) {
        (void)wasmos_xfer_buffer_release(bid);
        puts("mount: empty listing");
        return MOUNT_EXIT_FAILED;
    }
    if (wasmos_xfer_buffer_read(bid, listing, len, 0) != 0) {
        (void)wasmos_xfer_buffer_release(bid);
        fail("read", WASMOS_ERR_FS_BUFFER);
        return MOUNT_EXIT_FAILED;
    }
    (void)wasmos_xfer_buffer_release(bid);
    listing[len] = '\0';
    /* Already newline-terminated per line by fs-manager; printed verbatim so the
     * shell shows the table exactly as the service reports it. */
    printf("%s", listing);
    return MOUNT_EXIT_OK;
}
