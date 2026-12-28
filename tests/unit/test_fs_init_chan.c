/* test_fs_init_chan.c -- fs-init's side of the backend protocol on a
 * completion channel (src/drivers/fs/init/fs_init.c;
 * docs/architecture/33-completion-ports.md, "The backend protocol", "What a
 * backend believes, and from whom").
 *
 * The suite includes the translation unit and reaches its file statics: the
 * channel service and the trust rule are set up as initialize() sets them up,
 * but the serving loop is this file's, a turn at a time. The channel side
 * runs on the simulated kernel of chan_sim.c: fs-init is a party of it, and
 * fs-manager and a stranger are client parties driven by the real channel
 * library. The image is a small index written straight into fs-init's tables;
 * a READ copies image bytes through a 32-bit address, which a 64-bit host
 * cannot give it, so READ is not driven here.
 *
 * Covered: the `fs.vfs` holder's STAT, OPEN, CLOSE and READDIR are served;
 * every protocol request from another context completes FS_NOT_AUTHORIZED
 * while its BACKEND_INFO is answered; a request while `fs.vfs` is unbound
 * waits and is judged at the bind (Part of #690). */

#include "chan_sim.h"

/* No host <stdio.h> or <string.h>: fs_init.c includes the project's libc
 * headers through -iquote, and the host libc supplies the definitions at link
 * time. */

/* The host calls fs_init.c makes outside the channel library. */
static int32_t g_sends;

int32_t wasmos_ipc_send(int32_t dest, int32_t src, int32_t type, int32_t request_id, int32_t arg0,
                        int32_t arg1, int32_t arg2, int32_t arg3) {
    (void)dest, (void)src, (void)type, (void)request_id, (void)arg0, (void)arg1, (void)arg2,
        (void)arg3;
    g_sends++;
    return 0;
}

/* Endpoints are the simulated kernel's; any other is dead. */
int32_t wasmos_ipc_endpoint_owner(int32_t endpoint) {
    sep_t* e = sim_ep(&g_sim, (uint32_t)endpoint);
    return e ? (int32_t)e->owner : WASMOS_NOENT;
}

int32_t wasmos_xfer_buffer_read(int32_t buffer_id, void* dst, int32_t len, int32_t offset) {
    (void)buffer_id, (void)dst, (void)len, (void)offset;
    return WASMOS_INVAL;
}

int32_t wasmos_xfer_buffer_write(int32_t buffer_id, const void* src, int32_t len, int32_t offset) {
    (void)buffer_id, (void)src, (void)len, (void)offset;
    return WASMOS_INVAL;
}

int32_t wasmos_xfer_buffer_size(void) {
    return 65536;
}

int32_t wasmos_xfer_buffer_acquire(int32_t minimum_size) {
    (void)minimum_size;
    return 900;
}

int32_t wasmos_xfer_buffer_release(int32_t buffer_id) {
    (void)buffer_id;
    return 0;
}

int32_t wasmos_sync_user_read(int32_t ptr, int32_t len) {
    (void)ptr, (void)len;
    return 0;
}

int32_t wasmos_initfs_entry_count(void) {
    return 0;
}

int32_t wasmos_initfs_entry_name(int32_t index, int32_t out, int32_t out_len) {
    (void)index, (void)out, (void)out_len;
    return 0;
}

int32_t wasmos_initfs_entry_size(int32_t index) {
    (void)index;
    return 0;
}

int32_t wasmos_initfs_entry_copy(int32_t index, int32_t out, int32_t len, int32_t offset) {
    (void)index, (void)out, (void)len, (void)offset;
    return WASMOS_INVAL;
}

/* The service fs-init sets up is a party of the simulated kernel. */
static kparty_t g_backend_party;

int32_t wasmos_sys_chan_service_init(wasmos_sys_chan_service_t* svc,
                                     const wasmos_sys_chan_limits_t* limits,
                                     const wasmos_sys_chan_service_ops_t* ops, void* user) {
    return wasmos_sys_chan_service_init_ops(svc, &g_kops, &g_backend_party, limits, ops, user);
}

#include "../../src/drivers/fs/init/fs_init.c"

/* Host calls of initialize()'s loop and of the libsys helpers fs_init.c
 * links, none of which a case reaches: each fails. */
int32_t wasmos_ipc_create_endpoint(void) {
    return WASMOS_FULL;
}

int32_t wasmos_ipc_peer_await(int32_t waiter, int32_t awaited) {
    (void)waiter, (void)awaited;
    return WASMOS_NOENT;
}

int32_t wasmos_ipc_recv_messages(int32_t endpoint, wasmos_ipc_message_t* out, int32_t len) {
    (void)endpoint, (void)out, (void)len;
    return WASMOS_NOENT;
}

