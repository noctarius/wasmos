/* test_libsys_chan_native.c -- host tests for the native glue of the
 * completion-channel client (src/libsys/native/chan_native.c: the kernel ops
 * over wasmos_driver_api_t and the loop form on the native event loop;
 * contract in wasmos/libsys_native.h, "completion channels", and
 * wasmos/chan.h; docs/architecture/33-completion-ports.md, "Native clients
 * and the native kernel ops").
 *
 * The process under test is one chan_sim party (context PROC_CTX). Its
 * driver API is this file's table over chan_sim.c's simulated kernel, so
 * chan.c and chan_native.c run unmodified on the native event loop
 * (src/shared/libsys/event_loop.c). The services are further chan_sim parties
 * in this thread, served by the library's service core over chan_sim's own
 * kernel ops; a park of the process gives them their turn, as the kernel's
 * scheduler would while the process waits. A park whose set has nothing
 * ready moves the clock to its bound, and an unbounded one counts a stall
 * (nothing could ever end it).
 *
 * Each case runs in a process of its own: loop-form clients live as long as
 * their process. */
#include <stdio.h>
#include <string.h>
#include <sys/wait.h>

#include "chan_sim.h"
#include "wasmos/libsys_native.h"
#include "wasmos_driver_abi.h"

/* The host's fork and _exit, for run_case. libsys_native.c needs the WASMOS
 * libc's <string.h> (str_copy_bytes), so src/libc/include precedes the
 * host's headers here, and its <unistd.h> is the WASMOS libc's, which has
 * neither. */
pid_t fork(void);
void _exit(int status) __attribute__((noreturn));

static int g_failures;
static int g_checks;

/* Client and service cores live as long as their process and have no
 * teardown, so the cores each case leaves behind are not leaks. */
const char* __asan_default_options(void);  // NOLINT(bugprone-reserved-identifier): ASan's hook
const char* __asan_default_options(void) { // NOLINT(bugprone-reserved-identifier)
    return "detect_leaks=0";
}

#define CHECK(cond, msg)                                                                           \
    do {                                                                                           \
        g_checks++;                                                                                \
        if (!(cond)) {                                                                             \
            g_failures++;                                                                          \
            printf("  [FAIL] %s (%s:%d)\n", (msg), __FILE__, __LINE__);                            \
        }                                                                                          \
    } while (0)

#define PROC_CTX 1u
#define SVC_CTX 2u
#define PROTO 0x7E57u
/* OP_ECHO completes with its payload as the result; OP_FILL with result_max
 * bytes of fill_byte(i); OP_HOLD is never answered. */
#define OP_ECHO 1u
#define OP_FILL 2u
#define OP_HOLD 3u

static uint8_t fill_byte(uint32_t i) {
    return (uint8_t)((i * 7u) ^ 0x5Au);
}

/* ------------------------------------------------ the process's driver API */

static kparty_t g_proc;
static int g_stalls;
static int g_waits;
static uint32_t g_listen_eps[WASMOS_SYS_NATIVE_LOOP_SELECT_EPS];
static uint32_t g_listen_count;
static void (*g_step)(void);

static void* api_acquire(uint32_t kind, uint32_t size, uint32_t* out_id) {
    (void)kind;
    void* base = 0;
    uint32_t got = 0;
    return k_acquire(&g_proc, size, out_id, &base, &got) == 0 ? base : 0;
}

static int api_release(uint32_t id) {
    k_release(&g_proc, id);
    return 0;
}

static int api_borrow(uint32_t grantee_ep, uint32_t id, uint32_t flags) {
    return k_borrow(&g_proc, grantee_ep, id, flags);
}

static int api_unborrow(uint32_t borrow) {
    return k_unborrow(&g_proc, borrow);
}

static int api_lent_borrow_context(uint32_t id, uint32_t lender, uint32_t flags) {
    return k_lent_borrow(&g_proc, id, lender, flags);
}

static int api_borrow_size(uint32_t borrow) {
    return k_borrow_size(&g_proc, borrow);
}

