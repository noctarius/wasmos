/* test_libsys_event_loop_native.c - host tests for the native libsys event
 * loop (wasmos_sys_native_event_loop_*, contract in wasmos/libsys_native.h;
 * docs/architecture/14-libsys-and-service-runtime.md). The cases mirror
 * tests/unit/test_libsys_event_loop.c, the WASM loop's suite, wherever the
 * contract carries over: dispatch order, intents and their ids, handlers, the
 * health probe, hangups, endpoint rotation, doorbells, timers and hooks. What
 * is the WASM loop's own -- a poll that parks, poll_timeout_ms, on_timeout --
 * has no native counterpart (the native poll never parks; a service parks in
 * its idle hook with wasmos_sys_native_event_loop_park).
 *
 * Only the wasmos_driver_api_t table is stubbed; the event loop is the real
 * source. The kernel side is a scripted inbox: a message queued on endpoint 0
 * is taken by whichever endpoint receives first, one queued on an endpoint
 * waits for that endpoint. Every send is recorded. One endpoint can be made to
 * fail its receive, as a destroyed one does.
 */
#include <stdint.h>
#include <stdio.h>
#include <string.h>

#include "test_shuffle.h"

#include "wasmos/libsys_native.h"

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

/* ------------------------------------------------- scripted kernel side */

#define LOOP_EP 1u
#define PEER_EP 9u
#define OTHER_EP 12u
#define DOORBELL_EP 40u

#define INBOX_MAX 32
static nd_ipc_message_t g_inbox[INBOX_MAX];
static int g_inbox_count;

#define SENT_MAX 32
static nd_ipc_message_t g_sent[SENT_MAX];
static int g_sent_count;
/* What api->ipc_send returns: 0, or a status a case makes it fail with. */
static int g_send_result;

/* An endpoint whose receive fails as a destroyed one does (WASMOS_NOENT);
 * WASMOS_SYS_NATIVE_ENDPOINT_NONE for none. */
static uint32_t g_dead_endpoint;
/* Receives made, in order, by endpoint. */
#define RECV_LOG_MAX 64
static uint32_t g_recv_log[RECV_LOG_MAX];
static int g_recv_count;

/* Doorbells DOORBELL_EP and DOORBELL_EP + 1: a counter each, read and cleared
 * by ipc_notification_take. */
static uint32_t g_bell[2];
static int g_bell_takes;
/* The clock api->sched_ticks reports. */
static uint32_t g_ticks;
/* The select set park() built: its endpoints, how often it was listened and
 * waited on, and the bound of the last wait. */
static uint32_t g_listen_eps[16];
static uint32_t g_listen_count;
static int g_listens;
static int g_waits;
static uint32_t g_wait_timeout;

static void inbox_push_to(uint32_t destination, uint32_t source, uint32_t type, uint32_t request_id,
                          uint32_t arg0) {
    if (g_inbox_count >= INBOX_MAX) {
        return;
    }
    nd_ipc_message_t* m = &g_inbox[g_inbox_count++];
    memset(m, 0, sizeof(*m));
    m->type = type;
    m->request_id = request_id;
    m->arg0 = arg0;
    m->source = source;
    m->destination = destination;
}

/* Queues a message from PEER_EP, the endpoint the cases' requests go to, for
 * whichever of the loop's endpoints receives first. */
static void inbox_push(uint32_t type, uint32_t request_id, uint32_t arg0) {
    inbox_push_to(0u, PEER_EP, type, request_id, arg0);
}

static int fake_ipc_send(uint32_t sender_context_id, uint32_t endpoint,
                         const nd_ipc_message_t* message) {
    (void)sender_context_id;
    if (g_send_result != 0) {
        return g_send_result;
    }
    if (g_sent_count < SENT_MAX) {
        g_sent[g_sent_count] = *message;
        g_sent[g_sent_count].destination = endpoint;
    }
    g_sent_count++;
    return 0;
}

/* driver_api ipc_recv convention: 0 delivered a message, 1 the endpoint is
 * empty, anything else a failure. The message taken reports the endpoint it
 * was received on as its destination, as the kernel does. */
static int fake_ipc_recv(uint32_t receiver_context_id, uint32_t endpoint,
                         nd_ipc_message_t* out_message) {
    (void)receiver_context_id;
    if (g_recv_count < RECV_LOG_MAX) {
        g_recv_log[g_recv_count] = endpoint;
    }
    g_recv_count++;
    if (endpoint == g_dead_endpoint) {
        return WASMOS_NOENT;
    }
    for (int k = 0; k < g_inbox_count; ++k) {
        if (g_inbox[k].destination != 0u && g_inbox[k].destination != endpoint) {
            continue;
        }
        *out_message = g_inbox[k];
        out_message->destination = endpoint;
        memmove(&g_inbox[k], &g_inbox[k + 1], (size_t)(g_inbox_count - k - 1) * sizeof(g_inbox[0]));
        g_inbox_count--;
        return 0;
    }
    return 1;
}

static uint32_t fake_current_pid(void) {
    return 9u;
}

