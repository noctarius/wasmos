/* test_libsys_chan_loop.c -- host tests for the WASM loop form of the
 * completion-channel client (src/libsys/wasm/chan_loop_wasm.c; contract in
 * wasmos/libsys.h, "completion channels"; docs/architecture/33-completion-ports.md,
 * "Futures and the Library").
 *
 * The loop form runs unmodified on the libsys event loop
 * (src/shared/libsys/event_loop.c), whose host calls chan_loop_host.c serves
 * over chan_sim.c's simulated kernel. The services are further chan_sim
 * parties in this thread, each given its turn whenever the process parks.
 *
 * Each event loop that opens a channel has a client of its own: libc's private
 * file loop and an application's loop each open their own fs channel. A
 * channel's futures settle only while its own loop runs, and one loop's
 * hangup or deadline leaves the other's futures alone. */
#include "chan_loop_host.h"

#include <stdio.h>
#include <string.h>
#include <sys/wait.h>
#include <unistd.h>

#include "wasmos_driver_abi.h"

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

#define PROTO 0x7E57u
#define OP_ECHO 1u
#define OP_HOLD 2u

/* A service party: its context, endpoint and core. OP_ECHO completes at once
 * with the payload; OP_HOLD is never answered. */
typedef struct {
    kparty_t kp;
    uint32_t ep;
    wasmos_sys_chan_service_t svc;
    int live;
    int holds;
} svc_t;

static svc_t g_svc[2];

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

static void svc_start(svc_t* s, uint32_t ctx) {
    memset(s, 0, sizeof(*s));
    s->kp.s = &g_sim;
    s->kp.ctx = ctx;
    s->ep = sim_ep_create(&g_sim, ctx, 0);
    wasmos_sys_chan_limits_t l;
    memset(&l, 0, sizeof(l));
    l.protocol = PROTO;
    CHECK(wasmos_sys_chan_service_init_ops(&s->svc, &g_kops, &s->kp, &l, &g_sops, s) == 0,
          "service init");
    s->live = 1;
}

static void svc_end(svc_t* s) {
    s->live = 0;
    sim_kill(&g_sim, s->kp.ctx);
}

/* Every live service's turn: its messages, then its poll. */
static void step_services(void) {
    for (int round = 0; round < 4; ++round) {
        for (int i = 0; i < 2; ++i) {
            svc_t* s = &g_svc[i];
            if (!s->live) {
                continue;
            }
            wasmos_sys_chan_msg_t m;
            while (sim_take_msg(&g_sim, s->ep, &m)) {
                (void)wasmos_sys_chan_service_on_message(&s->svc, &m);
            }
            wasmos_sys_chan_service_poll(&s->svc);
        }
    }
}

static void setup(void) {
    host_reset();
    svc_start(&g_svc[0], 2);
    svc_start(&g_svc[1], 3);
    g_host_step = step_services;
}

static void loop_new(wasmos_sys_event_loop_t* loop, int32_t id_base) {
    int32_t ep = wasmos_ipc_create_endpoint();
    wasmos_sys_event_loop_init(loop, ep, id_base);
}

/* Poll `loop` until `f` settles, at most `rounds` times. */
static void run_until(wasmos_sys_event_loop_t* loop, const wasmos_future_t* f, int rounds) {
    for (int i = 0; i < rounds && f->state == WASMOS_FUTURE_PENDING; ++i) {
        (void)wasmos_sys_event_loop_poll(loop, 8);
    }
}

static const wasmos_sys_chan_params_t g_params = {0};

/* One process, two loops, one channel on each: two clients, each with its own
 * doorbell, and each channel's futures settle only on its own loop. */