static void* api_map_borrowed(uint32_t kind, uint32_t id, uint32_t borrow) {
    (void)kind;
    void* base = 0;
    return k_map(&g_proc, id, borrow, &base) == 0 ? base : 0;
}

static int api_unmap_borrowed(uint32_t borrow) {
    k_unmap(&g_proc, borrow);
    return 0;
}

static uint32_t api_borrowed_size(uint32_t borrow) {
    sborrow_t* b = sim_borrow(&g_sim, borrow);
    return b ? sim_buf(&g_sim, b->buffer)->size : 0u;
}

static int api_notification_create(uint32_t* out_ep) {
    *out_ep = (uint32_t)k_notification_create(&g_proc);
    return 0;
}

static int api_notify(uint32_t sender, uint32_t ep) {
    (void)sender;
    return k_notify(&g_proc, ep);
}

static int api_notification_take(uint32_t owner, uint32_t ep) {
    (void)owner;
    return k_take(&g_proc, ep);
}

static int api_notify_grant(uint32_t owner, uint32_t bell, uint32_t grantee_ep) {
    (void)owner;
    return k_grant(&g_proc, bell, grantee_ep);
}

static int api_notify_revoke(uint32_t owner, uint32_t bell, uint32_t ctx) {
    (void)owner;
    return k_revoke(&g_proc, bell, ctx);
}

static int api_peer_await(uint32_t caller, uint32_t waiter, uint32_t awaited) {
    (void)caller;
    return k_peer_await(&g_proc, waiter, awaited);
}

static int api_endpoint_owner(uint32_t ep, uint32_t* out_owner) {
    int32_t owner = k_endpoint_owner(&g_proc, ep);
    if (owner < 0) {
        return owner;
    }
    *out_owner = (uint32_t)owner;
    return 0;
}

static uint32_t api_ticks(void) {
    return g_sim.ticks;
}

static uint32_t api_current_pid(void) {
    return PROC_CTX;
}

static int api_send(uint32_t sender, uint32_t ep, const nd_ipc_message_t* m) {
    (void)sender;
    sep_t* e = sim_ep(&g_sim, ep);
    if (!e || !e->live) {
        return WASMOS_NOENT;
    }
    wasmos_sys_chan_msg_t sm = {m->type, m->source, m->arg0, m->arg1, m->arg2, m->arg3};
    sim_post(&g_sim, ep, sm);
    return 0;
}

/* driver_api ipc_recv: 0 delivered a message, 1 the endpoint is empty. A
 * kernel-owed message (a hangup) comes from no endpoint. */
static int api_recv(uint32_t receiver, uint32_t ep, nd_ipc_message_t* out) {
    (void)receiver;
    wasmos_sys_chan_msg_t m;
    if (!sim_take_msg(&g_sim, ep, &m)) {
        return 1;
    }
    memset(out, 0, sizeof(*out));
    out->type = m.type;
    out->source = m.type == WASMOS_IPC_HANGUP ? WASMOS_SYS_NATIVE_ENDPOINT_NONE : m.source;
    out->destination = ep;
    out->arg0 = m.arg0;
    out->arg1 = m.arg1;
    out->arg2 = m.arg2;
    out->arg3 = m.arg3;
    return 0;
}

static int api_select_listen(uint32_t owner, const uint32_t* eps, uint32_t count,
                             uint32_t* out_id) {
    (void)owner;
    g_listen_count = count;
    for (uint32_t i = 0; i < count && i < WASMOS_SYS_NATIVE_LOOP_SELECT_EPS; ++i) {
        g_listen_eps[i] = eps[i];
    }
    *out_id = 77u;
    return 0;
}

/* Whether a watched endpoint would end the wait: a queued message or a raised
 * notification. */
static int set_ready(uint32_t* out_ep) {
    for (uint32_t i = 0; i < g_listen_count; ++i) {
        sep_t* e = sim_ep(&g_sim, g_listen_eps[i]);
        if (e && (e->n > 0 || (e->notif && e->count > 0))) {
            *out_ep = g_listen_eps[i];
            return 1;
        }
    }
    return 0;
}