static uint32_t fake_ticks(void) {
    return g_ticks;
}

static int fake_notification_take(uint32_t owner_context_id, uint32_t endpoint) {
    (void)owner_context_id;
    g_bell_takes++;
    if (endpoint < DOORBELL_EP || endpoint > DOORBELL_EP + 1u) {
        return WASMOS_NOENT;
    }
    const uint32_t count = g_bell[endpoint - DOORBELL_EP];
    g_bell[endpoint - DOORBELL_EP] = 0;
    return (int)count;
}

static int fake_select_listen(uint32_t owner_context_id, const uint32_t* endpoints, uint32_t count,
                              uint32_t* out_select_id) {
    (void)owner_context_id;
    g_listens++;
    g_listen_count = count;
    for (uint32_t i = 0; i < count && i < 16u; ++i) {
        g_listen_eps[i] = endpoints[i];
    }
    *out_select_id = 77u;
    return 0;
}

static int fake_select_wait(uint32_t select_id, uint32_t owner_context_id, uint32_t* out_ready_ep,
                            uint32_t timeout_ms) {
    (void)select_id;
    (void)owner_context_id;
    g_waits++;
    g_wait_timeout = timeout_ms;
    *out_ready_ep = LOOP_EP;
    return 0;
}

static void fake_select_destroy(uint32_t select_id, uint32_t owner_context_id) {
    (void)select_id;
    (void)owner_context_id;
}

static wasmos_driver_api_t g_api;

static void reset(void) {
    memset(g_inbox, 0, sizeof(g_inbox));
    g_inbox_count = 0;
    memset(g_sent, 0, sizeof(g_sent));
    g_sent_count = 0;
    g_send_result = 0;
    g_dead_endpoint = WASMOS_SYS_NATIVE_ENDPOINT_NONE;
    g_recv_count = 0;
    g_bell[0] = g_bell[1] = 0;
    g_bell_takes = 0;
    g_ticks = 0;
    g_listen_count = 0;
    g_listens = 0;
    g_waits = 0;
    g_wait_timeout = 0;
    memset(&g_api, 0, sizeof(g_api));
    g_api.ipc_send = fake_ipc_send;
    g_api.ipc_recv = fake_ipc_recv;
    g_api.sched_current_pid = fake_current_pid;
    g_api.sched_ticks = fake_ticks;
    g_api.ipc_notification_take = fake_notification_take;
    g_api.ipc_select_listen = fake_select_listen;
    g_api.ipc_select_wait = fake_select_wait;
    g_api.ipc_select_destroy = fake_select_destroy;
}

/* ------------------------------------------------------------ dispatch trace */

#define TRACE_MAX 32
typedef struct {
    const char* who;
    uint32_t type;
    uint32_t request_id;
    uint32_t destination;
} trace_t;
static trace_t g_trace[TRACE_MAX];
static int g_trace_count;

static void trace(const char* who, const nd_ipc_message_t* m) {
    if (g_trace_count < TRACE_MAX) {
        g_trace[g_trace_count].who = who;
        g_trace[g_trace_count].type = m ? m->type : 0u;
        g_trace[g_trace_count].request_id = m ? m->request_id : 0u;
        g_trace[g_trace_count].destination = m ? m->destination : 0u;
    }
    g_trace_count++;
}

static int traced(const char* who) {
    int n = 0;
    for (int i = 0; i < g_trace_count && i < TRACE_MAX; ++i) {
        if (g_trace[i].who && strcmp(g_trace[i].who, who) == 0) {
            n++;
        }
    }
    return n;
}

static void on_intent(void* user, const nd_ipc_message_t* m) {
    trace(user ? (const char*)user : "intent", m);
}
static void on_handler(void* user, const nd_ipc_message_t* m) {
    trace(user ? (const char*)user : "handler", m);
}
static void on_default(void* user, const nd_ipc_message_t* m) {
    trace(user ? (const char*)user : "default", m);
}

static int g_rejects;
static int32_t g_reject_status;
static void on_reject(void* user, int32_t status) {
    (void)user;
    g_rejects++;
    g_reject_status = status;
}

static void begin(wasmos_sys_native_event_loop_t* loop, uint32_t base) {
    reset();
    g_trace_count = 0;
    memset(g_trace, 0, sizeof(g_trace));
    g_rejects = 0;
    g_reject_status = 0;
    wasmos_sys_native_event_loop_init(loop, &g_api, LOOP_EP, base);
}

/* The id of the last request sent. */
static uint32_t last_request_id(void) {
    return g_sent_count > 0 ? g_sent[(g_sent_count - 1) % SENT_MAX].request_id : 0u;
}

/* ------------------------------------------------------------------ tests */