int32_t wasmos_ipc_select_create(void) {
    return WASMOS_FULL;
}

int32_t wasmos_ipc_select_add(int32_t sel, int32_t endpoint) {
    (void)sel, (void)endpoint;
    return WASMOS_INVAL;
}

int32_t wasmos_ipc_select_wait(int32_t sel) {
    (void)sel;
    return WASMOS_INVAL;
}

int32_t wasmos_xfer_buffer_lent_by(int32_t buffer_id, int32_t lender_context, int32_t flags) {
    (void)buffer_id, (void)lender_context, (void)flags;
    return WASMOS_INVAL;
}

int32_t wasmos_sched_ticks(void) {
    return 0;
}

int32_t wasmos_sched_yield(void) {
    return 0;
}

int32_t wasmos_startup_proc_endpoint(void) {
    return WASMOS_NOENT;
}

int32_t wasmos_sys_svc_watch_set_init(wasmos_sys_svc_watch_set_t* set,
                                      wasmos_sys_event_loop_t* loop, int32_t proc_endpoint) {
    (void)set, (void)loop, (void)proc_endpoint;
    return WASMOS_INVAL;
}

int32_t wasmos_sys_svc_watch_start(wasmos_sys_svc_watch_set_t* set, wasmos_sys_svc_watch_t* watch,
                                   const char* name, int32_t timeout_ms,
                                   wasmos_sys_svc_bind_fn on_bind, wasmos_sys_svc_fail_fn on_fail,
                                   void* user) {
    (void)set, (void)watch, (void)name, (void)timeout_ms, (void)on_bind, (void)on_fail, (void)user;
    return WASMOS_INVAL;
}

void wasmos_sys_svc_watch_stop(wasmos_sys_svc_watch_t* watch) {
    (void)watch;
}

static int g_failures;
static int g_checks;

#define CHECK(cond, msg)                                                                           \
    do {                                                                                           \
        g_checks++;                                                                                \
        if (!(cond)) {                                                                             \
            g_failures++;                                                                          \
            printf("  [FAIL] %s (%s:%d)\n", (msg), __FILE__, __LINE__);                            \
        }                                                                                          \
    } while (0)

/* --- the world ------------------------------------------------------------- */

#define BACKEND_CTX 1u
#define FSMGR_CTX 2u
#define STRANGER_CTX 3u
#define HELLO_SIZE 5

typedef struct {
    kparty_t kp;
    uint32_t ep;
    wasmos_sys_chan_client_t cl;
    wasmos_sys_chan_t ch;
    int open_calls;
    int32_t open_status;
} client_t;

static uint32_t g_backend_ep; /* fs-init's service endpoint */
static client_t g_fsmgr;
static client_t g_stranger;

typedef struct {
    int calls;
    int32_t status;
    uint32_t reply[4];
    uint32_t result_len;
} rec_t;

static void rec_done(void* user, wasmos_sys_chan_op_t* op) {
    rec_t* r = (rec_t*)user;
    r->calls++;
    r->status = op->status;
    memcpy(r->reply, op->reply, sizeof(r->reply));
    r->result_len = op->result_length;
    if (op->holds_slice) {
        wasmos_sys_chan_release_result(op->chan, op);
    }
}

static void open_done(void* user, int32_t status) {
    client_t* c = (client_t*)user;
    c->open_calls++;
    c->open_status = status;
}

/* fs-init's turn: what the kernel sent its service endpoint, then the poll. */
static void backend_turn(void) {
    wasmos_sys_chan_msg_t m;
    while (sim_take_msg(&g_sim, g_backend_ep, &m)) {
        wasmos_ipc_message_t im;
        memset(&im, 0, sizeof(im));
        im.type = (int32_t)m.type;
        im.source = (int32_t)m.source;
        im.arg0 = (int32_t)m.arg0;
        im.arg1 = (int32_t)m.arg1;
        im.arg2 = (int32_t)m.arg2;
        im.arg3 = (int32_t)m.arg3;
        initfs_on_service_message(&im);
    }
    wasmos_sys_chan_service_poll(&g_svc);
}

static void client_turn(client_t* c) {
    wasmos_sys_chan_msg_t m;
    while (sim_take_msg(&g_sim, c->ep, &m)) {
        (void)wasmos_sys_chan_client_on_message(&c->cl, &m);
    }
    wasmos_sys_chan_client_poll(&c->cl);
}

static void pump(void) {
    for (int i = 0; i < 12; ++i) {
        backend_turn();
        client_turn(&g_fsmgr);
        client_turn(&g_stranger);
    }
}