static int api_select_wait(uint32_t id, uint32_t owner, uint32_t* out_ep, uint32_t timeout_ms) {
    (void)id;
    (void)owner;
    g_waits++;
    if (g_step) {
        g_step();
    }
    if (set_ready(out_ep)) {
        return 0;
    }
    if (timeout_ms == 0u) {
        g_stalls++;
        return WASMOS_TIMEOUT;
    }
    g_sim.ticks += (uint32_t)(((uint64_t)timeout_ms * WASMOS_SCHED_TICK_HZ + 999u) / 1000u);
    if (g_step) {
        g_step();
    }
    return set_ready(out_ep) ? 0 : WASMOS_TIMEOUT;
}

static void api_select_destroy(uint32_t id, uint32_t owner) {
    (void)id;
    (void)owner;
}

static wasmos_driver_api_t g_api;

static void api_reset(void) {
    sim_clear();
    g_proc.s = &g_sim;
    g_proc.ctx = PROC_CTX;
    g_stalls = 0;
    g_waits = 0;
    g_listen_count = 0;
    g_step = 0;
    memset(&g_api, 0, sizeof(g_api));
    g_api.xfer_buffer_acquire = api_acquire;
    g_api.xfer_buffer_release = api_release;
    g_api.xfer_buffer_borrow = api_borrow;
    g_api.xfer_buffer_unborrow = api_unborrow;
    g_api.xfer_buffer_lent_borrow_context = api_lent_borrow_context;
    g_api.xfer_buffer_borrow_size = api_borrow_size;
    g_api.xfer_buffer_map_borrowed = api_map_borrowed;
    g_api.xfer_buffer_unmap_borrowed = api_unmap_borrowed;
    g_api.xfer_buffer_borrowed_size = api_borrowed_size;
    g_api.ipc_notification_create = api_notification_create;
    g_api.ipc_notify = api_notify;
    g_api.ipc_notification_take = api_notification_take;
    g_api.ipc_notify_grant = api_notify_grant;
    g_api.ipc_notify_revoke = api_notify_revoke;
    g_api.ipc_peer_await = api_peer_await;
    g_api.ipc_endpoint_owner = api_endpoint_owner;
    g_api.sched_ticks = api_ticks;
    g_api.sched_current_pid = api_current_pid;
    g_api.ipc_send = api_send;
    g_api.ipc_recv = api_recv;
    g_api.ipc_select_listen = api_select_listen;
    g_api.ipc_select_wait = api_select_wait;
    g_api.ipc_select_destroy = api_select_destroy;
}

/* ------------------------------------------------------------ the service */

typedef struct {
    kparty_t kp;
    uint32_t ep;
    wasmos_sys_chan_service_t svc;
    int live;
    int holds;
} svc_t;

static svc_t g_svc;

static int32_t s_on_open(wasmos_sys_chan_service_t* svc, wasmos_sys_chan_svc_chan_t* chan,
                         uint32_t context, void* user) {
    (void)svc;
    (void)chan;
    (void)context;
    (void)user;
    return 0;
}

static int32_t s_on_request(wasmos_sys_chan_service_t* svc, const wasmos_sys_chan_req_t* req,
                            void* user) {
    svc_t* s = user;
    if (req->opcode == OP_HOLD) {
        s->holds++;
        return 0;
    }
    uint32_t reply[4] = {req->opcode + 1u, req->length, 0, 0};
    if (req->opcode == OP_FILL) {
        static uint8_t fill[65536];
        uint32_t n = req->result_max < sizeof(fill) ? req->result_max : (uint32_t)sizeof(fill);
        for (uint32_t i = 0; i < n; ++i) {
            fill[i] = fill_byte(i);
        }
        reply[1] = n;
        (void)wasmos_sys_chan_complete(svc, req->ref, 0, reply, fill, n);
        return 0;
    }
    uint32_t n = req->length < req->result_max ? req->length : req->result_max;
    (void)wasmos_sys_chan_complete(svc, req->ref, 0, reply, req->payload, n);
    return 0;
}