static void test_an_intent_wins_over_a_type_handler(void) {
    wasmos_sys_native_event_loop_t loop;
    begin(&loop, 1u);
    (void)wasmos_sys_native_event_register(&loop, 0x300u, on_handler, "handler");
    (void)wasmos_sys_native_event_set_default(&loop, on_default, "default");
    CHECK(wasmos_sys_native_intent_send(
              &loop, PEER_EP, LOOP_EP, 0x200u, 0, 0, 0, 0, on_intent, "intent", NULL) == 0,
          "the intent is sent");
    inbox_push(0x300u, last_request_id(), 0);
    CHECK(wasmos_sys_native_event_loop_poll(&loop, 4u) == 1, "one message dispatched");
    CHECK(traced("intent") == 1 && traced("handler") == 0,
          "the reply goes to its intent, not to the handler of its type");
}

static void test_another_peers_id_is_not_the_reply(void) {
    wasmos_sys_native_event_loop_t loop;
    begin(&loop, 1u);
    (void)wasmos_sys_native_event_set_default(&loop, on_default, "default");
    (void)wasmos_sys_native_intent_send(
        &loop, PEER_EP, LOOP_EP, 0x200u, 0, 0, 0, 0, on_intent, "intent", NULL);
    inbox_push_to(0u, OTHER_EP, 0x300u, last_request_id(), 0);
    (void)wasmos_sys_native_event_loop_poll(&loop, 4u);
    CHECK(traced("intent") == 0 && traced("default") == 1,
          "another peer's message with the same id goes to the default handler");
}

static void test_unmatched_replies_fall_through_to_handler_then_default(void) {
    wasmos_sys_native_event_loop_t loop;
    begin(&loop, 1u);
    (void)wasmos_sys_native_event_register(&loop, 0x300u, on_handler, "handler");
    (void)wasmos_sys_native_event_set_default(&loop, on_default, "default");
    inbox_push(0x300u, 5u, 0);
    inbox_push(0x301u, 6u, 0);
    CHECK(wasmos_sys_native_event_loop_poll(&loop, 4u) == 2, "two messages dispatched");
    CHECK(traced("handler") == 1 && traced("default") == 1,
          "a typed message reaches its handler, any other the default");
}

static void test_the_budget_bounds_the_work_per_poll(void) {
    wasmos_sys_native_event_loop_t loop;
    begin(&loop, 1u);
    (void)wasmos_sys_native_event_set_default(&loop, on_default, "default");
    for (uint32_t i = 0; i < 5u; ++i) {
        inbox_push(0x301u, i + 1u, 0);
    }
    CHECK(wasmos_sys_native_event_loop_poll(&loop, 2u) == 2, "a budget of 2 takes two");
    CHECK(wasmos_sys_native_event_loop_poll(&loop, 0u) == 1, "a budget of 0 is one");
    CHECK(wasmos_sys_native_event_loop_poll(&loop, 8u) == 2, "the rest, then an empty queue");
}

static void test_intent_capacity_and_release(void) {
    wasmos_sys_native_event_loop_t loop;
    begin(&loop, 1u);
    uint32_t first = 0;
    for (uint32_t i = 0; i < WASMOS_SYS_NATIVE_INTENT_MAX; ++i) {
        uint32_t id = 0;
        CHECK(wasmos_sys_native_intent_send(
                  &loop, PEER_EP, LOOP_EP, 0x200u, 0, 0, 0, 0, on_intent, "intent", &id) == 0,
              "an intent fits");
        if (i == 0u) {
            first = id;
        }
    }
    CHECK(wasmos_sys_native_intent_send(
              &loop, PEER_EP, LOOP_EP, 0x200u, 0, 0, 0, 0, on_intent, "intent", NULL) ==
              WASMOS_ERR_LIBSYS_INTENT_TABLE_FULL,
          "a full table is refused by name");
    inbox_push(0x300u, first, 0);
    (void)wasmos_sys_native_event_loop_poll(&loop, 1u);
    CHECK(traced("intent") == 1, "the first intent resolves");
    CHECK(wasmos_sys_native_intent_send(
              &loop, PEER_EP, LOOP_EP, 0x200u, 0, 0, 0, 0, on_intent, "intent", NULL) == 0,
          "its slot is free again");
}

static void test_a_failed_send_does_not_strand_an_intent_slot(void) {
    wasmos_sys_native_event_loop_t loop;
    begin(&loop, 1u);
    g_send_result = WASMOS_FULL;
    for (uint32_t i = 0; i < WASMOS_SYS_NATIVE_INTENT_MAX + 2u; ++i) {
        CHECK(wasmos_sys_native_intent_send(
                  &loop, PEER_EP, LOOP_EP, 0x200u, 0, 0, 0, 0, on_intent, "intent", NULL) ==
                  WASMOS_FULL,
              "the send's own status is returned");
    }
    g_send_result = 0;
    CHECK(wasmos_sys_native_intent_send(
              &loop, PEER_EP, LOOP_EP, 0x200u, 0, 0, 0, 0, on_intent, "intent", NULL) == 0,
          "no slot was held by a failed send");
}

