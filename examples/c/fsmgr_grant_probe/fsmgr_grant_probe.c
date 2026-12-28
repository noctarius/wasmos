/* fsmgr_grant_probe - fs-manager reads and writes only a buffer the requester
 * itself lent it (tests/test_fsmgr_client_grant.py).
 *
 * Two roles, each a separate instance started from the shell:
 *
 *   fsmgr_grant_probe lender <tag> <ms>
 *       Fills a transfer buffer of its own with a marker, lends it to
 *       fs-manager READ|WRITE, prints "[fgp] lender <tag> bid=<id>
 *       borrow=<id>", and after
 *       <ms> milliseconds reports whether the marker is still whole
 *       ("[fgp] lender <tag> intact" or "... altered at=<n>").
 *
 *   fsmgr_grant_probe attack <bid> <borrow> <op>
 *       Sends fs-manager the request <op> naming transfer buffer <bid> -- not
 *       its own, and never lent by this instance -- where the request carries
 *       its buffer, and the lender's grant <borrow> where it carries a grant,
 *       and prints "[fgp] attack <op> refused" when fs-manager
 *       answers WASMOS_ERR_FS_NOT_LENT, "[fgp] attack <op> served type=<t>
 *       arg0=<n>" for any other answer, or "[fgp] attack <op> no-reply" when
 *       none comes within PROBE_REPLY_MS. <op> is one of mounts (QUERY_MOUNTS),
 *       listopen (LIST_OPEN), chdir (CHDIR), mountwait (MOUNT_WAIT), mount
 *       (MOUNT), umount (UNMOUNT), fdread (READ on an fd of its own, into
 *       <bid>) or fdwrite (WRITE on an fd of its own, out of <bid>). The fd
 *       ops open PROBE_READ_PATH or PROBE_WRITE_PATH first, through libc.
 *
 * Regression: #1172 -- fs-manager wrote QUERY_MOUNTS, LIST_OPEN and CHDIR
 * answers into, and read MOUNT_WAIT, LIST_OPEN, CHDIR, MOUNT and UNMOUNT
 * requests out of, whatever buffer a request named, through any client's
 * grant it held. The fd ops guard client_grant_ok, which READ and WRITE on an
 * fd pass. */
#include <stdint.h>

#include "fcntl.h"
#include "stdio.h"
#include "string.h"
#include "unistd.h"
#include "wasmos/api.h"
#include "wasmos/libsys.h"
#include "wasmos/startup.h"
#include "wasmos_driver_abi.h"

#define PROBE_BUFFER_BYTES 4096u
#define PROBE_MARKER 0x4Du /* 'M': a path or descriptor of it names nothing */
/* How long an attack waits for fs-manager's answer; a request fs-manager
 * defers (MOUNT_WAIT of a path never mounted) has none. */
#define PROBE_REPLY_MS 3000
#define PROBE_POLL_MS 100
/* Bytes an attack names: within the lender's buffer, and a path length every
 * path request accepts. */
#define PROBE_NAMED_BYTES 16
/* The files the fd ops open: one any app may read, and one on the writable
 * /user volume, unlinked afterwards. */
#define PROBE_READ_PATH "/boot/examples/fsmgr_grant_probe.wap"
#define PROBE_WRITE_PATH "/user/fgp_copy.bin"

static uint32_t parse_u32(const char* s) {
    uint32_t v = 0;
    while (s && *s >= '0' && *s <= '9') {
        v = v * 10u + (uint32_t)(*s - '0');
        ++s;
    }
    return v;
}