static void s_on_drop(wasmos_sys_chan_service_t* svc, wasmos_sys_chan_svc_chan_t* chan,
                      uint32_t context, void* user) {
    (void)svc;
    (void)chan;
    (void)context;
    (void)user;
}

static const wasmos_sys_chan_service_ops_t g_sops = {s_on_open, s_on_request, s_on_drop, 0};

/* The service's turn: its messages, then its poll. */
static void step_service(void) {
    for (int round = 0; round < 4 && g_svc.live; ++round) {
        wasmos_sys_chan_msg_t m;
        while (sim_take_msg(&g_sim, g_svc.ep, &m)) {
            (void)wasmos_sys_chan_service_on_message(&g_svc.svc, &m);
        }
        wasmos_sys_chan_service_poll(&g_svc.svc);
    }
}

/* ------------------------------------------------------------ fixtures */

static wasmos_sys_native_event_loop_t g_loop;
static wasmos_sys_chan_t g_chan;

static void setup(void) {
    api_reset();
    memset(&g_svc, 0, sizeof(g_svc));
    g_svc.kp.s = &g_sim;
    g_svc.kp.ctx = SVC_CTX;
    g_svc.ep = sim_ep_create(&g_sim, SVC_CTX, 0);
    wasmos_sys_chan_limits_t l;
    memset(&l, 0, sizeof(l));
    l.protocol = PROTO;
    CHECK(wasmos_sys_chan_service_init_ops(&g_svc.svc, &g_kops, &g_svc.kp, &l, &g_sops, &g_svc) ==
              0,
          "service init");
    g_svc.live = 1;
    g_step = step_service;
    wasmos_sys_native_event_loop_init(&g_loop, &g_api, sim_ep_create(&g_sim, PROC_CTX, 0), 1u);
    memset(&g_chan, 0, sizeof(g_chan));
}

/* Poll the loop until `f` settles, parking between polls as a service's idle
 * hook does, at most `rounds` times. */
static void run_until(const wasmos_future_t* f, int rounds) {
    for (int i = 0; i < rounds && f->state == WASMOS_FUTURE_PENDING; ++i) {
        (void)wasmos_sys_native_event_loop_poll(&g_loop, 8);
        if (f->state != WASMOS_FUTURE_PENDING) {
            break;
        }
        (void)wasmos_sys_native_event_loop_park(&g_loop, 50);
    }
}

/* Every size the default but a 16 KiB result buffer, for SLICE results. */
static const wasmos_sys_chan_params_t g_params = {.result_bytes = 16384};

static int open_channel(void) {
    wasmos_sys_native_chan_wait_t w;
    wasmos_future_t* f =
        wasmos_sys_native_chan_open(&g_loop, &g_chan, &w, g_svc.ep, PROTO, &g_params, 0);
    if (!f) {
        return 0;
    }
    run_until(f, 16);
    return f->state == WASMOS_FUTURE_READY && g_chan.state == WASMOS_SYS_CHAN_OPEN;
}

/* ------------------------------------------------------------ cases */

/* The native kernel ops open a channel: the rings and result buffer are
 * acquired and lent through the driver API, and the client's doorbell is in
 * the loop's select set. */
static void test_open(void) {
    setup();
    CHECK(open_channel(), "the open resolves and the channel is open");
    CHECK(g_chan.cl && g_chan.cl->doorbell != 0u, "the loop's client has a doorbell");
    int watched = 0;
    for (uint32_t i = 0; i < g_listen_count; ++i) {
        watched |= g_chan.cl && g_listen_eps[i] == g_chan.cl->doorbell;
    }
    CHECK(watched, "the park watches the client's doorbell");
}