static void test_intent_send_validates_its_arguments(void) {
    wasmos_sys_native_event_loop_t loop;
    begin(&loop, 1u);
    CHECK(wasmos_sys_native_intent_send(
              NULL, PEER_EP, LOOP_EP, 0x200u, 0, 0, 0, 0, on_intent, NULL, NULL) ==
              WASMOS_ERR_LIBSYS_BAD_ARGS,
          "a NULL loop");
    CHECK(wasmos_sys_native_intent_send(
              &loop, PEER_EP, LOOP_EP, 0x200u, 0, 0, 0, 0, NULL, NULL, NULL) ==
              WASMOS_ERR_LIBSYS_BAD_ARGS,
          "a NULL callback");
    CHECK(g_sent_count == 0, "nothing was sent");
}

static void test_a_caller_supplied_request_id_must_be_unique(void) {
    wasmos_sys_native_event_loop_t loop;
    begin(&loop, 1u);
    CHECK(wasmos_sys_native_intent_send_with_request_id(
              &loop, PEER_EP, LOOP_EP, 500u, 0x200u, 0, 0, 0, 0, on_intent, "intent") == 0,
          "a fresh id is accepted");
    CHECK(wasmos_sys_native_intent_send_with_request_id(
              &loop, PEER_EP, LOOP_EP, 500u, 0x200u, 0, 0, 0, 0, on_intent, "intent") ==
              WASMOS_ERR_LIBSYS_DUPLICATE_REQUEST_ID,
          "a pending id is refused by name");
    CHECK(wasmos_sys_native_intent_send_with_request_id(
              &loop, PEER_EP, LOOP_EP, 0u, 0x200u, 0, 0, 0, 0, on_intent, "intent") ==
              WASMOS_ERR_LIBSYS_BAD_ARGS,
          "id 0 is refused");
    CHECK(g_sent_count == 1, "only the first was sent");
}

static void test_handler_registration_replaces_and_bounds(void) {
    wasmos_sys_native_event_loop_t loop;
    begin(&loop, 1u);
    CHECK(wasmos_sys_native_event_register(&loop, 0x300u, on_handler, "first") == 0,
          "a handler registers");
    CHECK(wasmos_sys_native_event_register(&loop, 0x300u, on_handler, "second") == 0,
          "registering the type again replaces it");
    for (uint32_t i = 1; i < WASMOS_SYS_NATIVE_HANDLER_MAX; ++i) {
        CHECK(wasmos_sys_native_event_register(&loop, 0x400u + i, on_handler, "h") == 0,
              "a distinct type fits");
    }
    CHECK(wasmos_sys_native_event_register(&loop, 0x900u, on_handler, "h") ==
              WASMOS_ERR_LIBSYS_HANDLER_TABLE_FULL,
          "one type past the table is refused by name");
    CHECK(wasmos_sys_native_event_register(NULL, 0x300u, on_handler, "h") ==
              WASMOS_ERR_LIBSYS_BAD_ARGS,
          "a NULL loop");
    inbox_push(0x300u, 3u, 0);
    (void)wasmos_sys_native_event_loop_poll(&loop, 1u);
    CHECK(traced("second") == 1 && traced("first") == 0, "the replacement runs");
}

static void test_a_null_loop_poll_is_refused(void) {
    wasmos_sys_native_event_loop_t loop;
    begin(&loop, 1u);
    CHECK(wasmos_sys_native_event_loop_poll(NULL, 4u) == WASMOS_ERR_LIBSYS_BAD_ARGS,
          "polling a NULL loop is BAD_ARGS");
    wasmos_sys_native_event_loop_init(&loop, NULL, LOOP_EP, 1u);
    CHECK(wasmos_sys_native_event_loop_poll(&loop, 4u) == WASMOS_ERR_LIBSYS_BAD_ARGS,
          "polling a loop without an api table is BAD_ARGS");
}

static void test_a_health_probe_is_answered_by_the_loop(void) {
    wasmos_sys_native_event_loop_t loop;
    begin(&loop, 1u);
    (void)wasmos_sys_native_event_set_default(&loop, on_default, "default");
    inbox_push_to(0u, 33u, WASMOS_IPC_HEALTH_REQ, 71u, 0);
    CHECK(wasmos_sys_native_event_loop_poll(&loop, 4u) == 1, "the probe counts as handled");
    CHECK(traced("default") == 0, "the probe reaches no handler");
    CHECK(g_sent_count == 1 && g_sent[0].type == WASMOS_IPC_HEALTH_RESP &&
              g_sent[0].request_id == 71u && g_sent[0].destination == 33u &&
              g_sent[0].source == LOOP_EP,
          "the answer carries the probe's id, from the endpoint probed");
}

static void test_endpoints_are_taken_from_in_turn(void) {
    wasmos_sys_native_event_loop_t loop;
    begin(&loop, 1u);
    (void)wasmos_sys_native_event_set_default(&loop, on_default, "default");
    CHECK(wasmos_sys_native_event_loop_add_endpoint(&loop, OTHER_EP) == WASMOS_ERR_NONE,
          "an endpoint joins");
    inbox_push_to(LOOP_EP, PEER_EP, 0x301u, 1u, 0);
    inbox_push_to(LOOP_EP, PEER_EP, 0x301u, 2u, 0);
    inbox_push_to(OTHER_EP, PEER_EP, 0x301u, 3u, 0);
    CHECK(wasmos_sys_native_event_loop_poll(&loop, 2u) == 2, "two delivered");
    CHECK(g_trace[0].destination == LOOP_EP && g_trace[1].destination == OTHER_EP,
          "the second take is from the added endpoint, not the busy receiver");
}