static int run_lender(const char* tag, int32_t ms) {
    static uint8_t page[PROBE_BUFFER_BYTES];
    int32_t fs = wasmos_fs_endpoint();
    int32_t bid = wasmos_xfer_buffer_acquire((int32_t)PROBE_BUFFER_BYTES);
    int32_t borrow;

    if (fs < 0 || bid < 0) {
        printf("[fgp] lender %s no buffer or fs-manager\n", tag);
        return 1;
    }
    memset(page, PROBE_MARKER, sizeof(page));
    if (wasmos_xfer_buffer_write(bid, page, (int32_t)PROBE_BUFFER_BYTES, 0) != 0) {
        printf("[fgp] lender %s could not fill\n", tag);
        return 1;
    }
    borrow =
        wasmos_xfer_buffer_borrow(fs, bid, WASMOS_BUFFER_GRANT_READ | WASMOS_BUFFER_GRANT_WRITE);
    if (borrow <= 0) {
        printf("[fgp] lender %s could not lend\n", tag);
        return 1;
    }
    printf("[fgp] lender %s bid=%d borrow=%d\n", tag, (int)bid, (int)borrow);
    (void)wasmos_sched_sleep_ms(ms);
    memset(page, 0, sizeof(page));
    if (wasmos_xfer_buffer_read(bid, page, (int32_t)PROBE_BUFFER_BYTES, 0) != 0) {
        printf("[fgp] lender %s read back failed\n", tag);
        return 1;
    }
    for (uint32_t i = 0; i < PROBE_BUFFER_BYTES; ++i) {
        if (page[i] != PROBE_MARKER) {
            printf("[fgp] lender %s altered at=%u\n", tag, (unsigned)i);
            return 0;
        }
    }
    printf("[fgp] lender %s intact\n", tag);
    return 0;
}

static wasmos_wasm_runtime_t g_runtime;
static wasmos_sys_event_loop_t g_loop;

typedef struct {
    int started;
    const char* op;
    int32_t bid;
    int32_t borrow;
    int32_t fd;
    wasmos_sys_wasm_ipc_future_t call;
} attack_t;

/* The request <op> as fs-manager's protocol carries it, naming `bid`. */
static int attack_message(const attack_t* a, int32_t* type, int32_t args[4]) {
    args[0] = 0;
    args[1] = 0;
    args[2] = 0;
    args[3] = 0;
    if (strcmp(a->op, "mounts") == 0) {
        *type = FSMGR_IPC_QUERY_MOUNTS_REQ;
        args[2] = a->bid;
    } else if (strcmp(a->op, "listopen") == 0) {
        *type = FSMGR_IPC_LIST_OPEN_REQ;
        args[0] = a->bid;
        args[2] = (int32_t)sizeof(wasmos_fsmgr_list_open_desc_t);
    } else if (strcmp(a->op, "mountwait") == 0) {
        *type = FSMGR_IPC_MOUNT_WAIT_REQ;
        args[0] = a->bid;
        args[2] = (int32_t)sizeof(wasmos_fsmgr_mount_wait_desc_t);
    } else if (strcmp(a->op, "chdir") == 0) {
        *type = FS_IPC_CHDIR_REQ;
        args[0] = PROBE_NAMED_BYTES;
        args[2] = a->bid;
    } else if (strcmp(a->op, "mount") == 0) {
        *type = FSMGR_IPC_MOUNT_REQ;
        args[0] = PROBE_NAMED_BYTES;
        args[2] = a->bid;
    } else if (strcmp(a->op, "umount") == 0) {
        *type = FSMGR_IPC_UNMOUNT_REQ;
        args[0] = PROBE_NAMED_BYTES;
        args[2] = a->bid;
    } else if (strcmp(a->op, "fdread") == 0 || strcmp(a->op, "fdwrite") == 0) {
        *type = a->op[2] == 'r' ? FS_IPC_READ_REQ : FS_IPC_WRITE_REQ;
        args[0] = a->fd;
        args[1] = PROBE_NAMED_BYTES;
        args[2] = a->bid;
        args[3] = a->borrow;
    } else {
        return 0;
    }
    return 1;
}