static void client_new(client_t* c, uint32_t ctx) {
    memset(c, 0, sizeof(*c));
    c->kp.s = &g_sim;
    c->kp.ctx = ctx;
    c->ep = sim_ep_create(&g_sim, ctx, 0);
    CHECK(wasmos_sys_chan_client_init_ops(&c->cl, &g_kops, &c->kp, c->ep) == 0, "client init");
}

static void client_open(client_t* c) {
    CHECK(wasmos_sys_chan_open_cb(
              &c->cl, &c->ch, g_backend_ep, CHAN_PROTOCOL_FS, 0, 0, open_done, c) == 0,
          "an offer is made");
}

/* Submit `opcode` with `payload` on c's channel; `r` gets the completion. */
static void ask(client_t* c, uint32_t opcode, const void* payload, uint32_t len, rec_t* r) {
    memset(r, 0, sizeof(*r));
    CHECK(wasmos_sys_chan_submit_cb(&c->ch, 0, opcode, payload, len, 64, 0, 0, rec_done, r) == 0,
          "a request is submitted");
    wasmos_sys_chan_flush(&c->ch);
    pump();
}

/* A path request (wasmos_fs_path_req_t) for `path` into `out`; its length. */
static uint32_t path_req(const char* path, uint8_t* out) {
    wasmos_fs_path_req_t h;
    memset(&h, 0, sizeof(h));
    h.path_len = (uint32_t)strlen(path);
    memcpy(out, &h, sizeof(h));
    memcpy(out + sizeof(h), path, h.path_len);
    return (uint32_t)sizeof(h) + h.path_len;
}

/* A fresh fs-init with one file, system/hello.txt, set up as initialize()
 * sets it up; `bind` binds `fs.vfs` to fs-manager's endpoint. */
static void reset(int bind) {
    sim_clear();
    memset(&g_svc, 0, sizeof(g_svc));
    memset(&g_trust, 0, sizeof(g_trust));
    memset(g_open_files, 0, sizeof(g_open_files));
    memset(g_files, 0, sizeof(g_files));
    memset(g_dirs, 0, sizeof(g_dirs));
    g_file_count = 0;
    g_dir_count = 0;
    g_backend_party.s = &g_sim;
    g_backend_party.ctx = BACKEND_CTX;
    g_backend_ep = sim_ep_create(&g_sim, BACKEND_CTX, 0);
    g_fs_endpoint = (int32_t)g_backend_ep;

    int32_t parent = 0;
    CHECK(dir_add("", -1, "") >= 0, "the root directory");
    CHECK(dir_ensure_path("system/hello.txt", &parent) == 0, "the file's directory");
    initfs_file_t* f = &g_files[g_file_count++];
    f->in_use = 1;
    f->entry_index = 0;
    f->size = HELLO_SIZE;
    f->dir_index = parent;
    str_copy(f->path, sizeof(f->path), "system/hello.txt");
    str_copy(f->name, sizeof(f->name), "hello.txt");

    wasmos_sys_chan_limits_t limits;
    fsbt_limits(&limits, FSBT_RESERVE_DEFAULT);
    CHECK(wasmos_sys_chan_service_init(&g_svc, &limits, &k_chan_ops, 0) == 0, "the service starts");
    fsbt_init(&g_trust, &k_trust_ops, 0, &g_svc, FSBT_RESERVE_DEFAULT);
    client_new(&g_fsmgr, FSMGR_CTX);
    client_new(&g_stranger, STRANGER_CTX);
    if (bind) {
        fsbt_bind(&g_trust, (int32_t)g_fsmgr.ep);
    }
}

/* --- cases ----------------------------------------------------------------- */

/* The holder's requests are served as on IPC: STAT names the file's size and
 * mode, OPEN gives an fd that CLOSE ends, READDIR lists the directory inline
 * with reply[1..3] its bytes, entries and next cursor. */