static void test_a_dead_endpoint_does_not_hold_the_turn(void) {
    wasmos_sys_native_event_loop_t loop;
    begin(&loop, 1u);
    (void)wasmos_sys_native_event_set_default(&loop, on_default, "default");
    (void)wasmos_sys_native_event_loop_add_endpoint(&loop, OTHER_EP);
    g_dead_endpoint = OTHER_EP;
    inbox_push_to(LOOP_EP, PEER_EP, 0x301u, 1u, 0);
    inbox_push_to(LOOP_EP, PEER_EP, 0x301u, 2u, 0);
    CHECK(wasmos_sys_native_event_loop_poll(&loop, 4u) == 2,
          "the receiver's messages are taken past a dead added endpoint");
}

/* A receive that fails on the receiver endpoint itself passes the turn on as
 * a failure on an added endpoint does: the drain goes on with the other
 * endpoints and returns how many it dispatched, as the WASM loop's does. */
static void test_a_failing_receiver_does_not_end_the_drain(void) {
    wasmos_sys_native_event_loop_t loop;
    begin(&loop, 1u);
    (void)wasmos_sys_native_event_set_default(&loop, on_default, "default");
    (void)wasmos_sys_native_event_loop_add_endpoint(&loop, OTHER_EP);
    g_dead_endpoint = LOOP_EP;
    inbox_push_to(OTHER_EP, PEER_EP, 0x301u, 1u, 0);
    inbox_push_to(OTHER_EP, PEER_EP, 0x301u, 2u, 0);
    CHECK(wasmos_sys_native_event_loop_poll(&loop, 4u) == 2,
          "the added endpoint's messages are taken past a failing receiver");
    CHECK(traced("default") == 2, "both reach the default handler");
    CHECK(wasmos_sys_native_event_loop_poll(&loop, 4u) == 0,
          "a failing receiver with nothing elsewhere is an empty drain");
}

static void test_a_reply_on_an_added_endpoint_resolves_its_intent(void) {
    wasmos_sys_native_event_loop_t loop;
    begin(&loop, 1u);
    (void)wasmos_sys_native_event_loop_add_endpoint(&loop, OTHER_EP);
    (void)wasmos_sys_native_intent_send(
        &loop, PEER_EP, OTHER_EP, 0x200u, 0, 0, 0, 0, on_intent, "intent", NULL);
    inbox_push_to(OTHER_EP, PEER_EP, 0x300u, last_request_id(), 0);
    (void)wasmos_sys_native_event_loop_poll(&loop, 4u);
    CHECK(traced("intent") == 1 && g_trace[0].destination == OTHER_EP,
          "the reply on the added endpoint resolves the intent");
}

static void test_a_probe_on_an_added_endpoint_is_answered_from_it(void) {
    wasmos_sys_native_event_loop_t loop;
    begin(&loop, 1u);
    (void)wasmos_sys_native_event_loop_add_endpoint(&loop, OTHER_EP);
    inbox_push_to(OTHER_EP, 33u, WASMOS_IPC_HEALTH_REQ, 71u, 0);
    (void)wasmos_sys_native_event_loop_poll(&loop, 4u);
    CHECK(g_sent_count == 1 && g_sent[0].source == OTHER_EP,
          "the answer comes from the endpoint probed");
}

static void test_add_endpoint_refusals(void) {
    wasmos_sys_native_event_loop_t loop;
    begin(&loop, 1u);
    CHECK(wasmos_sys_native_event_loop_add_endpoint(NULL, 5u) == WASMOS_INVAL, "a NULL loop");
    CHECK(wasmos_sys_native_event_loop_add_endpoint(&loop, WASMOS_SYS_NATIVE_ENDPOINT_NONE) ==
              WASMOS_INVAL,
          "no endpoint");
    CHECK(wasmos_sys_native_event_loop_add_endpoint(&loop, LOOP_EP) == WASMOS_INVAL,
          "the receiver again");
    CHECK(wasmos_sys_native_event_loop_add_endpoint(&loop, 5u) == WASMOS_ERR_NONE &&
              wasmos_sys_native_event_loop_add_endpoint(&loop, 5u) == WASMOS_INVAL,
          "an endpoint already added");
    for (uint32_t ep = 6u; ep < 6u + WASMOS_SYS_NATIVE_LOOP_EXTRA_ENDPOINTS - 1u; ++ep) {
        CHECK(wasmos_sys_native_event_loop_add_endpoint(&loop, ep) == WASMOS_ERR_NONE,
              "an endpoint fits");
    }
    CHECK(wasmos_sys_native_event_loop_add_endpoint(&loop, 100u) == WASMOS_FULL,
          "one past the table is FULL");
}

