/* test_net_stack_fs.c -- host tests for net-stack's fs loaders
 * (src/services/net_stack/net_stack_fs.c; contract in net_stack_fs.h): the
 * interfaces-file and CA-bundle loaders, their channel to fs-manager, the
 * endpoint's lookup and its drop at fs-manager's end, and attempt charging.
 *
 * The process under test is the chan_sim party of chan_sim_driver_api.c, so
 * net_stack_fs.c, chan.c and chan_native.c run unmodified over chan_sim's
 * simulated kernel. fs-manager is a further party (or two, across a restart)
 * served by the channel library's service core, answering READ_PATH from a
 * file table. The hooks stand for the rest of net-stack: the lookup is
 * answered one turn later, as the control loop's reply would be.
 *
 * One turn is what net-stack's main loop does: the control loop's messages
 * (hangups, lookup replies), net_stack_fs_poll, net_stack_fs_advance; then
 * fs-manager's turn and one scheduler tick. Each case runs in a process of
 * its own: the client core lives as long as its process. */
#include <stdio.h>
#include <string.h>
#include <sys/wait.h>

#include "chan_sim.h"
#include "chan_sim_driver_api.h"
#include "net_stack_fs.h"
#include "wasmos_driver_abi.h"

/* The host's fork, _exit and alarm, for run_case: src/libc/include precedes
 * the host's headers (libsys_native.c needs its <string.h>), and its
 * <unistd.h> has none of them. */
pid_t fork(void);
void _exit(int status) __attribute__((noreturn));
unsigned alarm(unsigned seconds);

/* A case that has not ended after this long has hung (a list the library
 * walks forever, say): SIGALRM ends its process, and the case fails. */
#define CASE_TIMEOUT_S 60u

/* Client and service cores live as long as their process and have no
 * teardown, and the CA bundle handed to apply_ca is kept to the case's end. */