static void test_the_holder_is_served(void) {
    reset(1);
    client_open(&g_fsmgr);
    pump();
    CHECK(g_fsmgr.open_calls == 1 && g_fsmgr.open_status == 0, "fs-manager's channel opens");

    uint8_t p[64];
    rec_t r;
    ask(&g_fsmgr, FS_IPC_STAT_REQ, p, path_req("system/hello.txt", p), &r);
    CHECK(r.calls == 1 && r.status == 0, "STAT is served");
    CHECK(r.reply[0] == HELLO_SIZE && (r.reply[1] & 0xF000u) == 0x8000u,
          "...with the file's size and mode");
    ask(&g_fsmgr, FS_IPC_STAT_REQ, p, path_req("system/absent", p), &r);
    CHECK(r.calls == 1 && r.status == WASMOS_ERR_FS_NOT_FOUND, "a missing name is NOT_FOUND");

    ask(&g_fsmgr, FS_IPC_OPEN_REQ, p, path_req("system/hello.txt", p), &r);
    CHECK(r.calls == 1 && r.status == 0, "OPEN is served");
    wasmos_fs_fd_req_t fd;
    memset(&fd, 0, sizeof(fd));
    fd.fd = r.reply[0];
    ask(&g_fsmgr, FS_IPC_CLOSE_REQ, &fd, sizeof(fd), &r);
    CHECK(r.calls == 1 && r.status == 0, "CLOSE ends the fd OPEN gave");
    ask(&g_fsmgr, FS_IPC_CLOSE_REQ, &fd, sizeof(fd), &r);
    CHECK(r.calls == 1 && r.status == WASMOS_ERR_FS_BAD_FD, "...once");

    uint8_t d[32];
    wasmos_fs_readdir_req_t h = {0, 6};
    memcpy(d, &h, sizeof(h));
    memcpy(d + sizeof(h), "system", 6);
    ask(&g_fsmgr, FS_IPC_READDIR_REQ, d, (uint32_t)sizeof(h) + 6u, &r);
    CHECK(r.calls == 1 && r.status == 0, "READDIR is served");
    CHECK(r.reply[2] == 1 && r.reply[1] > 0 && r.result_len == r.reply[1],
          "...listing the one entry inline");
}

/* Part of #690: a backend serves FS requests only to fs-manager. The
 * stranger's channel opens from the shared pool and its BACKEND_INFO is
 * answered; every other request of the protocol, the UNMOUNT included,
 * completes FS_NOT_AUTHORIZED. An opcode outside the protocol is a bad
 * request from anyone. */
static void test_a_stranger_is_served_only_backend_info(void) {
    reset(1);
    client_open(&g_stranger);
    pump();
    CHECK(g_stranger.open_calls == 1 && g_stranger.open_status == 0, "the stranger's opens");

    uint8_t p[64];
    const uint32_t n = path_req("system/hello.txt", p);
    rec_t r;
    int refused = 0;
    for (uint32_t op = FS_IPC_OPEN_REQ; op < FSMGR_IPC_BACKEND_INFO_REQ; ++op) {
        ask(&g_stranger, op, p, n, &r);
        refused += r.calls == 1 && r.status == WASMOS_ERR_FS_NOT_AUTHORIZED;
    }
    CHECK(refused == (int)(FSMGR_IPC_BACKEND_INFO_REQ - FS_IPC_OPEN_REQ),
          "every FS request is FS_NOT_AUTHORIZED");
    uint32_t reason = WASMOS_SHUTDOWN_REASON_UNMOUNT;
    ask(&g_stranger, WASMOS_IPC_SHUTDOWN_REQ, &reason, sizeof(reason), &r);
    CHECK(r.calls == 1 && r.status == WASMOS_ERR_FS_NOT_AUTHORIZED, "...the UNMOUNT included");
    ask(&g_stranger, FSMGR_IPC_MOUNT_REQ, p, n, &r);
    CHECK(r.calls == 1 && r.status == WASMOS_ERR_CHAN_BAD_REQUEST,
          "an administration opcode is a bad request");
    ask(&g_stranger, FSMGR_IPC_BACKEND_INFO_REQ, 0, 0, &r);
    CHECK(r.calls == 1 && r.status == 0 && r.reply[1] == FS_TYPE_INITFS,
          "BACKEND_INFO is answered");
    CHECK(g_open_files[0].in_use == 0, "and nothing was opened");
}

/* A request that arrives while `fs.vfs` is unbound waits in its SQ and is
 * judged at the bind: served when its context is the holder's. Its channel
 * opened while bound, before the holder ended. */
static void test_a_request_while_unbound_waits_for_the_bind(void) {
    reset(1);
    client_open(&g_stranger);
    pump();
    CHECK(g_stranger.open_status == 0, "the channel opens while bound");
    /* fs-manager's context ends: fs.vfs is unbound. */
    fsbt_on_hangup(&g_trust, g_fsmgr.ep, FSMGR_CTX);
    CHECK(!fsbt_bound(&g_trust), "the holder's hangup unbinds");
    uint8_t p[64];
    rec_t r;
    ask(&g_stranger, FS_IPC_STAT_REQ, p, path_req("system/hello.txt", p), &r);
    CHECK(r.calls == 0, "a request while unbound waits");
    fsbt_bind(&g_trust, (int32_t)g_stranger.ep);
    pump();
    CHECK(r.calls == 1 && r.status == 0 && r.reply[0] == HELLO_SIZE,
          "...and is served once its context holds fs.vfs");
}

int main(void) {
    test_the_holder_is_served();
    test_a_stranger_is_served_only_backend_info();
    test_a_request_while_unbound_waits_for_the_bind();
    printf("test_fs_init_chan: %d checks, %d failures\n", g_checks, g_failures);
    return g_failures == 0 ? 0 : 1;
}