static void test_two_loops_get_two_working_clients(void) {
    setup();
    wasmos_sys_event_loop_t a;
    wasmos_sys_event_loop_t b;
    loop_new(&a, 1);
    loop_new(&b, 0x100000);
    wasmos_sys_chan_t ca;
    wasmos_sys_chan_t cb;
    wasmos_sys_chan_wait_t wa;
    wasmos_sys_chan_wait_t wb;
    memset(&ca, 0, sizeof(ca));
    memset(&cb, 0, sizeof(cb));
    wasmos_future_t* fa = wasmos_sys_chan_open(&a, &ca, &wa, g_svc[0].ep, PROTO, &g_params, 0);
    wasmos_future_t* fb = wasmos_sys_chan_open(&b, &cb, &wb, g_svc[0].ep, PROTO, &g_params, 0);
    CHECK(fb->state != WASMOS_FUTURE_FAILED || fb->status != WASMOS_INVAL,
          "an open on a second loop is not refused");
    run_until(&a, fa, 16);
    run_until(&b, fb, 16);
    CHECK(fa->state == WASMOS_FUTURE_READY, "the first loop's open resolves");
    CHECK(fb->state == WASMOS_FUTURE_READY, "the second loop's open resolves");
    CHECK(ca.cl && cb.cl && ca.cl != cb.cl, "each loop has a client of its own");
    CHECK(ca.cl && cb.cl && ca.cl->doorbell != cb.cl->doorbell, "each client its own doorbell");
    CHECK(ca.cl && ca.cl->hangup_endpoint == (uint32_t)a.receiver_endpoint,
          "the first client's hangups go to its loop");
    CHECK(cb.cl && cb.cl->hangup_endpoint == (uint32_t)b.receiver_endpoint,
          "the second client's hangups go to its loop");

    wasmos_sys_chan_call_t qa;
    wasmos_sys_chan_call_t qb;
    wasmos_future_t* ra = wasmos_sys_chan_submit(&ca, &qa, OP_ECHO, "aa", 2, 16, 0, 0);
    wasmos_future_t* rb = wasmos_sys_chan_submit(&cb, &qb, OP_ECHO, "bbb", 3, 16, 0, 0);
    run_until(&a, ra, 16);
    CHECK(ra->state == WASMOS_FUTURE_READY, "the first loop settles its request");
    CHECK(rb->state == WASMOS_FUTURE_PENDING, "the first loop leaves the second's request");
    run_until(&b, rb, 16);
    CHECK(rb->state == WASMOS_FUTURE_READY, "the second loop settles its request");
    CHECK(qa.op.result_length == 2 && qa.op.reply[0] == OP_ECHO + 1u, "first result");
    CHECK(qb.op.result_length == 3 && qb.op.reply[0] == OP_ECHO + 1u, "second result");

    /* The same loop opening again shares its client. */
    wasmos_sys_chan_t ca2;
    wasmos_sys_chan_wait_t wa2;
    memset(&ca2, 0, sizeof(ca2));
    wasmos_future_t* fa2 = wasmos_sys_chan_open(&a, &ca2, &wa2, g_svc[1].ep, PROTO, &g_params, 0);
    run_until(&a, fa2, 16);
    CHECK(fa2->state == WASMOS_FUTURE_READY, "a second open on the first loop resolves");
    CHECK(ca2.cl == ca.cl, "a loop's channels share its client");
}

/* A service ends while each loop has a request held there: the loop whose
 * channel goes to that service fails its request, and the other loop's
 * request, to the other service, stays outstanding and still completes. */
static void test_one_loops_hangup_leaves_the_other(void) {
    setup();
    wasmos_sys_event_loop_t a;
    wasmos_sys_event_loop_t b;
    loop_new(&a, 1);
    loop_new(&b, 0x100000);
    wasmos_sys_chan_t ca;
    wasmos_sys_chan_t cb;
    wasmos_sys_chan_wait_t wa;
    wasmos_sys_chan_wait_t wb;
    memset(&ca, 0, sizeof(ca));
    memset(&cb, 0, sizeof(cb));
    wasmos_future_t* fa = wasmos_sys_chan_open(&a, &ca, &wa, g_svc[0].ep, PROTO, &g_params, 0);
    wasmos_future_t* fb = wasmos_sys_chan_open(&b, &cb, &wb, g_svc[1].ep, PROTO, &g_params, 0);
    run_until(&a, fa, 16);
    run_until(&b, fb, 16);
    CHECK(fa->state == WASMOS_FUTURE_READY && fb->state == WASMOS_FUTURE_READY, "both open");

    wasmos_sys_chan_call_t qa;
    wasmos_sys_chan_call_t qb;
    wasmos_future_t* ra = wasmos_sys_chan_submit(&ca, &qa, OP_HOLD, "a", 1, 16, 0, 0);
    wasmos_future_t* rb = wasmos_sys_chan_submit(&cb, &qb, OP_HOLD, "b", 1, 16, 0, 0);
    (void)wasmos_sys_event_loop_drain(&a, 8);
    (void)wasmos_sys_event_loop_drain(&b, 8);
    step_services();
    CHECK(g_svc[0].holds == 1 && g_svc[1].holds == 1, "each service holds one request");

    svc_end(&g_svc[0]);
    run_until(&a, ra, 16);
    CHECK(ra->state == WASMOS_FUTURE_FAILED && ra->status == WASMOS_PEER_GONE,
          "the ended service's request fails PEER_GONE");
    (void)wasmos_sys_event_loop_drain(&b, 8);
    CHECK(rb->state == WASMOS_FUTURE_PENDING, "the other loop's request stays outstanding");
    CHECK(cb.state == WASMOS_SYS_CHAN_OPEN, "the other loop's channel stays open");

    wasmos_sys_chan_call_t qb2;
    wasmos_future_t* rb2 = wasmos_sys_chan_submit(&cb, &qb2, OP_ECHO, "ok", 2, 16, 0, 0);
    run_until(&b, rb2, 16);
    CHECK(rb2->state == WASMOS_FUTURE_READY, "the other loop's channel still serves");
}