/* A result of at most inline_bytes comes back in the completion. */
static void test_inline(void) {
    setup();
    CHECK(open_channel(), "open");
    wasmos_sys_native_chan_call_t q;
    wasmos_future_t* f = wasmos_sys_native_chan_submit(&g_chan, &q, OP_ECHO, "hello", 5, 16, 0, 0);
    CHECK(f != 0, "the submit is taken");
    if (!f) {
        return;
    }
    run_until(f, 16);
    CHECK(f->state == WASMOS_FUTURE_READY, "the request resolves");
    CHECK(q.op.reply[0] == OP_ECHO + 1u && q.op.result_length == 5, "the reply words and length");
    CHECK(q.op.result && memcmp(q.op.result, "hello", 5) == 0, "the inline bytes");
    wasmos_sys_chan_release_result(&g_chan, &q.op);
}

/* A result above inline_bytes lands in a slice of the client's own result
 * buffer, readable until it is released. */
static void test_slice(void) {
    setup();
    CHECK(open_channel(), "open");
    wasmos_sys_native_chan_call_t q;
    wasmos_future_t* f = wasmos_sys_native_chan_submit(&g_chan, &q, OP_FILL, 0, 0, 2048, 0, 0);
    CHECK(f != 0, "the submit is taken");
    if (!f) {
        return;
    }
    run_until(f, 16);
    CHECK(f->state == WASMOS_FUTURE_READY, "the request resolves");
    CHECK(q.op.result_length == 2048, "the slice's length");
    int same = q.op.result != 0;
    for (uint32_t i = 0; same && i < 2048u; ++i) {
        same = q.op.result[i] == fill_byte(i);
    }
    CHECK(same, "the slice holds the service's bytes");
    CHECK(g_chan.done_slices == 1u, "the slice is held until released");
    wasmos_sys_chan_release_result(&g_chan, &q.op);
    CHECK(g_chan.done_slices == 0u, "released");
}

/* A READ into an attached buffer the process owns: the service writes the
 * range through its borrow, nothing is copied by the client, and the range is
 * the caller's again at the request's end. */
static void test_attached_read(void) {
    setup();
    CHECK(open_channel(), "open");
    uint32_t id = 0;
    uint8_t* base = g_api.xfer_buffer_acquire(ND_BUFFER_KIND_XFER, 8192, &id);
    CHECK(base != 0, "the process acquires a buffer");
    if (!base) {
        return;
    }
    memset(base, 0, 8192);
    CHECK(wasmos_sys_chan_attach_buffer(&g_chan, id, 8192, WASMOS_SYS_CHAN_WRITE) == 0,
          "the buffer attaches");
    wasmos_sys_chan_target_t t = {
        .buffer_id = id, .offset = 1024, .capacity = 4096, .rights = WASMOS_SYS_CHAN_WRITE};
    wasmos_sys_native_chan_call_t q;
    wasmos_future_t* f = wasmos_sys_native_chan_submit_to(&g_chan, &q, OP_FILL, 0, 0, &t, 0, 0);
    CHECK(f != 0, "the submit is taken");
    if (!f) {
        return;
    }
    run_until(f, 16);
    CHECK(f->state == WASMOS_FUTURE_READY, "the request resolves");
    CHECK(q.op.result_length == 4096 && q.op.result == 0, "an ATTACHED result: in the range");
    int same = 1;
    for (uint32_t i = 0; same && i < 4096u; ++i) {
        same = base[1024u + i] == fill_byte(i);
    }
    CHECK(same, "the range holds the service's bytes");
    CHECK(base[1023] == 0 && base[1024 + 4096] == 0, "nothing outside the range is written");
    CHECK(wasmos_sys_chan_detach_now(&g_chan, id) == 0, "the buffer detaches at once");
}

/* A completion while the process is parked ends the park through the
 * doorbell, with no bound needed, and the poll after it settles the request. */
static void test_park_wakes_on_the_doorbell(void) {
    setup();
    CHECK(open_channel(), "open");
    wasmos_sys_native_chan_call_t q;
    wasmos_future_t* f = wasmos_sys_native_chan_submit(&g_chan, &q, OP_ECHO, "x", 1, 16, 0, 0);
    CHECK(f != 0, "the submit is taken");
    if (!f) {
        return;
    }
    g_stalls = 0;
    const uint32_t ticks = g_sim.ticks;
    CHECK(wasmos_sys_native_event_loop_park(&g_loop, 0) == WASMOS_ERR_NONE, "the park returns");
    CHECK(g_stalls == 0, "an unbounded park is ended by the doorbell");
    CHECK(g_sim.ticks == ticks, "no bound had to pass");
    (void)wasmos_sys_native_event_loop_poll(&g_loop, 8);
    CHECK(f->state == WASMOS_FUTURE_READY, "the poll after the park settles the request");
}