static int g_rings;
static void on_ring(void* user) {
    (void)user;
    g_rings++;
}

static void test_add_doorbell_refusals(void) {
    wasmos_sys_native_event_loop_t loop;
    begin(&loop, 1u);
    (void)wasmos_sys_native_event_loop_add_endpoint(&loop, OTHER_EP);
    CHECK(wasmos_sys_native_event_loop_add_doorbell(NULL, DOORBELL_EP, on_ring, NULL) ==
              WASMOS_INVAL,
          "a NULL loop");
    CHECK(wasmos_sys_native_event_loop_add_doorbell(&loop, DOORBELL_EP, NULL, NULL) == WASMOS_INVAL,
          "a NULL callback");
    CHECK(wasmos_sys_native_event_loop_add_doorbell(&loop, OTHER_EP, on_ring, NULL) == WASMOS_INVAL,
          "an endpoint the loop already takes from");
    CHECK(wasmos_sys_native_event_loop_add_endpoint(&loop, DOORBELL_EP) == WASMOS_ERR_NONE &&
              wasmos_sys_native_event_loop_add_doorbell(&loop, DOORBELL_EP, on_ring, NULL) ==
                  WASMOS_INVAL,
          "an added endpoint is not a doorbell");
}

static void test_request_ids_stay_positive(void) {
    wasmos_sys_native_event_loop_t loop;
    begin(&loop, 0u);
    (void)wasmos_sys_native_intent_send(
        &loop, PEER_EP, LOOP_EP, 0x200u, 0, 0, 0, 0, on_intent, "intent", NULL);
    CHECK(last_request_id() == 1u, "a base of 0 hands out 1");
}

/* Request ids are positive read as the wire's signed word, as the WASM loop
 * and every WASM peer read them (doc 14, "Intent Tracking"): the counter hands
 * out 1..INT32_MAX, and an id outside that range is refused. */
static void test_ids_stay_within_int32(void) {
    wasmos_sys_native_event_loop_t loop;
    begin(&loop, 0x7FFFFFFFu);
    (void)wasmos_sys_native_intent_send(
        &loop, PEER_EP, LOOP_EP, 0x200u, 0, 0, 0, 0, on_intent, "intent", NULL);
    CHECK(last_request_id() == 0x7FFFFFFFu, "INT32_MAX is handed out");
    (void)wasmos_sys_native_intent_send(
        &loop, PEER_EP, LOOP_EP, 0x200u, 0, 0, 0, 0, on_intent, "intent", NULL);
    CHECK(last_request_id() == 1u, "the id after INT32_MAX is 1");
    begin(&loop, 0x90000000u);
    (void)wasmos_sys_native_intent_send(
        &loop, PEER_EP, LOOP_EP, 0x200u, 0, 0, 0, 0, on_intent, "intent", NULL);
    CHECK(last_request_id() == 1u, "a base past INT32_MAX hands out 1");
    begin(&loop, 1u);
    CHECK(wasmos_sys_native_intent_send_with_request_id(
              &loop, PEER_EP, LOOP_EP, 0x80000000u, 0x200u, 0, 0, 0, 0, on_intent, "intent") ==
              WASMOS_ERR_LIBSYS_BAD_ARGS,
          "a caller-supplied id past INT32_MAX is refused");
    CHECK(g_sent_count == 0, "nothing was sent");
    CHECK(wasmos_sys_native_intent_on_reject(&loop, 0x80000000u, on_reject) ==
              WASMOS_ERR_LIBSYS_BAD_ARGS,
          "on_reject refuses an id past INT32_MAX");
}

static void test_a_hangup_releases_its_servers_intents(void) {
    wasmos_sys_native_event_loop_t loop;
    begin(&loop, 1u);
    (void)wasmos_sys_native_event_register(&loop, WASMOS_IPC_HANGUP, on_handler, "hangup");
    uint32_t to_peer = 0, to_other = 0;
    (void)wasmos_sys_native_intent_send(
        &loop, PEER_EP, LOOP_EP, 0x200u, 0, 0, 0, 0, on_intent, "peer", &to_peer);
    (void)wasmos_sys_native_intent_on_reject(&loop, to_peer, on_reject);
    (void)wasmos_sys_native_intent_send(
        &loop, OTHER_EP, LOOP_EP, 0x200u, 0, 0, 0, 0, on_intent, "other", &to_other);
    inbox_push_to(0u, WASMOS_SYS_NATIVE_ENDPOINT_NONE, WASMOS_IPC_HANGUP, 0u, PEER_EP);
    (void)wasmos_sys_native_event_loop_poll(&loop, 4u);
    CHECK(g_rejects == 1 && g_reject_status == WASMOS_PEER_GONE,
          "the intent to the ended server is rejected with PEER_GONE");
    CHECK(traced("hangup") == 1, "the hangup still reaches its handler");
    inbox_push_to(0u, OTHER_EP, 0x300u, to_other, 0);
    inbox_push_to(0u, PEER_EP, 0x300u, to_peer, 0);
    (void)wasmos_sys_native_event_loop_poll(&loop, 4u);
    CHECK(traced("other") == 1 && traced("peer") == 0,
          "the other server's intent stays; the released one never resolves");
}