/* Each loop has a request held by the same service, one with a deadline and
 * one without: the deadline fails only its own loop's request, and the other
 * loop is not woken by it. */
static void test_one_loops_deadline_leaves_the_other(void) {
    setup();
    wasmos_sys_event_loop_t a;
    wasmos_sys_event_loop_t b;
    loop_new(&a, 1);
    loop_new(&b, 0x100000);
    wasmos_sys_chan_t ca;
    wasmos_sys_chan_t cb;
    wasmos_sys_chan_wait_t wa;
    wasmos_sys_chan_wait_t wb;
    memset(&ca, 0, sizeof(ca));
    memset(&cb, 0, sizeof(cb));
    wasmos_future_t* fa = wasmos_sys_chan_open(&a, &ca, &wa, g_svc[0].ep, PROTO, &g_params, 0);
    wasmos_future_t* fb = wasmos_sys_chan_open(&b, &cb, &wb, g_svc[0].ep, PROTO, &g_params, 0);
    run_until(&a, fa, 16);
    run_until(&b, fb, 16);
    CHECK(fa->state == WASMOS_FUTURE_READY && fb->state == WASMOS_FUTURE_READY, "both open");

    wasmos_sys_chan_call_t qa;
    wasmos_sys_chan_call_t qb;
    g_host_stalls = 0;
    wasmos_future_t* ra = wasmos_sys_chan_submit(&ca, &qa, OP_HOLD, "a", 1, 16, 40, 0);
    wasmos_future_t* rb = wasmos_sys_chan_submit(&cb, &qb, OP_HOLD, "b", 1, 16, 0, 0);
    run_until(&a, ra, 16);
    CHECK(ra->state == WASMOS_FUTURE_FAILED && ra->status == WASMOS_TIMEOUT,
          "the deadline fails its loop's request");
    CHECK(g_host_stalls == 0, "the deadline bounds its loop's park");
    (void)wasmos_sys_event_loop_drain(&b, 8);
    CHECK(rb->state == WASMOS_FUTURE_PENDING, "the other loop's request stays outstanding");
    CHECK(cb.state == WASMOS_SYS_CHAN_OPEN, "the other loop's channel stays open");
    CHECK(b.timers == 0, "the other loop arms no timer for a deadline it does not have");
}

/* Regression: #1183 -- the pre-park hook polled the client, taking a
 * doorbell the service had already raised and settling the request inside
 * the hook, so the park that followed found nothing raised and waited for
 * an event that never came. The hook flushes; the doorbell slot takes the
 * doorbell after the park, which a raised doorbell ends at once. */
static void test_a_ring_before_the_poll_ends_the_park(void) {
    setup();
    wasmos_sys_event_loop_t a;
    loop_new(&a, 1);
    wasmos_sys_chan_t ca;
    wasmos_sys_chan_wait_t wa;
    memset(&ca, 0, sizeof(ca));
    wasmos_future_t* fa = wasmos_sys_chan_open(&a, &ca, &wa, g_svc[0].ep, PROTO, &g_params, 0);
    step_services();
    g_host_stalls = 0;
    (void)wasmos_sys_event_loop_poll(&a, 8);
    CHECK(fa->state == WASMOS_FUTURE_READY, "the open resolves in one poll");
    CHECK(g_host_stalls == 0, "an open answered before the poll does not leave the park waiting");

    wasmos_sys_chan_call_t qa;
    wasmos_future_t* ra = wasmos_sys_chan_submit(&ca, &qa, OP_ECHO, "hi", 2, 16, 0, 0);
    step_services();
    g_host_stalls = 0;
    (void)wasmos_sys_event_loop_poll(&a, 8);
    CHECK(ra->state == WASMOS_FUTURE_READY, "the request resolves in one poll");
    CHECK(g_host_stalls == 0, "a completion rung before the poll does not leave the park waiting");
}