const char* __asan_default_options(void);  // NOLINT(bugprone-reserved-identifier): ASan's hook
const char* __asan_default_options(void) { // NOLINT(bugprone-reserved-identifier)
    return "detect_leaks=0";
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

#define PROC_CTX SIM_API_PROC_CTX
#define FSM_COUNT 2

static const char IFCFG_TEXT[] = "iface eth0 inet static\n"
                                 "    address 10.0.2.15/24\n"
                                 "    gateway 10.0.2.2\n";
static const char CA_TEXT[] =
    "-----BEGIN CERTIFICATE-----\nTUlJQ1Rlc3Q=\n-----END CERTIFICATE-----\n";

/* ------------------------------------------------------------ fs-manager */

/* A file fs-manager answers READ_PATH for: its bytes, or `status`; `hold`
 * keeps the request until the test releases it. */
typedef struct {
    const char* path;
    const char* data;
    int32_t status;
    int hold;
} file_t;

static file_t g_files[4];
static int g_nfiles;

typedef struct {
    kparty_t kp;
    uint32_t ep;
    wasmos_sys_chan_service_t svc;
    int live;
    int refuse_open; /* on_open refuses with WASMOS_DENIED */
    int opens;
    int reads;
    /* The CA read's result target, as the service sees it. */
    uint32_t ca_target;
    uint32_t ca_target_buffer;
    wasmos_sys_chan_req_ref_t held[4];
    const file_t* held_file[4];
    int nheld;
} fsm_t;

static fsm_t g_fsm[FSM_COUNT];

static void set_file(const char* path, const char* data, int32_t status, int hold) {
    for (int i = 0; i < g_nfiles; ++i) {
        if (strcmp(g_files[i].path, path) == 0) {
            g_files[i] = (file_t){path, data, status, hold};
            return;
        }
    }
    g_files[g_nfiles++] = (file_t){path, data, status, hold};
}

static const file_t* find_file(const char* path) {
    for (int i = 0; i < g_nfiles; ++i) {
        if (strcmp(g_files[i].path, path) == 0) {
            return &g_files[i];
        }
    }
    return 0;
}

static void fsm_complete(fsm_t* f, wasmos_sys_chan_req_ref_t ref, const file_t* file,
                         uint32_t result_max) {
    if (!file) {
        (void)wasmos_sys_chan_complete(&f->svc, ref, WASMOS_ERR_FS_NOT_FOUND, 0, 0, 0);
        return;
    }
    if (file->status != 0) {
        (void)wasmos_sys_chan_complete(&f->svc, ref, file->status, 0, 0, 0);
        return;
    }
    uint32_t n = (uint32_t)strlen(file->data);
    n = n < result_max ? n : result_max;
    uint32_t reply[4] = {n, 0, 0, 0};
    (void)wasmos_sys_chan_complete(&f->svc, ref, 0, reply, file->data, n);
}

static int32_t fsm_on_open(wasmos_sys_chan_service_t* svc, wasmos_sys_chan_svc_chan_t* chan,
                           uint32_t context, void* user) {
    fsm_t* f = user;
    (void)svc;
    (void)chan;
    (void)context;
    f->opens++;
    return f->refuse_open ? WASMOS_DENIED : 0;
}

/* READ_PATH: a wasmos_fs_path_req_t and the path (doc 33, "Request
 * payloads"); the result is at most result_max bytes of the file. */
static int32_t fsm_on_request(wasmos_sys_chan_service_t* svc, const wasmos_sys_chan_req_t* req,
                              void* user) {
    fsm_t* f = user;
    wasmos_fs_path_req_t head;
    char path[128];
    if (req->opcode != FS_IPC_READ_PATH_REQ || req->length < sizeof(head)) {
        (void)wasmos_sys_chan_complete(svc, req->ref, WASMOS_INVAL, 0, 0, 0);
        return 0;
    }
    memcpy(&head, req->payload, sizeof(head));
    if (head.path_len >= sizeof(path) || sizeof(head) + head.path_len > req->length) {
        (void)wasmos_sys_chan_complete(svc, req->ref, WASMOS_INVAL, 0, 0, 0);
        return 0;
    }
    memcpy(path, req->payload + sizeof(head), head.path_len);
    path[head.path_len] = '\0';
    f->reads++;
    if (strcmp(path, NET_STACK_CA_PATH) == 0) {
        f->ca_target = req->result_target;
        f->ca_target_buffer = req->result_buffer_id;
    }
    const file_t* file = find_file(path);
    if (file && file->hold && f->nheld < 4) {
        f->held[f->nheld] = req->ref;
        f->held_file[f->nheld] = file;
        f->nheld++;
        return 0;
    }
    fsm_complete(f, req->ref, file, req->result_max);
    return 0;
}

static void fsm_on_drop(wasmos_sys_chan_service_t* svc, wasmos_sys_chan_svc_chan_t* chan,
                        uint32_t context, void* user) {
    (void)svc;
    (void)chan;
    (void)context;
    (void)user;
}

static const wasmos_sys_chan_service_ops_t g_fsm_ops = {
    fsm_on_open, fsm_on_request, fsm_on_drop, 0};

static fsm_t* fsm_start(int i) {
    fsm_t* f = &g_fsm[i];
    memset(f, 0, sizeof(*f));
    f->kp.s = &g_sim;
    f->kp.ctx = PROC_CTX + 1u + (uint32_t)i;
    f->ep = sim_ep_create(&g_sim, f->kp.ctx, 0);
    wasmos_sys_chan_limits_t l;
    memset(&l, 0, sizeof(l));
    l.protocol = CHAN_PROTOCOL_FS;
    CHECK(wasmos_sys_chan_service_init_ops(&f->svc, &g_kops, &f->kp, &l, &g_fsm_ops, f) == 0,
          "fs-manager's service core");
    f->live = 1;
    return f;
}

static void fsm_kill(fsm_t* f) {
    f->live = 0;
    sim_kill(&g_sim, f->kp.ctx);
}

/* Answer the held request for `path` from the file table as it is now. */
static void fsm_release(fsm_t* f, const char* path, int32_t status) {
    for (int i = 0; i < f->nheld; ++i) {
        if (strcmp(f->held_file[i]->path, path) == 0) {
            set_file(path, find_file(path)->data, status, 0);
            fsm_complete(f, f->held[i], find_file(path), 0xFFFFFFFFu);
            f->held[i] = f->held[f->nheld - 1];
            f->held_file[i] = f->held_file[f->nheld - 1];
            f->nheld--;
            return;
        }
    }
}

static void fsm_step(void) {
    for (int round = 0; round < 4; ++round) {
        for (int i = 0; i < FSM_COUNT; ++i) {
            fsm_t* f = &g_fsm[i];
            if (!f->live) {
                continue;
            }
            wasmos_sys_chan_msg_t m;
            while (sim_take_msg(&g_sim, f->ep, &m)) {
                (void)wasmos_sys_chan_service_on_message(&f->svc, &m);
            }
            wasmos_sys_chan_service_poll(&f->svc);
        }
    }
}

/* ------------------------------------------------------------ the hooks */

static net_stack_fs_t g_fs;
static uint32_t g_hangup_ep;

static int g_lookups;
static uint32_t g_lookup_loader;
static char g_lookup_name[16];
static int g_lookup_due;
/* Each lookup's name and tick, in order. */
static char g_lookup_names[256][8];
static uint32_t g_lookup_ticks[256];
/* The endpoint the next lookup answers with; 0 answers "not found". */
static uint32_t g_lookup_answer;
/* The next lookup is refused (the hook returns WASMOS_DENIED, as a send the
 * control endpoint refuses), and nothing is pending. */
static int g_lookup_fail;

static int g_ifcfg_applied;
static net_ifcfg_t g_ifcfg;
static uint8_t* g_ca_bytes;
static uint32_t g_ca_len;

static char g_log[4096];
static size_t g_log_len;

static int32_t hook_lookup(void* user, const char* name, uint32_t name_len, uint32_t loader) {
    (void)user;
    if (g_lookup_fail) {
        g_lookup_fail = 0;
        return WASMOS_DENIED;
    }
    g_lookups++;
    g_lookup_loader = loader;
    memset(g_lookup_name, 0, sizeof(g_lookup_name));
    memcpy(g_lookup_name, name, name_len < sizeof(g_lookup_name) ? name_len : 15u);
    g_lookup_due = 1;
    if (g_lookups <= 256) {
        memcpy(g_lookup_names[g_lookups - 1], g_lookup_name, sizeof(g_lookup_names[0]) - 1u);
        g_lookup_ticks[g_lookups - 1] = g_sim.ticks;
    }
    return 0;
}

static void hook_apply_ifcfg(void* user, const net_ifcfg_t* cfg) {
    (void)user;
    g_ifcfg_applied++;
    g_ifcfg = *cfg;
}

static void hook_apply_ca(void* user, uint8_t* bytes, uint32_t len) {
    (void)user;
    g_ca_bytes = bytes;
    g_ca_len = len;
}

static int t_console(const char* ptr, int len) {
    if (len > 0 && g_log_len + (size_t)len < sizeof(g_log)) {
        memcpy(g_log + g_log_len, ptr, (size_t)len);
        g_log_len += (size_t)len;
        g_log[g_log_len] = '\0';
    }
    return len;
}

static int log_count(const char* line) {
    int n = 0;
    for (const char* p = strstr(g_log, line); p; p = strstr(p + 1, line)) {
        n++;
    }
    return n;
}

/* The driver API around chan_sim_driver_api.c's: the CA-sized buffers the
 * process acquires and releases, a refused borrow of one, and an acquire that
 * hands back a buffer the test already holds. */
static void* (*g_base_acquire)(uint32_t, uint32_t, uint32_t*);
static int (*g_base_release)(uint32_t);
static int (*g_base_borrow)(uint32_t, uint32_t, uint32_t);
static uint32_t g_ca_ids[64];
static int g_nca_ids;
static uint32_t g_released[64];
static int g_nreleased;
static int g_fail_ca_borrow;
static int g_fail_ca_acquire;
static uint32_t g_reuse_id;

static int is_ca_id(uint32_t id) {
    for (int i = 0; i < g_nca_ids; ++i) {
        if (g_ca_ids[i] == id) {
            return 1;
        }
    }
    return 0;
}

static int was_released(uint32_t id) {
    for (int i = 0; i < g_nreleased; ++i) {
        if (g_released[i] == id) {
            return 1;
        }
    }
    return 0;
}

/* Whether a borrow of buffer `id` is still live anywhere. */
static int borrowed(uint32_t id) {
    for (int i = 0; i < g_sim.nborrows; ++i) {
        if (g_sim.borrows[i].live && g_sim.borrows[i].buffer == id) {
            return 1;
        }
    }
    return 0;
}

/* The client core's attachment of buffer `id`, if it keeps one. */
static const wasmos_sys_chan_att_t* attachment(uint32_t id) {
    for (const wasmos_sys_chan_att_t* a = g_fs.client.atts; a; a = a->next) {
        if (a->buffer_id == id) {
            return a;
        }
    }
    return 0;
}

static void* t_acquire(uint32_t kind, uint32_t size, uint32_t* out_id) {
    void* base;
    if (size == NET_STACK_CA_CAP && g_fail_ca_acquire) {
        g_fail_ca_acquire = 0;
        *out_id = 0u;
        return 0;
    }
    if (size == NET_STACK_CA_CAP && g_reuse_id != 0u) {
        *out_id = g_reuse_id;
        base = sim_buf(&g_sim, g_reuse_id)->mem;
        g_reuse_id = 0u;
    } else {
        base = g_base_acquire(kind, size, out_id);
    }
    if (base && size == NET_STACK_CA_CAP && g_nca_ids < 64) {
        g_ca_ids[g_nca_ids++] = *out_id;
    }
    return base;
}

static int t_release(uint32_t id) {
    if (g_nreleased < 64) {
        g_released[g_nreleased++] = id;
    }
    return g_base_release(id);
}

static int t_borrow(uint32_t grantee_ep, uint32_t id, uint32_t flags) {
    if (g_fail_ca_borrow && is_ca_id(id)) {
        g_fail_ca_borrow = 0;
        return WASMOS_DENIED;
    }
    return g_base_borrow(grantee_ep, id, flags);
}

static int t_notification_create_fails(uint32_t* out_ep) {
    (void)out_ep;
    return WASMOS_NOMEM;
}

/* ------------------------------------------------------------ fixtures */

/* A fresh kernel, fs-manager started as g_fsm[0] and answering the lookup,
 * and the loaders set up (with a client core, unless `no_client`) and the CA
 * load kicked, as at net-stack's startup. */
static void setup(int no_client) {
    api_reset();
    g_base_acquire = g_api.xfer_buffer_acquire;
    g_base_release = g_api.xfer_buffer_release;
    g_base_borrow = g_api.xfer_buffer_borrow;
    g_api.xfer_buffer_acquire = t_acquire;
    g_api.xfer_buffer_release = t_release;
    g_api.xfer_buffer_borrow = t_borrow;
    g_api.console_write = t_console;
    if (no_client) {
        g_api.ipc_notification_create = t_notification_create_fails;
    }
    g_step = fsm_step;
    memset(g_fsm, 0, sizeof(g_fsm));
    memset(g_files, 0, sizeof(g_files));
    g_nfiles = 0;
    g_lookups = 0;
    g_lookup_due = 0;
    g_ifcfg_applied = 0;
    g_ca_bytes = 0;
    g_ca_len = 0;
    g_log_len = 0;
    g_log[0] = '\0';
    g_nca_ids = 0;
    g_nreleased = 0;
    g_fail_ca_borrow = 0;
    g_fail_ca_acquire = 0;
    g_lookup_fail = 0;
    g_reuse_id = 0u;
    g_lookup_answer = fsm_start(0)->ep;
    g_hangup_ep = sim_ep_create(&g_sim, PROC_CTX, 0);
    const net_stack_fs_hooks_t hooks = {
        .lookup = hook_lookup, .apply_ifcfg = hook_apply_ifcfg, .apply_ca = hook_apply_ca};
    int32_t rc = net_stack_fs_init(&g_fs, &g_api, g_hangup_ep, &hooks);
    CHECK(no_client ? rc != 0 && !g_fs.client_ready : rc == 0 && g_fs.client_ready,
          "the client core is made, or not");
    net_stack_fs_kick_ca(&g_fs);
}

static void turn(void) {
    wasmos_sys_chan_msg_t m;
    while (sim_take_msg(&g_sim, g_hangup_ep, &m)) {
        nd_ipc_message_t msg;
        memset(&msg, 0, sizeof(msg));
        msg.type = m.type;
        msg.source = m.source;
        msg.arg0 = m.arg0;
        msg.arg1 = m.arg1;
        msg.arg2 = m.arg2;
        msg.arg3 = m.arg3;
        net_stack_fs_on_hangup(&g_fs, &msg);
    }
    if (g_lookup_due) {
        g_lookup_due = 0;
        net_stack_fs_lookup_done(&g_fs, g_lookup_loader, g_lookup_answer != 0u, g_lookup_answer);
    }
    net_stack_fs_poll(&g_fs);
    net_stack_fs_advance(&g_fs);
    fsm_step();
    g_sim.ticks++;
}

/* Turns until `cond` holds, at most `max`; g_held says whether it held. */
static int g_held;
#define RUN_UNTIL(cond, max)                                                                       \
    do {                                                                                           \
        g_held = 0;                                                                                \
        for (int t_ = 0; t_ < (max) && !g_held; ++t_) {                                            \
            g_held = (cond);                                                                       \
            if (!g_held) {                                                                         \
                turn();                                                                            \
            }                                                                                      \
        }                                                                                          \
        g_held = g_held || (cond);                                                                 \
    } while (0)

static void run(int turns) {
    for (int i = 0; i < turns; ++i) {
        turn();
    }
}

/* ------------------------------------------------------------ cases */

/* Link-up kicks the interfaces loader: fs-manager is looked up as "fs.vfs",
 * the channel opens, and READ_PATH returns the file in a slice, which is
 * parsed, applied and given back. */
static void test_ifcfg_loads_and_applies(void) {
    setup(0);
    set_file(NET_STACK_IFCFG_PATH, IFCFG_TEXT, 0, 0);
    net_stack_fs_kick_ifcfg(&g_fs);
    RUN_UNTIL(g_fs.ifcfg_loaded, 50);
    CHECK(g_held, "the interfaces file loads");
    CHECK(g_ifcfg_applied == 1, "the config is applied once");
    CHECK(!g_ifcfg.dhcp && g_ifcfg.addr[0] == 10 && g_ifcfg.addr[3] == 15 && g_ifcfg.gw[3] == 2,
          "the applied config is the file's");
    CHECK(g_lookups >= 1 && strcmp(g_lookup_name, "fs.vfs") == 0, "fs-manager looked up");
    CHECK(g_fs.ifcfg_attempts == 0u, "no attempt failed");
    CHECK(g_fsm[0].opens == 1, "one channel open");
    CHECK(g_fs.chan.done_slices == 0u, "the slice is given back");
    CHECK(log_count("no interface config") == 0, "nothing given up");
}

/* The CA bundle is read straight into the loader's buffer, attached to the
 * channel (an ATTACHED result, no copy through the result buffer); the bytes
 * are handed over NUL-terminated, and the buffer is detached and released.
 * One channel serves both loaders. */
static void test_ca_loads_into_attached_buffer(void) {
    setup(0);
    set_file(NET_STACK_IFCFG_PATH, IFCFG_TEXT, 0, 0);
    set_file(NET_STACK_CA_PATH, CA_TEXT, 0, 0);
    net_stack_fs_kick_ifcfg(&g_fs);
    RUN_UNTIL(g_fs.ca_loaded && g_fs.ifcfg_loaded, 50);
    CHECK(g_held, "both files load");
    const uint32_t n = (uint32_t)strlen(CA_TEXT);
    CHECK(g_ca_bytes && g_ca_len == n + 1u && memcmp(g_ca_bytes, CA_TEXT, n) == 0 &&
              g_ca_bytes[n] == 0u,
          "the bundle is handed over with its trailing NUL counted");
    CHECK(g_nca_ids == 1, "one CA buffer acquired");
    const uint32_t id = g_nca_ids ? g_ca_ids[0] : 0u;
    CHECK(g_fsm[0].ca_target == WASMOS_CHAN_RESULT_ATTACHED && g_fsm[0].ca_target_buffer == id,
          "fs-manager writes the loader's own buffer");
    CHECK(was_released(id) && sim_buf(&g_sim, id) == 0, "the buffer is released");
    CHECK(!borrowed(id), "no borrow of it remains");
    CHECK(attachment(id) == 0, "the buffer is detached");
    CHECK(g_fs.ca_buffer_id == 0u && g_fs.ca_buffer == 0, "the loader holds no buffer");
    CHECK(g_fsm[0].opens == 1, "one channel serves both loaders");
    CHECK(log_count("tls: CA trust store loaded") == 1, "the load is logged");
}

/* A failed CA read (the file not there yet) costs an attempt and gives the
 * buffer back; fs-manager's endpoint is kept. */
static void test_ca_read_failure_releases(void) {
    setup(0);
    set_file(NET_STACK_IFCFG_PATH, IFCFG_TEXT, 0, 0);
    set_file(NET_STACK_CA_PATH, CA_TEXT, WASMOS_ERR_FS_NOT_FOUND, 0);
    net_stack_fs_kick_ifcfg(&g_fs);
    RUN_UNTIL(g_fs.ca_attempts == 1u, 50);
    CHECK(g_held, "the read fails once");
    const uint32_t id = g_nca_ids ? g_ca_ids[0] : 0u;
    CHECK(id != 0u && was_released(id) && sim_buf(&g_sim, id) == 0, "the buffer is released");
    CHECK(!borrowed(id), "no borrow of it remains");
    CHECK(attachment(id) == 0, "the buffer is detached");
    CHECK(g_fs.ca_buffer_id == 0u && !g_fs.ca_loaded, "no buffer held, not loaded");
    CHECK(g_fs.endpoint == (int32_t)g_fsm[0].ep, "the endpoint is kept");
    CHECK(g_ca_bytes == 0, "nothing handed over");
}

/* An empty CA bundle is a file read and holding no roots: the loader is done
 * without a store, logs that there is none, hands nothing over (TLS opens are
 * refused, never unverified) and gives the buffer back. READ_PATH answers an
 * empty file as a read of 0 bytes (#1241). */
static void test_an_empty_ca_bundle_is_no_store(void) {
    setup(0);
    set_file(NET_STACK_IFCFG_PATH, IFCFG_TEXT, 0, 0);
    set_file(NET_STACK_CA_PATH, "", 0, 0);
    net_stack_fs_kick_ifcfg(&g_fs);
    RUN_UNTIL(g_fs.ca_loaded, 50);
    CHECK(g_held, "the loader is done");
    CHECK(g_ca_bytes == 0, "nothing handed over");
    CHECK(log_count("tls: CA trust store loaded") == 0, "no store is reported loaded");
    CHECK(log_count("[net-stack] tls: no CA trust store\n") == 1, "the missing store is logged");
    CHECK(g_fs.ca_attempts == 1u, "one read, not retried");
    const uint32_t id = g_nca_ids ? g_ca_ids[0] : 0u;
    CHECK(id != 0u && was_released(id) && sim_buf(&g_sim, id) == 0, "the buffer is released");
    CHECK(attachment(id) == 0, "the buffer is detached");
}

/* An attach fs-manager's borrow of the buffer refuses costs an attempt and
 * gives the buffer back. */
static void test_ca_attach_refusal_releases(void) {
    setup(0);
    set_file(NET_STACK_IFCFG_PATH, IFCFG_TEXT, 0, 0);
    set_file(NET_STACK_CA_PATH, CA_TEXT, 0, 0);
    g_fail_ca_borrow = 1;
    net_stack_fs_kick_ifcfg(&g_fs);
    RUN_UNTIL(g_fs.ca_attempts == 1u, 50);
    CHECK(g_held, "the attach fails once");
    CHECK(g_fail_ca_borrow == 0, "the refused borrow was the CA buffer's");
    const uint32_t id = g_nca_ids ? g_ca_ids[0] : 0u;
    CHECK(id != 0u && was_released(id) && sim_buf(&g_sim, id) == 0, "the buffer is released");
    CHECK(attachment(id) == 0, "no attachment is left");
    CHECK(g_fs.ca_buffer_id == 0u && !g_fs.ca_read_pending, "no buffer held, no read pending");
    RUN_UNTIL(g_fs.ca_loaded, 100);
    CHECK(g_held, "the next attempt loads");
    CHECK(g_ca_bytes != 0, "and hands the bundle over");
}

/* A submit the library refuses after the attach (the attachment is smaller
 * than the range: the test attached the same buffer first, declaring 4 KiB,
 * and the acquire hands that buffer to the loader) costs an attempt, and the
 * loader drops its attachment reference and releases the buffer. */
static void test_ca_submit_refusal_releases(void) {
    setup(0);
    set_file(NET_STACK_IFCFG_PATH, IFCFG_TEXT, 0, 0);
    set_file(NET_STACK_CA_PATH, CA_TEXT, WASMOS_ERR_FS_NOT_FOUND, 0);
    net_stack_fs_kick_ifcfg(&g_fs);
    RUN_UNTIL(g_fs.ca_attempts == 1u, 50);
    CHECK(g_held, "the first CA read fails");
    uint32_t x = 0;
    CHECK(g_base_acquire(ND_BUFFER_KIND_XFER, NET_STACK_CA_CAP, &x) != 0, "the test's buffer");
    CHECK(wasmos_sys_chan_attach_buffer(&g_fs.chan, x, 4096u, WASMOS_SYS_CHAN_WRITE) == 0,
          "the test attaches it, 4 KiB");
    g_reuse_id = x;
    RUN_UNTIL(g_fs.ca_attempts == 2u, 60);
    CHECK(g_held, "the second attempt fails");
    CHECK(g_reuse_id == 0u, "the loader got the test's buffer");
    CHECK(was_released(x), "the loader releases it");
    CHECK(attachment(x) && attachment(x)->caller_refs == 1u,
          "the loader's attachment reference is dropped, the test's kept");
    CHECK(g_fs.ca_buffer_id == 0u && !g_fs.ca_read_pending, "no buffer held, no read pending");
    CHECK(g_fsm[0].reads == 2, "the refused submit reached fs-manager not at all");
}

/* fs-manager ends while it holds the CA read: the read ends PEER_GONE, which
 * costs an attempt, drops the endpoint and gives the buffer back. */
static void test_ca_peer_gone_releases(void) {
    setup(0);
    set_file(NET_STACK_IFCFG_PATH, IFCFG_TEXT, 0, 0);
    set_file(NET_STACK_CA_PATH, CA_TEXT, 0, 1);
    net_stack_fs_kick_ifcfg(&g_fs);
    RUN_UNTIL(g_fsm[0].nheld == 1 && g_fs.ifcfg_loaded, 50);
    CHECK(g_held, "the CA read is held");
    const uint32_t id = g_nca_ids ? g_ca_ids[0] : 0u;
    CHECK(id != 0u && borrowed(id), "fs-manager holds a borrow of the buffer");
    fsm_kill(&g_fsm[0]);
    run(2);
    CHECK(g_fs.ca_attempts == 1u && !g_fs.ca_read_pending, "the read ended, an attempt lost");
    CHECK(g_fs.endpoint == 0, "the endpoint is dropped");
    CHECK(was_released(id) && sim_buf(&g_sim, id) == 0, "the buffer is released");
    CHECK(attachment(id) == 0, "no attachment is left");
    CHECK(g_fs.ca_buffer_id == 0u, "no buffer held");
}

/* Without a client core each loader gives up at its first due turn, logs
 * it once, and asks nothing of anyone. */
static void test_no_client_gives_up(void) {
    setup(1);
    set_file(NET_STACK_IFCFG_PATH, IFCFG_TEXT, 0, 0);
    set_file(NET_STACK_CA_PATH, CA_TEXT, 0, 0);
    net_stack_fs_kick_ifcfg(&g_fs);
    turn();
    CHECK(g_fs.ifcfg_loaded && g_fs.ca_loaded, "both loaders are done after one turn");
    CHECK(log_count("[net-stack] no interface config\n") == 1, "the interfaces loader logs");
    CHECK(log_count("[net-stack] tls: no CA trust store\n") == 1, "the CA loader logs");
    run(100);
    CHECK(log_count("no interface config") == 1 && log_count("no CA trust store") == 1,
          "each logs once");
    CHECK(g_lookups == 0 && g_fsm[0].opens == 0, "no lookup, no open");
    CHECK(g_ifcfg_applied == 0 && g_ca_bytes == 0, "nothing applied");
}

/* fs-manager ends with nothing outstanding while the interfaces loader backs
 * off and comes back at another endpoint: the hangup drops the endpoint, so
 * the next attempt looks fs-manager up and opens to the new one; no open goes
 * to the dead endpoint and no attempt is lost. */
static void test_restart_looks_up_again(void) {
    setup(0);
    set_file(NET_STACK_IFCFG_PATH, IFCFG_TEXT, WASMOS_ERR_FS_NOT_FOUND, 0);
    set_file(NET_STACK_CA_PATH, CA_TEXT, 0, 0);
    net_stack_fs_kick_ifcfg(&g_fs);
    RUN_UNTIL(g_fs.ifcfg_attempts == 1u && g_fs.ca_loaded, 50);
    CHECK(g_held, "the interfaces file is not there yet; the CA loads");
    CHECK(g_fs.chan.state == WASMOS_SYS_CHAN_OPEN && !g_fs.ifcfg_read_pending,
          "the channel is open with nothing outstanding");
    const int lookups = g_lookups;
    fsm_kill(&g_fsm[0]);
    set_file(NET_STACK_IFCFG_PATH, IFCFG_TEXT, 0, 0);
    fsm_t* again = fsm_start(1);
    g_lookup_answer = again->ep;
    turn();
    CHECK(g_fs.endpoint == 0, "the hangup drops the dead endpoint");
    RUN_UNTIL(g_fs.ifcfg_loaded, 100);
    CHECK(g_held, "the interfaces file loads from the new fs-manager");
    CHECK(g_fs.ifcfg_attempts == 1u, "no attempt is lost to the dead endpoint");
    CHECK(g_lookups == lookups + 1, "fs-manager is looked up again");
    CHECK(again->opens == 1 && g_fs.chan.service_ep == again->ep, "the channel is the new one");
    CHECK(g_ifcfg_applied == 1, "the config is applied");
}

/* A refused open costs an attempt of each loader waiting for it, and none of
 * a loader in its backoff: the CA loader's read failed ten ticks after the
 * interfaces loader's, so it is still backing off when the interfaces loader
 * opens the channel to an fs-manager that refuses it. */
static void test_refused_open_charges_waiters_only(void) {
    setup(0);
    set_file(NET_STACK_IFCFG_PATH, IFCFG_TEXT, 0, 1);
    set_file(NET_STACK_CA_PATH, CA_TEXT, 0, 1);
    net_stack_fs_kick_ifcfg(&g_fs);
    RUN_UNTIL(g_fsm[0].nheld == 2, 50);
    CHECK(g_held, "both reads are held");
    fsm_release(&g_fsm[0], NET_STACK_IFCFG_PATH, WASMOS_ERR_FS_NOT_FOUND);
    run(2);
    CHECK(g_fs.ifcfg_attempts == 1u, "the interfaces read failed");
    run(10);
    fsm_release(&g_fsm[0], NET_STACK_CA_PATH, WASMOS_ERR_FS_NOT_FOUND);
    run(2);
    CHECK(g_fs.ca_attempts == 1u, "the CA read failed, ten ticks later");
    fsm_kill(&g_fsm[0]);
    fsm_t* refusing = fsm_start(1);
    refusing->refuse_open = 1;
    g_lookup_answer = refusing->ep;
    RUN_UNTIL(g_fs.ifcfg_attempts == 2u, 60);
    CHECK(g_held, "the refused open costs the opener");
    CHECK(refusing->opens == 1, "one open was refused");
    CHECK((int32_t)(g_sim.ticks - g_fs.ca_next_tick) < 0, "the CA loader is still backing off");
    CHECK(g_fs.ca_attempts == 1u, "and is not charged");
}

/* A read that keeps failing gives up after NET_STACK_IFCFG_MAX_ATTEMPTS, logs
 * it once and stops asking. */
static void test_gives_up_after_max_attempts(void) {
    setup(0);
    set_file(NET_STACK_IFCFG_PATH, IFCFG_TEXT, WASMOS_ERR_FS_NOT_FOUND, 0);
    set_file(NET_STACK_CA_PATH, CA_TEXT, 0, 0);
    net_stack_fs_kick_ifcfg(&g_fs);
    RUN_UNTIL(g_fs.ifcfg_loaded,
              (int)(NET_STACK_IFCFG_MAX_ATTEMPTS + 2u) * (int)(NET_STACK_IFCFG_RETRY_TICKS + 4u));
    CHECK(g_held, "the interfaces loader gives up");
    CHECK(g_fs.ifcfg_attempts == NET_STACK_IFCFG_MAX_ATTEMPTS, "after the maximum attempts");
    CHECK(log_count("[net-stack] no interface config\n") == 1, "logged once");
    const int reads = g_fsm[0].reads;
    run(200);
    CHECK(g_fsm[0].reads == reads, "no more reads");
    CHECK(g_ifcfg_applied == 0, "nothing applied");
}

/* The record is opened afresh only once the old channel is CLOSED with
 * nothing of its requests outstanding: a CLOSED record while a loader's read
 * is still pending (state set here, as no fault reaches it otherwise) is not
 * reopened, and is once the read has ended. */
static void test_reopen_only_closed_and_idle(void) {
    setup(0);
    set_file(NET_STACK_IFCFG_PATH, IFCFG_TEXT, 0, 0);
    set_file(NET_STACK_CA_PATH, CA_TEXT, 0, 1);
    net_stack_fs_kick_ifcfg(&g_fs);
    RUN_UNTIL(g_fsm[0].nheld == 1 && g_fs.ifcfg_loaded, 50);
    CHECK(g_held, "the CA read is held");
    fsm_kill(&g_fsm[0]);
    set_file(NET_STACK_CA_PATH, CA_TEXT, 0, 0);
    fsm_t* again = fsm_start(1);
    g_lookup_answer = again->ep;
    run(2);
    CHECK(g_fs.chan.state == WASMOS_SYS_CHAN_CLOSED && g_fs.ca_attempts == 1u,
          "the channel is closed and the CA read ended");
    g_fs.ifcfg_read_pending = 1u;
    run(NET_STACK_CA_RETRY_TICKS + 20);
    CHECK(g_fs.endpoint == (int32_t)again->ep, "the CA loader looked fs-manager up");
    CHECK(again->opens == 0 && g_fs.chan.state == WASMOS_SYS_CHAN_CLOSED,
          "no open while a read of the old channel is pending");
    CHECK(g_fs.ca_attempts == 1u, "waiting costs no attempt");
    g_fs.ifcfg_read_pending = 0u;
    RUN_UNTIL(g_fs.ca_loaded, 50);
    CHECK(g_held, "the CA loads once nothing is outstanding");
    CHECK(again->opens == 1, "one open");
}

/* A request of the loaders' own, made on the loaders' channel through the
 * library's API: the states the reopen guard waits out arise only from
 * requests no loader owns. */
static wasmos_sys_chan_op_t g_test_op;

static void test_op_done(void* user, wasmos_sys_chan_op_t* op) {
    (void)user;
    (void)op;
}

static uint32_t path_req(uint8_t* out, uint32_t cap, const char* path) {
    const uint32_t n = (uint32_t)strlen(path);
    const wasmos_fs_path_req_t head = {.path_len = n};
    if (sizeof(head) + n > cap) {
        return 0u;
    }
    memcpy(out, &head, sizeof(head));
    memcpy(out + sizeof(head), path, n);
    return (uint32_t)sizeof(head) + n;
}

/* fs-manager's name unanswered: the first miss asks again for the legacy
 * name "fs" after the asking loader's retry interval, at no attempt's cost;
 * the second miss costs the asker an attempt, and the next lookup starts over
 * at "fs.vfs". */
static void test_lookup_miss_falls_back_then_charges(void) {
    setup(0);
    set_file(NET_STACK_IFCFG_PATH, IFCFG_TEXT, 0, 0);
    g_lookup_answer = 0u;
    net_stack_fs_kick_ifcfg(&g_fs);
    RUN_UNTIL(g_lookups == 1, 10);
    CHECK(g_held && strcmp(g_lookup_names[0], "fs.vfs") == 0, "the first lookup asks fs.vfs");
    CHECK(g_lookup_loader == NET_STACK_LOADER_IFCFG, "for the interfaces loader");
    turn();
    CHECK(g_fs.ifcfg_attempts == 0u && g_fs.ca_attempts == 0u, "the first miss charges no one");
    RUN_UNTIL(g_lookups == 2, 60);
    CHECK(g_held && strcmp(g_lookup_names[1], "fs") == 0, "the second lookup asks fs");
    CHECK(g_lookup_ticks[1] - g_lookup_ticks[0] >= NET_STACK_IFCFG_RETRY_TICKS,
          "after the interfaces loader's retry interval");
    turn();
    CHECK(g_fs.ifcfg_attempts == 1u && g_fs.ca_attempts == 0u, "the second miss charges the asker");
    RUN_UNTIL(g_lookups == 3, 60);
    CHECK(g_held && strcmp(g_lookup_names[2], "fs.vfs") == 0, "the next lookup starts at fs.vfs");
    CHECK(g_lookup_ticks[2] - g_lookup_ticks[1] >= NET_STACK_IFCFG_RETRY_TICKS,
          "again after the retry interval");
}

/* Once the interfaces loader is done, a lookup the CA loader makes for an
 * endpoint lost since costs the CA loader its attempts, and the interfaces
 * loader none. */
static void test_ca_lookup_miss_charges_ca(void) {
    setup(0);
    set_file(NET_STACK_IFCFG_PATH, IFCFG_TEXT, 0, 0);
    set_file(NET_STACK_CA_PATH, CA_TEXT, 0, 1);
    net_stack_fs_kick_ifcfg(&g_fs);
    RUN_UNTIL(g_fsm[0].nheld == 1 && g_fs.ifcfg_loaded, 50);
    CHECK(g_held, "the CA read is held");
    fsm_kill(&g_fsm[0]);
    g_lookup_answer = 0u;
    run(2);
    CHECK(g_fs.ca_attempts == 1u && g_fs.endpoint == 0, "fs-manager ended; the CA read failed");
    const int base = g_lookups;
    RUN_UNTIL(g_lookups == base + 1, 60);
    CHECK(g_held && g_lookup_loader == NET_STACK_LOADER_CA, "the CA loader looks fs-manager up");
    CHECK(strcmp(g_lookup_names[base], "fs.vfs") == 0, "as fs.vfs");
    turn();
    CHECK(g_fs.ca_attempts == 1u && g_fs.ifcfg_attempts == 0u, "the first miss charges no one");
    RUN_UNTIL(g_lookups == base + 2, 60);
    CHECK(g_held && strcmp(g_lookup_names[base + 1], "fs") == 0, "then as fs");
    CHECK(g_lookup_ticks[base + 1] - g_lookup_ticks[base] >= NET_STACK_CA_RETRY_TICKS,
          "after the CA loader's retry interval");
    turn();
    CHECK(g_fs.ca_attempts == 2u, "the second miss charges the CA loader");
    CHECK(g_fs.ifcfg_attempts == 0u, "and not the interfaces loader");
}

/* fs-manager never found: the interfaces loader gives up at its maximum and
 * says why. */
static void test_lookup_never_answered_gives_up(void) {
    setup(0);
    g_lookup_answer = 0u;
    net_stack_fs_kick_ifcfg(&g_fs);
    RUN_UNTIL(g_fs.ifcfg_loaded,
              (int)(NET_STACK_IFCFG_MAX_ATTEMPTS + 2u) * 2 *
                  (int)(NET_STACK_IFCFG_RETRY_TICKS + 4u));
    CHECK(g_held, "the interfaces loader gives up");
    CHECK(g_fs.ifcfg_attempts == NET_STACK_IFCFG_MAX_ATTEMPTS, "after the maximum attempts");
    CHECK(log_count("[net-stack] no interface config (fs unavailable)\n") == 1,
          "it logs that fs-manager is unavailable, once");
    CHECK(g_fsm[0].opens == 0 && g_ifcfg_applied == 0, "no open, nothing applied");
}

/* The open's deadline bounds the owner's idle wait while the open is in
 * flight: net_stack_fs_next_deadline names it, NET_STACK_FS_OPEN_TIMEOUT_MS
 * after the open, and nothing once both files are read (the reads carry no
 * deadline) or once the loaders without a client core gave up. */
static void test_next_deadline_bounds_open(void) {
    setup(0);
    set_file(NET_STACK_IFCFG_PATH, IFCFG_TEXT, 0, 0);
    net_stack_fs_kick_ifcfg(&g_fs);
    g_fsm[0].live = 0; /* fs-manager takes no turn: the open stays in flight */
    RUN_UNTIL(g_fs.chan_opening, 10);
    CHECK(g_held, "the open is in flight");
    const uint32_t opened_at = g_sim.ticks - 1u; /* the turn that opened it */
    uint32_t tick = 0u;
    const uint32_t bound =
        opened_at +
        (uint32_t)(((uint64_t)NET_STACK_FS_OPEN_TIMEOUT_MS * WASMOS_SCHED_TICK_HZ + 999u) / 1000u);
    CHECK(net_stack_fs_next_deadline(&g_fs, &tick) == 1, "the open's deadline is named");
    CHECK((int32_t)(tick - bound) >= -1 && (int32_t)(tick - bound) <= 1,
          "NET_STACK_FS_OPEN_TIMEOUT_MS after the open");
    g_fsm[0].live = 1;
    set_file(NET_STACK_CA_PATH, CA_TEXT, 0, 0);
    RUN_UNTIL(g_fs.ifcfg_loaded && g_fs.ca_loaded, 20);
    CHECK(g_held, "the open is answered and both files load");
    CHECK(net_stack_fs_next_deadline(&g_fs, &tick) == 0, "no deadline once both loaders are done");

    setup(1);
    turn();
    CHECK(g_fs.ca_loaded, "without a client core the CA loader gives up at its first turn");
    CHECK(net_stack_fs_next_deadline(&g_fs, &tick) == 0, "then there is no deadline");
}

/* Whether net_stack_fs_next_deadline names `expect`, and that tick is ahead
 * of now. */
static int deadline_is_ahead(uint32_t expect) {
    uint32_t tick = 0u;
    return net_stack_fs_next_deadline(&g_fs, &tick) == 1 && tick == expect &&
           (int32_t)(tick - g_sim.ticks) > 0;
}

/* Whether net_stack_fs_next_deadline names a tick that has come. */
static int deadline_is_due(void) {
    uint32_t tick = 0u;
    return net_stack_fs_next_deadline(&g_fs, &tick) == 1 && (int32_t)(tick - g_sim.ticks) <= 0;
}

/* A loader that will take a step at its next turn is due now: one just
 * kicked, and one without a client core, which gives up at that turn. Once
 * it has given up it names nothing. */
static void test_next_deadline_names_due_loader(void) {
    setup(0);
    set_file(NET_STACK_IFCFG_PATH, IFCFG_TEXT, 0, 0);
    uint32_t tick = 0u;
    CHECK(net_stack_fs_next_deadline(&g_fs, &tick) == 0,
          "the CA loader waits for the interfaces loader: nothing is due");
    net_stack_fs_kick_ifcfg(&g_fs);
    CHECK(deadline_is_due(), "the kicked interfaces loader is due now");
    turn();
    CHECK(g_fs.lookup_pending, "its turn looks fs-manager up");
    CHECK(net_stack_fs_next_deadline(&g_fs, &tick) == 0, "a pending lookup has no deadline");

    setup(1);
    net_stack_fs_kick_ifcfg(&g_fs);
    CHECK(deadline_is_due(), "without a client core the kicked loaders are due now");
    turn();
    CHECK(g_fs.ifcfg_loaded && g_fs.ca_loaded, "and give up at their turn");
    CHECK(net_stack_fs_next_deadline(&g_fs, &tick) == 0, "then nothing is due");
}

/* A loader in its backoff names the tick it retries at: after a lookup miss
 * (the fall back to "fs"), a failed read, a refused lookup and a CA buffer
 * that could not be acquired. The retry then happens at that tick. */
static void test_next_deadline_names_loader_backoff(void) {
    setup(0);
    set_file(NET_STACK_IFCFG_PATH, IFCFG_TEXT, 0, 0);
    g_lookup_answer = 0u;
    net_stack_fs_kick_ifcfg(&g_fs);
    RUN_UNTIL(g_lookups == 1, 10);
    turn();
    CHECK(g_fs.lookup_stage == 1u && !g_fs.lookup_pending, "the first miss falls back to fs");
    CHECK(deadline_is_ahead(g_fs.ifcfg_next_tick), "the interfaces loader names its retry tick");

    setup(0);
    set_file(NET_STACK_IFCFG_PATH, IFCFG_TEXT, WASMOS_ERR_FS_NOT_FOUND, 0);
    set_file(NET_STACK_CA_PATH, CA_TEXT, 0, 1);
    net_stack_fs_kick_ifcfg(&g_fs);
    RUN_UNTIL(g_fs.ifcfg_attempts == 1u && g_fsm[0].nheld == 1, 50);
    CHECK(g_held, "the interfaces read failed; the CA read is held");
    CHECK(deadline_is_ahead(g_fs.ifcfg_next_tick), "the failed read names its retry tick");

    setup(0);
    set_file(NET_STACK_IFCFG_PATH, IFCFG_TEXT, 0, 0);
    g_lookup_fail = 1;
    net_stack_fs_kick_ifcfg(&g_fs);
    turn();
    CHECK(g_lookups == 0 && !g_fs.lookup_pending, "the lookup was refused");
    CHECK(deadline_is_ahead(g_fs.ifcfg_next_tick), "the refused lookup names its retry tick");
    const uint32_t retry = g_fs.ifcfg_next_tick;
    RUN_UNTIL(g_lookups == 1, 60);
    CHECK(g_held && g_lookup_ticks[0] == retry, "the lookup is asked again at that tick");

    setup(0);
    set_file(NET_STACK_IFCFG_PATH, IFCFG_TEXT, 0, 0);
    set_file(NET_STACK_CA_PATH, CA_TEXT, 0, 0);
    g_fail_ca_acquire = 1;
    net_stack_fs_kick_ifcfg(&g_fs);
    RUN_UNTIL(g_fs.ifcfg_loaded && !g_fail_ca_acquire, 50);
    CHECK(g_held && g_fs.ca_buffer_id == 0u, "the CA buffer could not be acquired");
    CHECK(deadline_is_ahead(g_fs.ca_next_tick), "the CA loader names its retry tick");
    RUN_UNTIL(g_fs.ca_loaded, 60);
    CHECK(g_held && g_ca_bytes != 0, "the retry loads the bundle");
}

/* A read that ends WASMOS_ERR_CHAN_CLOSED or WASMOS_PEER_GONE with no
 * hangup (here a completion carrying the code, as fs-manager forwarding a
 * backend's end reports it) drops the endpoint, and the next attempt looks
 * fs-manager up again. */
static void test_closed_end_without_hangup_drops_endpoint(void) {
    static const int32_t codes[2] = {WASMOS_ERR_CHAN_CLOSED, WASMOS_PEER_GONE};
    for (int i = 0; i < 2; ++i) {
        setup(0);
        set_file(NET_STACK_IFCFG_PATH, IFCFG_TEXT, codes[i], 0);
        net_stack_fs_kick_ifcfg(&g_fs);
        RUN_UNTIL(g_fs.ifcfg_attempts == 1u, 50);
        CHECK(g_held, "the read ends with the code");
        CHECK(g_fs.endpoint == 0, "the endpoint is dropped");
        CHECK(sim_ep(&g_sim, g_hangup_ep)->n == 0, "no hangup came");
        const int lookups = g_lookups;
        RUN_UNTIL(g_lookups == lookups + 1, 60);
        CHECK(g_held, "the next attempt looks fs-manager up");
    }
}

/* A CLOSED record whose result buffer still has a slice held (a request of
 * the test's own on the loaders' channel, completed and not released) is not
 * reopened; once the slice is given back it is. */
static void test_reopen_waits_for_held_slice(void) {
    static char slice_text[1025];
    memset(slice_text, 's', sizeof(slice_text) - 1u);
    setup(0);
    set_file(NET_STACK_IFCFG_PATH, IFCFG_TEXT, 0, 0);
    set_file(NET_STACK_CA_PATH, CA_TEXT, 0, 1);
    set_file("/slice", slice_text, 0, 0);
    net_stack_fs_kick_ifcfg(&g_fs);
    RUN_UNTIL(g_fsm[0].nheld == 1 && g_fs.ifcfg_loaded, 50);
    CHECK(g_held, "the CA read is held");
    uint8_t req[64];
    const uint32_t len = path_req(req, sizeof(req), "/slice");
    memset(&g_test_op, 0, sizeof(g_test_op));
    CHECK(wasmos_sys_chan_submit_cb(&g_fs.chan,
                                    &g_test_op,
                                    FS_IPC_READ_PATH_REQ,
                                    req,
                                    len,
                                    2048u,
                                    0,
                                    0u,
                                    test_op_done,
                                    0) == 0,
          "the test's read is taken");
    run(3);
    CHECK(g_test_op.status == 0 && g_test_op.holds_slice && g_fs.chan.done_slices == 1u,
          "its result is a slice, held");
    fsm_kill(&g_fsm[0]);
    set_file(NET_STACK_CA_PATH, CA_TEXT, 0, 0);
    fsm_t* again = fsm_start(1);
    g_lookup_answer = again->ep;
    run(2);
    CHECK(g_fs.chan.state == WASMOS_SYS_CHAN_CLOSED && g_fs.chan.done_slices == 1u,
          "the channel is closed with the slice held");
    run(NET_STACK_CA_RETRY_TICKS + 20);
    CHECK(g_fs.endpoint == (int32_t)again->ep, "the CA loader looked fs-manager up");
    CHECK(again->opens == 0 && g_fs.chan.state == WASMOS_SYS_CHAN_CLOSED,
          "no open while the slice is held");
    CHECK(g_fs.ca_attempts == 1u, "waiting costs no attempt");
    wasmos_sys_chan_release_result(&g_fs.chan, &g_test_op);
    RUN_UNTIL(g_fs.ca_loaded, 50);
    CHECK(g_held && again->opens == 1, "the slice given back, the record reopens and the CA loads");
}

/* A CLOSED record with a request still admitted (a close the test made
 * expired while fs-manager held a request of the test's own with an
 * ATTACHED target, which keeps it until fs-manager's end) is not reopened;
 * after fs-manager's end it is. net-stack itself never closes its channel,
 * so only a request no loader owns leaves this state. */
static void test_reopen_waits_for_admitted(void) {
    setup(0);
    set_file(NET_STACK_IFCFG_PATH, IFCFG_TEXT, 0, 0);
    set_file(NET_STACK_CA_PATH, CA_TEXT, WASMOS_ERR_FS_NOT_FOUND, 0);
    set_file("/hold", "held", 0, 1);
    net_stack_fs_kick_ifcfg(&g_fs);
    RUN_UNTIL(g_fs.ca_attempts == 1u && g_fs.ifcfg_loaded, 50);
    CHECK(g_held, "the CA read failed once; the interfaces file loaded");
    uint32_t y = 0u;
    CHECK(g_base_acquire(ND_BUFFER_KIND_XFER, 8192u, &y) != 0, "the test's buffer");
    CHECK(wasmos_sys_chan_attach_buffer(&g_fs.chan, y, 8192u, WASMOS_SYS_CHAN_WRITE) == 0,
          "attached");
    uint8_t req[64];
    const uint32_t len = path_req(req, sizeof(req), "/hold");
    const wasmos_sys_chan_target_t target = {
        .buffer_id = y, .offset = 0u, .capacity = 4096u, .rights = WASMOS_SYS_CHAN_WRITE};
    memset(&g_test_op, 0, sizeof(g_test_op));
    CHECK(wasmos_sys_chan_submit_to_cb(&g_fs.chan,
                                       &g_test_op,
                                       FS_IPC_READ_PATH_REQ,
                                       req,
                                       len,
                                       &target,
                                       0,
                                       0u,
                                       test_op_done,
                                       0) == 0,
          "the test's ATTACHED read is taken");
    run(2);
    CHECK(g_fsm[0].nheld == 1, "fs-manager holds it");
    g_fsm[0].live = 0; /* fs-manager takes no turn: the close is never acknowledged */
    CHECK(wasmos_sys_chan_close_cb(&g_fs.chan, 100, 0, 0) == 0, "the test closes the channel");
    run(NET_STACK_CA_RETRY_TICKS + 20);
    CHECK(g_fs.chan.state == WASMOS_SYS_CHAN_CLOSED && g_fs.chan.admitted != 0,
          "the close expired with the request admitted");
    CHECK(!g_fs.chan_opening && g_fsm[0].opens == 1, "no open while it is admitted");
    CHECK(g_fs.ca_attempts == 1u, "waiting costs no attempt");
    fsm_kill(&g_fsm[0]);
    set_file(NET_STACK_CA_PATH, CA_TEXT, 0, 0);
    fsm_t* again = fsm_start(1);
    g_lookup_answer = again->ep;
    RUN_UNTIL(g_fs.ca_loaded, 80);
    CHECK(g_held && again->opens == 1,
          "after fs-manager's end the record reopens and the CA loads");
}

static int run_case(const char* name, void (*fn)(void)) {
    fflush(NULL);
    pid_t pid = fork();
    if (pid == 0) {
        (void)alarm(CASE_TIMEOUT_S);
        fn();
        printf("  %s: %d checks, %d failures\n", name, g_checks, g_failures);
        fflush(NULL);
        _exit(g_failures ? 1 : 0);
    }
    int status = 0;
    if (pid < 0 || waitpid(pid, &status, 0) != pid || !WIFEXITED(status) ||
        WEXITSTATUS(status) != 0) {
        printf("  [FAIL] %s\n", name);
        return 1;
    }
    return 0;
}

int main(void) {
    int failed = 0;
    printf("test_net_stack_fs\n");
    failed += run_case("ifcfg_loads_and_applies", test_ifcfg_loads_and_applies);
    failed += run_case("ca_loads_into_attached_buffer", test_ca_loads_into_attached_buffer);
    failed += run_case("ca_read_failure_releases", test_ca_read_failure_releases);
    failed += run_case("an_empty_ca_bundle_is_no_store", test_an_empty_ca_bundle_is_no_store);
    failed += run_case("ca_attach_refusal_releases", test_ca_attach_refusal_releases);
    failed += run_case("ca_submit_refusal_releases", test_ca_submit_refusal_releases);
    failed += run_case("ca_peer_gone_releases", test_ca_peer_gone_releases);
    failed += run_case("no_client_gives_up", test_no_client_gives_up);
    failed += run_case("restart_looks_up_again", test_restart_looks_up_again);
    failed += run_case("refused_open_charges_waiters_only", test_refused_open_charges_waiters_only);
    failed += run_case("gives_up_after_max_attempts", test_gives_up_after_max_attempts);
    failed += run_case("reopen_only_closed_and_idle", test_reopen_only_closed_and_idle);
    failed +=
        run_case("lookup_miss_falls_back_then_charges", test_lookup_miss_falls_back_then_charges);
    failed += run_case("ca_lookup_miss_charges_ca", test_ca_lookup_miss_charges_ca);
    failed += run_case("lookup_never_answered_gives_up", test_lookup_never_answered_gives_up);
    failed += run_case("next_deadline_bounds_open", test_next_deadline_bounds_open);
    failed += run_case("next_deadline_names_due_loader", test_next_deadline_names_due_loader);
    failed +=
        run_case("next_deadline_names_loader_backoff", test_next_deadline_names_loader_backoff);
    failed += run_case("closed_end_without_hangup_drops_endpoint",
                       test_closed_end_without_hangup_drops_endpoint);
    failed += run_case("reopen_waits_for_held_slice", test_reopen_waits_for_held_slice);
    failed += run_case("reopen_waits_for_admitted", test_reopen_waits_for_admitted);
    printf("  %d cases failed\n", failed);
    return failed ? 1 : 0;
}