static void test_doorbells_are_taken_on_every_poll(void) {
    wasmos_sys_native_event_loop_t loop;
    begin(&loop, 1u);
    g_rings = 0;
    (void)wasmos_sys_native_event_set_default(&loop, on_default, "default");
    CHECK(wasmos_sys_native_event_loop_add_doorbell(&loop, DOORBELL_EP, on_ring, NULL) ==
              WASMOS_ERR_NONE,
          "a doorbell joins");
    g_bell[0] = 3;
    inbox_push(0x301u, 1u, 0);
    CHECK(wasmos_sys_native_event_loop_poll(&loop, 4u) == 1, "the message is delivered");
    CHECK(g_rings == 1, "the raised doorbell runs its callback in the same poll");
    (void)wasmos_sys_native_event_loop_poll(&loop, 4u);
    CHECK(g_rings == 1 && g_bell_takes == 2, "a cleared doorbell is taken but runs nothing");
}

static const char* g_order[8];
static int g_order_count;
static void on_expire(void* user) {
    if (g_order_count < 8) {
        g_order[g_order_count] = (const char*)user;
    }
    g_order_count++;
}

static void test_timers_fire_in_deadline_order(void) {
    wasmos_sys_native_event_loop_t loop;
    wasmos_sys_native_timer_t late, early, same;
    begin(&loop, 1u);
    g_order_count = 0;
    CHECK(wasmos_sys_native_event_loop_add_timer(&loop, &late, 30u, on_expire, "late") == 0,
          "a timer arms");
    (void)wasmos_sys_native_event_loop_add_timer(&loop, &early, 10u, on_expire, "early");
    (void)wasmos_sys_native_event_loop_add_timer(&loop, &same, 10u, on_expire, "same");
    (void)wasmos_sys_native_event_loop_poll(&loop, 1u);
    CHECK(g_order_count == 0, "nothing is due yet");
    g_ticks = 1000u;
    (void)wasmos_sys_native_event_loop_poll(&loop, 1u);
    CHECK(g_order_count == 3 && strcmp(g_order[0], "early") == 0 &&
              strcmp(g_order[1], "same") == 0 && strcmp(g_order[2], "late") == 0,
          "earliest first, equal deadlines in arming order");
    wasmos_sys_native_event_loop_cancel_timer(&loop, &late);
    CHECK(late.armed == 0u, "cancelling an expired timer is harmless");
}

static void test_timer_and_hook_refusals_are_bad_args(void) {
    wasmos_sys_native_event_loop_t loop;
    wasmos_sys_native_timer_t timer;
    wasmos_sys_native_hangup_hook_t hangup = {0};
    wasmos_sys_native_park_hook_t park = {0};
    begin(&loop, 1u);
    CHECK(wasmos_sys_native_event_loop_add_timer(NULL, &timer, 1u, on_expire, NULL) ==
                  WASMOS_ERR_LIBSYS_BAD_ARGS &&
              wasmos_sys_native_event_loop_add_timer(&loop, NULL, 1u, on_expire, NULL) ==
                  WASMOS_ERR_LIBSYS_BAD_ARGS &&
              wasmos_sys_native_event_loop_add_timer(&loop, &timer, 1u, NULL, NULL) ==
                  WASMOS_ERR_LIBSYS_BAD_ARGS,
          "a timer refusal is BAD_ARGS");
    CHECK(wasmos_sys_native_event_loop_add_hangup_hook(&loop, &hangup) ==
                  WASMOS_ERR_LIBSYS_BAD_ARGS &&
              wasmos_sys_native_event_loop_add_hangup_hook(NULL, &hangup) ==
                  WASMOS_ERR_LIBSYS_BAD_ARGS,
          "a hangup hook refusal is BAD_ARGS");
    CHECK(wasmos_sys_native_event_loop_add_park_hook(&loop, &park) == WASMOS_ERR_LIBSYS_BAD_ARGS &&
              wasmos_sys_native_event_loop_add_park_hook(NULL, &park) == WASMOS_ERR_LIBSYS_BAD_ARGS,
          "a park hook refusal is BAD_ARGS");
}

static int g_hook_calls;
static void on_hangup_hook(void* user, const nd_ipc_message_t* msg) {
    (void)user;
    (void)msg;
    g_hook_calls++;
    trace("hook", msg);
}