/* Loop-form clients live as long as their process, so each case runs in a
 * process of its own. */
/* A loop re-initialised in place (wasmos_sys_event_loop_init clears its
 * doorbell slots, timers and hooks) gets its client bound again: a channel
 * opened before the re-init still settles its futures, and an open after it
 * settles too. */
static void test_a_reinitialised_loop_rebinds_its_client(void) {
    setup();
    wasmos_sys_event_loop_t a;
    loop_new(&a, 1);
    const int32_t ep = a.receiver_endpoint;
    wasmos_sys_chan_t c1;
    wasmos_sys_chan_wait_t w1;
    memset(&c1, 0, sizeof(c1));
    wasmos_future_t* f1 = wasmos_sys_chan_open(&a, &c1, &w1, g_svc[0].ep, PROTO, &g_params, 0);
    run_until(&a, f1, 16);
    CHECK(f1->state == WASMOS_FUTURE_READY, "the first open resolves");

    wasmos_sys_event_loop_init(&a, ep, 1);
    wasmos_sys_chan_t c2;
    wasmos_sys_chan_wait_t w2;
    memset(&c2, 0, sizeof(c2));
    wasmos_future_t* f2 = wasmos_sys_chan_open(&a, &c2, &w2, g_svc[1].ep, PROTO, &g_params, 0);
    run_until(&a, f2, 16);
    CHECK(f2->state == WASMOS_FUTURE_READY, "an open after the re-init resolves");
    CHECK(g_host_stalls == 0, "no park waits for a ring nothing watches");

    wasmos_sys_chan_call_t q;
    wasmos_future_t* r = wasmos_sys_chan_submit(&c1, &q, OP_ECHO, "x", 1, 16, 0, 0);
    run_until(&a, r, 16);
    CHECK(r->state == WASMOS_FUTURE_READY, "the channel opened before the re-init still settles");
    CHECK(c1.cl == c2.cl, "on the same client: the loop keeps its receiver");
}

/* A loop memory re-initialised over another receiver endpoint (a new loop at
 * the address of one that ended): its first open settles, on a client whose
 * hangups arrive at the new receiver. */
static void test_a_loop_at_a_reused_address_gets_a_working_client(void) {
    setup();
    wasmos_sys_event_loop_t a;
    loop_new(&a, 1);
    wasmos_sys_chan_t c1;
    wasmos_sys_chan_wait_t w1;
    memset(&c1, 0, sizeof(c1));
    wasmos_future_t* f1 = wasmos_sys_chan_open(&a, &c1, &w1, g_svc[0].ep, PROTO, &g_params, 0);
    run_until(&a, f1, 16);
    CHECK(f1->state == WASMOS_FUTURE_READY, "the first open resolves");

    loop_new(&a, 1);
    wasmos_sys_chan_t c2;
    wasmos_sys_chan_wait_t w2;
    memset(&c2, 0, sizeof(c2));
    wasmos_future_t* f2 = wasmos_sys_chan_open(&a, &c2, &w2, g_svc[0].ep, PROTO, &g_params, 0);
    run_until(&a, f2, 16);
    CHECK(f2->state == WASMOS_FUTURE_READY, "the new loop's open resolves");
    CHECK(g_host_stalls == 0, "no park waits for a ring nothing watches");
    CHECK(c2.cl && c2.cl->hangup_endpoint == (uint32_t)a.receiver_endpoint,
          "its client's hangups go to the new receiver");
}

static int run_case(const char* name, void (*fn)(void)) {
    fflush(stdout);
    pid_t pid = fork();
    if (pid == 0) {
        fn();
        printf("  %s: %d checks, %d failures\n", name, g_checks, g_failures);
        fflush(stdout);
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
    printf("test_libsys_chan_loop\n");
    failed += run_case("two_loops_get_two_working_clients", test_two_loops_get_two_working_clients);
    failed += run_case("one_loops_hangup_leaves_the_other", test_one_loops_hangup_leaves_the_other);
    failed +=
        run_case("one_loops_deadline_leaves_the_other", test_one_loops_deadline_leaves_the_other);
    failed +=
        run_case("a_ring_before_the_poll_ends_the_park", test_a_ring_before_the_poll_ends_the_park);
    failed += run_case("a_reinitialised_loop_rebinds_its_client",
                       test_a_reinitialised_loop_rebinds_its_client);
    failed += run_case("a_loop_at_a_reused_address_gets_a_working_client",
                       test_a_loop_at_a_reused_address_gets_a_working_client);
    printf("  %d cases failed\n", failed);
    return failed ? 1 : 0;
}
