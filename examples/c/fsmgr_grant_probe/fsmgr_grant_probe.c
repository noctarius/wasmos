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
 *       and prints "[fgp] attack <op> refused" when fs-manager answers
 *       WASMOS_ERR_FS_NOT_LENT, "[fgp] attack <op> refused-unauthorized" when
 *       it answers WASMOS_ERR_FS_NOT_AUTHORIZED, "[fgp] attack <op> served
 *       type=<t> arg0=<n>" for any other answer, or "[fgp] attack <op>
 *       no-reply" when none comes within PROBE_REPLY_MS. <op> is one of
 *       mounts (QUERY_MOUNTS), listopen (LIST_OPEN), chdir (CHDIR), mountwait
 *       (MOUNT_WAIT), mount (MOUNT), umount (UNMOUNT), fdread (READ on an fd
 *       of its own, into <bid>), fdwrite (WRITE on an fd of its own, out of
 *       <bid>) -- each a plain-IPC request -- or, on a completion channel of
 *       its own, chanwrite (WRITE on an fd of its own, out of <bid> as the
 *       record's data buffer) or chanread (READ on an fd of its own into
 *       PROBE_CHAN_READ_BYTES of <bid> as the record's attached result
 *       target). A channel op prints "refused" for WASMOS_ERR_FS_NOT_LENT or
 *       WASMOS_ERR_CHAN_NOT_LENT and "served status=<name>" for anything
 *       else. The fd ops open PROBE_READ_PATH or PROBE_WRITE_PATH first,
 *       through libc. fs-manager serves FS_IPC_* as plain IPC to the process
 *       manager alone, so chdir, fdread and fdwrite are refused before any
 *       buffer is looked at.
 *
 * chanread's client library cannot attach a buffer the probe does not own:
 * attaching lends the buffer to the service, which the kernel refuses. The
 * probe's channel client therefore runs over the WASM kernel ops with
 * `borrow` and `unborrow` answering for <bid> without the kernel, so the
 * record names <bid> as an attached target as a client writing its SQ
 * without the library would.
 *
 *   fsmgr_grant_probe waits <n>
 *       Lends fs-manager READ one buffer of its own holding <n> MOUNT_WAIT
 *       descriptors, each for a path nothing mounts (/fgp-never-<i>), sends
 *       the <n> requests as plain IPC from an endpoint of its own, and after
 *       PROBE_REPLY_MS prints "[fgp] waits n=<n> refused=<r> other=<o>": the
 *       answers WASMOS_ERR_FS_NO_CLIENT_SLOT refused, and any other answer.
 *       A held wait has no answer, so a table that holds every wait reports
 *       refused=0 other=0. The waits end with the probe's process.
 *
 * Regression: #1172 -- fs-manager wrote QUERY_MOUNTS, LIST_OPEN and CHDIR
 * answers into, and read MOUNT_WAIT, LIST_OPEN, CHDIR, MOUNT and UNMOUNT
 * requests out of, whatever buffer a request named, through any client's
 * grant it held. chanwrite and chanread guard the lent checks a channel
 * WRITE's data buffer and a channel READ's attached target pass
 * (xfer_buffer_lent_borrow against the channel's client). */
#include <stdint.h>

#include "fcntl.h"
#include "stdio.h"
#include "string.h"
#include "unistd.h"
#include "wasmos/api.h"
#include "wasmos/chan.h"
#include "wasmos/ipc.h"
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
#define PROBE_READ_PATH "/examples/probes/fsmgr_grant_probe.wap"
#define PROBE_WRITE_PATH "/user/fgp_copy.bin"
/* chanwrite's channel: no result buffer, records of a WRITE header. */
#define PROBE_CHAN_SQ_BYTES 1024u
#define PROBE_CHAN_CQ_ENTRIES 4u
#define PROBE_CHAN_INLINE 64u
#define PROBE_CHAN_MAX_REQUEST 256u
/* chanread's target: above PROBE_CHAN_INLINE, so the library sends it as an
 * attached target rather than inline, and within the lender's buffer. */
#define PROBE_CHAN_READ_BYTES 1024u
/* The borrow id chanread's kernel ops report for attaching <bid>: never sent
 * to the kernel. */
#define PROBE_FAKE_BORROW 0x7ffff001u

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
    } else if (reply->type == FS_IPC_ERROR &&
               reply->arg0 == (int32_t)WASMOS_ERR_FS_NOT_AUTHORIZED) {
        printf("[fgp] attack %s refused-unauthorized\n", a->op);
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
    if (strcmp(a->op, "fdwrite") == 0 || strcmp(a->op, "chanwrite") == 0) {
        (void)unlink(PROBE_WRITE_PATH);
    }
}

/* chanwrite and chanread: the probe's own channel to fs.vfs, apart from
 * libc's. */
static wasmos_sys_chan_client_t g_cl;
static wasmos_sys_chan_t g_chan;
static int g_chan_ended;
static int32_t g_chan_status;
static uint32_t g_fake_bid;
static wasmos_sys_chan_kops_t g_kops;