/* The service ends with a request held: its hangup reaches the client through
 * the loop's hangup hook and the request fails PEER_GONE. */
static void test_hangup_peer_gone(void) {
    setup();
    CHECK(open_channel(), "open");
    wasmos_sys_native_chan_call_t q;
    wasmos_future_t* f = wasmos_sys_native_chan_submit(&g_chan, &q, OP_HOLD, "h", 1, 16, 0, 0);
    CHECK(f != 0, "the submit is taken");
    if (!f) {
        return;
    }
    (void)wasmos_sys_native_event_loop_poll(&g_loop, 8);
    (void)wasmos_sys_native_event_loop_park(&g_loop, 10);
    CHECK(g_svc.holds == 1, "the service holds the request");
    g_svc.live = 0;
    sim_kill(&g_sim, SVC_CTX);
    run_until(f, 16);
    CHECK(f->state == WASMOS_FUTURE_FAILED && f->status == WASMOS_PEER_GONE,
          "the held request fails PEER_GONE");
    CHECK(g_stalls == 0, "no park waits for an end that already came");
}

/* TODO(#1104): the native kernel ops cannot copy into an object the caller
 * owns by id, so a submit_to whose capacity is at most inline_bytes (which the
 * library sends INLINE and copies into the range at completion) ends
 * WASMOS_UNSUPPORTED, and the range is left untouched. A native client
 * therefore never submits one (doc 33, "Native clients and the native kernel
 * ops"). */
static void test_submit_to_at_most_inline_is_unsupported(void) {
    setup();
    CHECK(open_channel(), "open");
    uint32_t id = 0;
    uint8_t* base = g_api.xfer_buffer_acquire(ND_BUFFER_KIND_XFER, 4096, &id);
    CHECK(base != 0, "the process acquires a buffer");
    if (!base) {
        return;
    }
    memset(base, 0, 4096);
    CHECK(wasmos_sys_chan_attach_buffer(&g_chan, id, 4096, WASMOS_SYS_CHAN_WRITE) == 0,
          "the buffer attaches");
    wasmos_sys_chan_target_t t = {
        .buffer_id = id, .offset = 0, .capacity = 64, .rights = WASMOS_SYS_CHAN_WRITE};
    wasmos_sys_native_chan_call_t q;
    wasmos_future_t* f = wasmos_sys_native_chan_submit_to(&g_chan, &q, OP_FILL, 0, 0, &t, 0, 0);
    CHECK(f != 0, "the submit is taken");
    if (!f) {
        return;
    }
    run_until(f, 16);
    CHECK(f->state == WASMOS_FUTURE_FAILED && f->status == WASMOS_UNSUPPORTED,
          "the request ends WASMOS_UNSUPPORTED");
    int untouched = 1;
    for (uint32_t i = 0; untouched && i < 64u; ++i) {
        untouched = base[i] == 0;
    }
    CHECK(untouched, "the range is left untouched");
}

static int run_case(const char* name, void (*fn)(void)) {
    fflush(NULL);
    pid_t pid = fork();
    if (pid == 0) {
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
    printf("test_libsys_chan_native\n");
    failed += run_case("open", test_open);
    failed += run_case("inline", test_inline);
    failed += run_case("slice", test_slice);
    failed += run_case("attached_read", test_attached_read);
    failed += run_case("park_wakes_on_the_doorbell", test_park_wakes_on_the_doorbell);
    failed += run_case("hangup_peer_gone", test_hangup_peer_gone);
    failed += run_case("submit_to_at_most_inline_is_unsupported",
                       test_submit_to_at_most_inline_is_unsupported);
    printf("  %d cases failed\n", failed);
    return failed ? 1 : 0;
}