static void test_hangup_hooks_and_the_handler_see_one_hangup(void) {
    wasmos_sys_native_event_loop_t loop;
    wasmos_sys_native_hangup_hook_t a = {0}, b = {0};
    begin(&loop, 1u);
    g_hook_calls = 0;
    a.on_hangup = on_hangup_hook;
    b.on_hangup = on_hangup_hook;
    (void)wasmos_sys_native_event_loop_add_hangup_hook(&loop, &a);
    (void)wasmos_sys_native_event_loop_add_hangup_hook(&loop, &b);
    CHECK(wasmos_sys_native_event_loop_add_hangup_hook(&loop, &a) == WASMOS_ERR_NONE,
          "adding a hook twice changes nothing");
    (void)wasmos_sys_native_event_register(&loop, WASMOS_IPC_HANGUP, on_handler, "handler");
    inbox_push_to(0u, WASMOS_SYS_NATIVE_ENDPOINT_NONE, WASMOS_IPC_HANGUP, 0u, PEER_EP);
    (void)wasmos_sys_native_event_loop_poll(&loop, 1u);
    CHECK(g_hook_calls == 2 && traced("handler") == 1 && strcmp(g_trace[2].who, "handler") == 0,
          "each hook runs once, then the handler");
    wasmos_sys_native_event_loop_remove_hangup_hook(&loop, &a);
    inbox_push_to(0u, WASMOS_SYS_NATIVE_ENDPOINT_NONE, WASMOS_IPC_HANGUP, 0u, PEER_EP);
    (void)wasmos_sys_native_event_loop_poll(&loop, 1u);
    CHECK(g_hook_calls == 3, "a removed hook runs no more");
}

static int g_park_hook_calls;
static void on_park_hook(void* user) {
    (void)user;
    g_park_hook_calls++;
}

static void test_park_hooks_run_before_every_park(void) {
    wasmos_sys_native_event_loop_t loop;
    wasmos_sys_native_park_hook_t hook = {0};
    begin(&loop, 1u);
    g_park_hook_calls = 0;
    hook.on_park = on_park_hook;
    (void)wasmos_sys_native_event_loop_add_park_hook(&loop, &hook);
    CHECK(wasmos_sys_native_event_loop_park(&loop, 5u) == WASMOS_ERR_NONE, "the park waits");
    CHECK(wasmos_sys_native_event_loop_park(&loop, 5u) == WASMOS_ERR_NONE, "and again");
    CHECK(g_park_hook_calls == 2 && g_waits == 2 && g_wait_timeout == 5u,
          "the hook runs before each park, which is bounded by its timeout");
    CHECK(g_listens == 1 && g_listen_count == 1u && g_listen_eps[0] == LOOP_EP,
          "the set over the receiver is built once");
    (void)wasmos_sys_native_event_loop_poll(&loop, 1u);
    CHECK(g_park_hook_calls == 2, "a poll runs no park hook");
}

int main(void) {
    static const wasmos_test_void_case_t cases[] = {
        WASMOS_TEST_CASE(test_an_intent_wins_over_a_type_handler),
        WASMOS_TEST_CASE(test_another_peers_id_is_not_the_reply),
        WASMOS_TEST_CASE(test_unmatched_replies_fall_through_to_handler_then_default),
        WASMOS_TEST_CASE(test_the_budget_bounds_the_work_per_poll),
        WASMOS_TEST_CASE(test_intent_capacity_and_release),
        WASMOS_TEST_CASE(test_a_failed_send_does_not_strand_an_intent_slot),
        WASMOS_TEST_CASE(test_intent_send_validates_its_arguments),
        WASMOS_TEST_CASE(test_a_caller_supplied_request_id_must_be_unique),
        WASMOS_TEST_CASE(test_handler_registration_replaces_and_bounds),
        WASMOS_TEST_CASE(test_a_null_loop_poll_is_refused),
        WASMOS_TEST_CASE(test_a_health_probe_is_answered_by_the_loop),
        WASMOS_TEST_CASE(test_endpoints_are_taken_from_in_turn),
        WASMOS_TEST_CASE(test_a_dead_endpoint_does_not_hold_the_turn),
        WASMOS_TEST_CASE(test_a_failing_receiver_does_not_end_the_drain),
        WASMOS_TEST_CASE(test_a_reply_on_an_added_endpoint_resolves_its_intent),
        WASMOS_TEST_CASE(test_a_probe_on_an_added_endpoint_is_answered_from_it),
        WASMOS_TEST_CASE(test_add_endpoint_refusals),
        WASMOS_TEST_CASE(test_add_doorbell_refusals),
        WASMOS_TEST_CASE(test_request_ids_stay_positive),
        WASMOS_TEST_CASE(test_ids_stay_within_int32),
        WASMOS_TEST_CASE(test_a_hangup_releases_its_servers_intents),
        WASMOS_TEST_CASE(test_doorbells_are_taken_on_every_poll),
        WASMOS_TEST_CASE(test_timers_fire_in_deadline_order),
        WASMOS_TEST_CASE(test_timer_and_hook_refusals_are_bad_args),
        WASMOS_TEST_CASE(test_hangup_hooks_and_the_handler_see_one_hangup),
        WASMOS_TEST_CASE(test_park_hooks_run_before_every_park),
    };
    const int count = (int)(sizeof(cases) / sizeof(cases[0]));
    uint64_t seed = wasmos_test_run_all_void(cases, count);
    printf("test_libsys_event_loop_native: %d checks, %d failures\n", g_checks, g_failures);
    if (g_failures) {
        wasmos_test_report_seed(seed);
    }
    return g_failures == 0 ? 0 : 1;
}