static int32_t fake_borrow(void* k, uint32_t grantee_ep, uint32_t buffer_id, uint32_t flags) {
    if (g_fake_bid != 0u && buffer_id == g_fake_bid) {
        return (int32_t)PROBE_FAKE_BORROW;
    }
    return wasmos_sys_chan_kops_wasm.borrow(k, grantee_ep, buffer_id, flags);
}

static int32_t fake_unborrow(void* k, uint32_t borrow_id) {
    if (borrow_id == PROBE_FAKE_BORROW) {
        return 0;
    }
    return wasmos_sys_chan_kops_wasm.unborrow(k, borrow_id);
}

static void chan_on_done(void* user, wasmos_sys_chan_op_t* op) {
    (void)user;
    g_chan_status = op->status;
    g_chan_ended = 1;
}

static void chan_on_open(void* user, int32_t status) {
    const attack_t* a = (const attack_t*)user;
    if (status == 0 && strcmp(a->op, "chanwrite") == 0) {
        wasmos_fs_write_req_t req;
        req.fd = (uint32_t)a->fd;
        req.length = PROBE_NAMED_BYTES;
        req.data_buffer_id = (uint32_t)a->bid;
        req.data_offset = 0;
        status = wasmos_sys_chan_submit_cb(
            &g_chan, 0, FS_IPC_WRITE_REQ, &req, sizeof(req), 0, PROBE_REPLY_MS, 0, chan_on_done, 0);
    } else if (status == 0) {
        wasmos_fs_fd_req_t req;
        wasmos_sys_chan_target_t t;
        memset(&req, 0, sizeof(req));
        memset(&t, 0, sizeof(t));
        req.fd = (uint32_t)a->fd;
        t.buffer_id = (uint32_t)a->bid;
        t.capacity = PROBE_CHAN_READ_BYTES;
        t.rights = WASMOS_SYS_CHAN_WRITE;
        status = wasmos_sys_chan_attach_buffer(
            &g_chan, (uint32_t)a->bid, PROBE_BUFFER_BYTES, WASMOS_SYS_CHAN_WRITE);
        if (status == 0) {
            status = wasmos_sys_chan_submit_to_cb(&g_chan,
                                                  0,
                                                  FS_IPC_READ_REQ,
                                                  &req,
                                                  sizeof(req),
                                                  &t,
                                                  PROBE_REPLY_MS,
                                                  0,
                                                  chan_on_done,
                                                  0);
        }
    }
    if (status != 0) {
        g_chan_status = status;
        g_chan_ended = 1;
    }
}

/* Open a channel to fs.vfs and submit the channel op naming `a->bid`; prints
 * the attack's line as attack_task does. */