static int32_t attack_task(void* user, uintptr_t* out_value) {
    attack_t* a = (attack_t*)user;
    uintptr_t v = 0;

    if (out_value) {
        *out_value = 0;
    }
    if (!a->started) {
        int32_t type = 0;
        int32_t args[4];
        if (!attack_message(a, &type, args)) {
            printf("[fgp] attack %s unknown\n", a->op);
            return 2;
        }
        a->started = 1;
        wasmos_sys_wasm_ipc_future_init(&a->call, 0, 0);
        if (!wasmos_sys_wasm_ipc_future_send(&g_loop,
                                             &a->call,
                                             wasmos_fs_endpoint(),
                                             g_loop.receiver_endpoint,
                                             type,
                                             args[0],
                                             args[1],
                                             args[2],
                                             args[3],
                                             0)) {
            printf("[fgp] attack %s not sent\n", a->op);
            return 1;
        }
    }
    if (wasmos_future_await(&a->call.future, &v) == WASMOS_WASM_AWAIT_PENDING) {
        return WASMOS_WASM_TASK_YIELDED;
    }
    const wasmos_ipc_message_t* reply = wasmos_sys_wasm_ipc_future_reply(&a->call);
    if (!reply) {
        printf("[fgp] attack %s no-reply\n", a->op);
    } else if (reply->type == FS_IPC_ERROR && reply->arg0 == (int32_t)WASMOS_ERR_FS_NOT_LENT) {
        printf("[fgp] attack %s refused\n", a->op);
    } else {
        printf("[fgp] attack %s served type=0x%x arg0=%d\n",
               a->op,
               (unsigned)reply->type,
               (int)reply->arg0);
    }
    return 0;
}

/* Close the fd op's file, and take the copy off /user. */
static void attack_cleanup(const attack_t* a) {
    if (a->fd >= 0) {
        (void)close(a->fd);
    }
    if (strcmp(a->op, "fdwrite") == 0) {
        (void)unlink(PROBE_WRITE_PATH);
    }
}

static int run_attack(int32_t bid, int32_t borrow, const char* op) {
    static attack_t a;
    wasmos_wasm_coroutine_t task;
    int32_t status = 0;
    int32_t reply_endpoint = wasmos_ipc_create_endpoint();

    if (reply_endpoint < 0) {
        printf("[fgp] attack %s no endpoint\n", op);
        return 1;
    }
    memset(&a, 0, sizeof(a));
    a.op = op;
    a.bid = bid;
    a.borrow = borrow;
    a.fd = -1;
    if (strcmp(op, "fdread") == 0) {
        a.fd = open(PROBE_READ_PATH, O_RDONLY);
    } else if (strcmp(op, "fdwrite") == 0) {
        a.fd = open(PROBE_WRITE_PATH, O_WRONLY | O_CREAT | O_TRUNC, 0644);
    }
    if ((op[0] == 'f' && op[1] == 'd') && a.fd < 0) {
        printf("[fgp] attack %s open failed: %d\n", op, (int)a.fd);
        return 1;
    }
    wasmos_wasm_runtime_init(&g_runtime);
    wasmos_sys_event_loop_init(&g_loop, reply_endpoint, 0x5400);
    g_loop.poll_timeout_ms = PROBE_POLL_MS;
    memset(&task, 0, sizeof(task));
    if (!wasmos_async_start(&g_runtime, &task, attack_task, &a)) {
        printf("[fgp] attack %s task did not start\n", op);
        return 1;
    }
    for (int32_t waited = 0; waited <= PROBE_REPLY_MS; waited += PROBE_POLL_MS) {
        (void)wasmos_wasm_coroutine_run_budget(&g_runtime, 32u);
        if (task.state == WASMOS_WASM_COROUTINE_DEAD) {
            int rc = wasmos_wasm_coroutine_join(&task, &status) == 0 ? status : 1;
            attack_cleanup(&a);
            return rc;
        }
        (void)wasmos_sys_event_loop_poll(&g_loop, 8);
    }
    printf("[fgp] attack %s no-reply\n", op);
    attack_cleanup(&a);
    return 0;
}

int main(int argc, char** argv) {
    if (argc >= 4 && strcmp(argv[1], "lender") == 0) {
        return run_lender(argv[2], (int32_t)parse_u32(argv[3]));
    }
    if (argc >= 5 && strcmp(argv[1], "attack") == 0) {
        return run_attack((int32_t)parse_u32(argv[2]), (int32_t)parse_u32(argv[3]), argv[4]);
    }
    printf("usage: fsmgr_grant_probe lender <tag> <ms> | attack <bid> <borrow> <op>\n");
    return 2;
}