static int run_chan_attack(attack_t* a) {
    static const wasmos_sys_chan_params_t params = {PROBE_CHAN_SQ_BYTES,
                                                    PROBE_CHAN_CQ_ENTRIES,
                                                    PROBE_CHAN_INLINE,
                                                    PROBE_CHAN_MAX_REQUEST,
                                                    0u,
                                                    0u};
    const int32_t endpoint = wasmos_ipc_create_endpoint();
    const int32_t sel = wasmos_ipc_select_create();
    g_kops = wasmos_sys_chan_kops_wasm;
    g_kops.borrow = fake_borrow;
    g_kops.unborrow = fake_unborrow;
    g_fake_bid = strcmp(a->op, "chanread") == 0 ? (uint32_t)a->bid : 0u;
    if (endpoint < 0 || sel < 0 ||
        wasmos_sys_chan_client_init_ops(&g_cl, &g_kops, 0, (uint32_t)endpoint) != 0 ||
        wasmos_ipc_select_add(sel, endpoint) != 0 ||
        wasmos_ipc_select_add(sel, (int32_t)g_cl.doorbell) != 0) {
        printf("[fgp] attack %s no channel client\n", a->op);
        return 1;
    }
    int32_t rc = wasmos_sys_chan_open_cb(&g_cl,
                                         &g_chan,
                                         (uint32_t)wasmos_fs_endpoint(),
                                         (uint32_t)CHAN_PROTOCOL_FS,
                                         &params,
                                         PROBE_REPLY_MS,
                                         chan_on_open,
                                         a);
    if (rc != 0) {
        printf("[fgp] attack %s channel refused: %d\n", a->op, (int)rc);
        return 1;
    }
    for (int32_t waited = 0; !g_chan_ended && waited <= PROBE_REPLY_MS; waited += PROBE_POLL_MS) {
        wasmos_sys_chan_client_poll(&g_cl);
        if (g_chan_ended) {
            break;
        }
        if (wasmos_ipc_select_wait_timeout(sel, PROBE_POLL_MS) != endpoint) {
            continue;
        }
        wasmos_ipc_message_t m;
        if (wasmos_ipc_recv_message(endpoint, &m) >= 0 && m.type == WASMOS_IPC_HANGUP) {
            wasmos_sys_chan_msg_t cm = {(uint32_t)m.type,
                                        (uint32_t)m.source,
                                        (uint32_t)m.arg0,
                                        (uint32_t)m.arg1,
                                        (uint32_t)m.arg2,
                                        (uint32_t)m.arg3};
            (void)wasmos_sys_chan_client_on_message(&g_cl, &cm);
        }
    }
    if (!g_chan_ended) {
        printf("[fgp] attack %s no-reply\n", a->op);
    } else if (g_chan_status == (int32_t)WASMOS_ERR_FS_NOT_LENT ||
               g_chan_status == (int32_t)WASMOS_ERR_CHAN_NOT_LENT) {
        printf("[fgp] attack %s refused\n", a->op);
    } else {
        const char* name = wasmos_error_code_name(g_chan_status);
        printf("[fgp] attack %s served status=%s (%d)\n",
               a->op,
               name ? name : "?",
               (int)g_chan_status);
    }
    return 0;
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
    } else if (strcmp(op, "fdwrite") == 0 || strcmp(op, "chanwrite") == 0) {
        a.fd = open(PROBE_WRITE_PATH, O_WRONLY | O_CREAT | O_TRUNC, 0644);
    } else if (strcmp(op, "chanread") == 0) {
        a.fd = open(PROBE_READ_PATH, O_RDONLY);
    }
    const int chan_op = strcmp(op, "chanwrite") == 0 || strcmp(op, "chanread") == 0;
    if (((op[0] == 'f' && op[1] == 'd') || chan_op) && a.fd < 0) {
        printf("[fgp] attack %s open failed: %d\n", op, (int)a.fd);
        return 1;
    }
    if (chan_op) {
        int rc = run_chan_attack(&a);
        attack_cleanup(&a);
        return rc;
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

static int run_waits(uint32_t n) {
    const int32_t fs = wasmos_fs_endpoint();
    const int32_t ep = wasmos_ipc_create_endpoint();
    const uint32_t desc_bytes = (uint32_t)sizeof(wasmos_fsmgr_mount_wait_desc_t);
    if (n == 0u || n > PROBE_BUFFER_BYTES / desc_bytes) {
        printf("[fgp] waits n=%u out of range\n", (unsigned)n);
        return 2;
    }
    const int32_t bid = wasmos_xfer_buffer_acquire((int32_t)PROBE_BUFFER_BYTES);
    if (fs < 0 || ep < 0 || bid < 0) {
        printf("[fgp] waits no fs-manager, endpoint or buffer\n");
        return 1;
    }
    for (uint32_t i = 0; i < n; ++i) {
        wasmos_fsmgr_mount_wait_desc_t desc;
        memset(&desc, 0, sizeof(desc));
        desc.version = FSMGR_MOUNT_WAIT_DESC_VERSION;
        desc.path_len = (uint32_t)snprintf(desc.path, sizeof(desc.path), "/fgp-never-%u", i);
        if (wasmos_xfer_buffer_write(bid, &desc, (int32_t)desc_bytes, (int32_t)(i * desc_bytes)) !=
            0) {
            printf("[fgp] waits could not stage\n");
            return 1;
        }
    }
    if (wasmos_xfer_buffer_borrow(fs, bid, WASMOS_BUFFER_GRANT_READ) <= 0) {
        printf("[fgp] waits could not lend\n");
        return 1;
    }
    for (uint32_t i = 0; i < n; ++i) {
        if (wasmos_ipc_send(fs,
                            ep,
                            FSMGR_IPC_MOUNT_WAIT_REQ,
                            (int32_t)(i + 1u),
                            bid,
                            (int32_t)(i * desc_bytes),
                            (int32_t)desc_bytes,
                            0) != 0) {
            printf("[fgp] waits send %u failed\n", (unsigned)i);
            return 1;
        }
    }
    uint32_t refused = 0;
    uint32_t other = 0;
    for (int32_t waited = 0; waited <= PROBE_REPLY_MS; waited += PROBE_POLL_MS) {
        wasmos_ipc_message_t msg;
        while (wasmos_ipc_try_recv_message(ep, &msg) == 1) {
            if (msg.type == FS_IPC_ERROR && msg.arg0 == (int32_t)WASMOS_ERR_FS_NO_CLIENT_SLOT) {
                refused++;
            } else {
                other++;
            }
        }
        (void)wasmos_sched_sleep_ms(PROBE_POLL_MS);
    }
    printf(
        "[fgp] waits n=%u refused=%u other=%u\n", (unsigned)n, (unsigned)refused, (unsigned)other);
    return 0;
}

int main(int argc, char** argv) {
    if (argc >= 3 && strcmp(argv[1], "waits") == 0) {
        return run_waits(parse_u32(argv[2]));
    }
    if (argc >= 4 && strcmp(argv[1], "lender") == 0) {
        return run_lender(argv[2], (int32_t)parse_u32(argv[3]));
    }
    if (argc >= 5 && strcmp(argv[1], "attack") == 0) {
        return run_attack((int32_t)parse_u32(argv[2]), (int32_t)parse_u32(argv[3]), argv[4]);
    }
    printf("usage: fsmgr_grant_probe lender <tag> <ms> | attack <bid> <borrow> <op> | "
           "waits <n>\n");
    return 2;
}
