/* test_libsys_event_loop.c — host tests for the libsys service event loop.
 *
 * wasmos_sys_event_loop_* is the dispatch core every WASM service runs: it
 * correlates replies to outstanding intents, routes unsolicited traffic to
 * type handlers, and falls back to a default. The priority rule it implements
 * -- replies before unsolicited traffic -- is stated in
 * docs/architecture/09-process-and-ipc.md and otherwise only in the control
 * flow of wasmos_sys_event_loop_poll.
 *
 * The dispatch core is static inline over the WASM hostcall imports, and off
 * wasm WASMOS_WASM_IMPORT expands to nothing, so this file supplies its own
 * definitions of those imports: the kernel side becomes a scripted queue and
 * the dispatch logic runs unmodified. Nothing runs under wasm3 or WARP here;
 * the imports below are the only thing standing in for a kernel.
 *
 * MODELLING NOTE (blocking). wasmos_ipc_select_wait parks the calling guest
 * until one of the watched endpoints is ready. A host stub cannot suspend and
 * no other thread exists to feed the queue, so the stub returns immediately and
 * the loop observes what a spurious wake looks like: it re-drains and, finding
 * nothing, gives up for this poll. Traffic that "arrives while blocked" is
 * modelled by g_deliver_on_wait, which pushes into the inbox from inside the
 * wait -- the point where a real sender on another CPU would have run -- so the
 * delivered-during-block path goes through the loop's own re-drain rather than
 * a fabricated one. g_select_wait_calls is what pins that the loop parked once
 * instead of spinning its whole budget.
 */

/* The libsys headers must come first: the in-tree string.h declares strcpy, and
 * the host's <string.h> turns it into a fortify macro, so pulling the host
 * header in first makes that declaration fail to parse. memset/strcmp are
 * declared by the in-tree string.h and resolved by the host libc at link. */
#include "wasmos/libsys.h"

#include <stdio.h>

#include "test_shuffle.h"

static int g_failures;
static int g_checks;

/* Counts the assertion and continues on failure -- it never aborts, so one
 * broken expectation does not hide the rest of its case. g_failures is the
 * verdict main returns. */
#define CHECK(cond, msg)                                                                           \
    do {                                                                                           \
        g_checks++;                                                                                \
        if (!(cond)) {                                                                             \
            g_failures++;                                                                          \
            printf("  [FAIL] %s (%s:%d)\n", (msg), __FILE__, __LINE__);                            \
        }                                                                                          \
    } while (0)

/* ------------------------------------------------- scripted kernel side */

#define INBOX_MAX 32
static wasmos_ipc_message_t g_inbox[INBOX_MAX];
static int g_inbox_head, g_inbox_count;
static wasmos_ipc_message_t g_last; /* what read_last reports */

/* Outgoing sends, so a test can assert what actually went on the wire. */
#define SENT_MAX 32
static wasmos_ipc_message_t g_sent[SENT_MAX];
static int g_sent_count;
static int32_t g_send_result; /* forced return of wasmos_ipc_send */

static int32_t g_select_create_result = 1;
static int32_t g_select_add_result = 0;
static int g_select_wait_calls;
static int g_select_destroy_calls;
/* Timed-park bookkeeping: how many times poll took the bounded branch, and the
 * timeout it asked for, so a case can assert WHICH wait the loop used rather
 * than only that it waited. */
static int g_select_wait_timeout_calls;
static int32_t g_last_wait_timeout_ms;
/* Messages delivered by the blocking wait, i.e. traffic that only shows up
 * once the loop actually blocks. */
static int g_deliver_on_wait;

/* Appends one message to the single scripted inbox. Fields other than
 * type/request_id/arg0 are zeroed. A push past INBOX_MAX is dropped silently,
 * so a case that queues more than that is measuring the ring, not the loop. */
/* The endpoint every case sends its requests to; a reply comes from it. */
#define PEER_EP 9

/* Queues a message from `source`. */
static void inbox_push_from(int32_t source, int32_t type, int32_t request_id, int32_t arg0) {
    if (g_inbox_count >= INBOX_MAX) {
        return;
    }
    int idx = (g_inbox_head + g_inbox_count) % INBOX_MAX;
    memset(&g_inbox[idx], 0, sizeof(g_inbox[idx]));
    g_inbox[idx].type = type;
    g_inbox[idx].request_id = request_id;
    g_inbox[idx].arg0 = arg0;
    g_inbox[idx].source = (uint32_t)source;
    g_inbox_count++;
}

/* Queues a message from PEER_EP, the endpoint the cases' requests go to. */
static void inbox_push(int32_t type, int32_t request_id, int32_t arg0) {
    inbox_push_from(PEER_EP, type, request_id, arg0);
}

/* Dequeues the oldest scripted message queued on `endpoint` into g_last: 1
 * when one was taken, 0 when there is none. A message whose destination is 0
 * is queued on every endpoint (the cases written before loops took several);
 * one with a destination waits for that endpoint only. Either way g_last
 * reports the endpoint it was drained from as its destination, as the kernel
 * does. Only the 1/0 half of the contract is under test (the error half is
 * covered by tests/unit/test_hostcall_ipc.cpp). */
int32_t wasmos_ipc_drain(int32_t endpoint) {
    for (int k = 0; k < g_inbox_count; ++k) {
        const int idx = (g_inbox_head + k) % INBOX_MAX;
        if (g_inbox[idx].destination != 0 && (int32_t)g_inbox[idx].destination != endpoint) {
            continue;
        }
        g_last = g_inbox[idx];
        g_last.destination = (uint32_t)endpoint;
        /* Close the gap, keeping every other message in order. */
        for (int j = k; j + 1 < g_inbox_count; ++j) {
            g_inbox[(g_inbox_head + j) % INBOX_MAX] = g_inbox[(g_inbox_head + j + 1) % INBOX_MAX];
        }
        g_inbox_count--;
        return 1;
    }
    return 0;
}

/* Queues a message on endpoint `destination` only. */
static void inbox_push_to(int32_t destination, int32_t source, int32_t type, int32_t request_id,
                          int32_t arg0) {
    inbox_push_from(source, type, request_id, arg0);
    g_inbox[(g_inbox_head + g_inbox_count - 1) % INBOX_MAX].destination = (uint32_t)destination;
}

/* Reads the last drained message by the ABI's field index -- 0=type,
 * 1=request_id, 2=arg0, 3=arg1, 4=source, 5=destination, 6=arg2, 7=arg3 -- the
 * order wasmos_ipc_message_read_last walks. Diverges from the kernel shims at
 * both edges: any other index reports arg3 rather than IPC_ERR_INVALID, and
 * reading before the first drain reports the zeroed g_last rather than
 * IPC_ERR_NOENT. */
int32_t wasmos_ipc_last_field(int32_t field) {
    switch (field) {
    case 0:
        return g_last.type;
    case 1:
        return g_last.request_id;
    case 2:
        return g_last.arg0;
    case 3:
        return g_last.arg1;
    case 4:
        return g_last.source;
    case 5:
        return g_last.destination;
    case 6:
        return g_last.arg2;
    default:
        return g_last.arg3;
    }
}

/* Records the whole outgoing message in g_sent and reports success (0), or
 * reports g_send_result and records NOTHING when a failure is forced. Sends
 * past SENT_MAX are not stored but still counted, so g_sent_count is the number
 * of attempts and only the first SENT_MAX are inspectable. Nothing is delivered
 * anywhere: a reply has to be inbox_push'd by the case. */
int32_t wasmos_ipc_send(int32_t destination, int32_t source, int32_t type, int32_t request_id,
                        int32_t arg0, int32_t arg1, int32_t arg2, int32_t arg3) {
    if (g_send_result != 0) {
        return g_send_result;
    }
    if (g_sent_count < SENT_MAX) {
        wasmos_ipc_message_t* m = &g_sent[g_sent_count];
        memset(m, 0, sizeof(*m));
        m->destination = destination;
        m->source = source;
        m->type = type;
        m->request_id = request_id;
        m->arg0 = arg0;
        m->arg1 = arg1;
        m->arg2 = arg2;
        m->arg3 = arg3;
    }
    g_sent_count++;
    return 0;
}

/* The select set is entirely scripted: create and add report whatever the
 * g_select_*_result knobs hold (1 and 0, i.e. success, after reset), destroy
 * always succeeds and is counted, and wait does not block -- see the MODELLING
 * NOTE at the top of the file. wait always reports 0 where the real host call
 * reports the ready endpoint id; wasmos_sys_event_loop_poll discards that value
 * and re-drains, so the difference is not observable from here. */
int32_t wasmos_ipc_select_create(void) {
    return g_select_create_result;
}
#define SELECT_ADDED_MAX 16
static int32_t g_select_added[SELECT_ADDED_MAX]; /* endpoints added, in order */
static int g_select_added_count;
int32_t wasmos_ipc_select_add(int32_t sel, int32_t endpoint) {
    (void)sel;
    if (g_select_add_result == 0 && g_select_added_count < SELECT_ADDED_MAX) {
        g_select_added[g_select_added_count++] = endpoint;
    }
    return g_select_add_result;
}
int32_t wasmos_ipc_select_destroy(int32_t sel) {
    (void)sel;
    g_select_destroy_calls++;
    return 0;
}
int32_t wasmos_ipc_select_wait(int32_t sel) {
    (void)sel;
    g_select_wait_calls++;
    if (g_deliver_on_wait > 0) {
        g_deliver_on_wait--;
        inbox_push(0x7000, 0, 0xBB);
    }
    return 0;
}

/* The bounded park. Like wasmos_ipc_select_wait it does not actually block --
 * see the MODELLING NOTE -- and it reports WASMOS_TIMEOUT, which is what an
 * elapsed window looks like to the loop. Delivering on it as well is what lets
 * a case show that a message beats the timeout to the handler. */
int32_t wasmos_ipc_select_wait_timeout(int32_t sel, int32_t timeout_ms) {
    (void)sel;
    g_select_wait_timeout_calls++;
    g_last_wait_timeout_ms = timeout_ms;
    if (g_deliver_on_wait > 0) {
        g_deliver_on_wait--;
        inbox_push(0x7000, 0, 0xBB);
    }
    return WASMOS_TIMEOUT;
}

/* Referenced by other inline helpers in libsys.h, never by the dispatch paths
 * under test. wasmos_ipc_yield is no longer part of the hostcall ABI at all;
 * TODO: drop that definition once nothing is suspected of pulling it in. */
int32_t wasmos_ipc_create_endpoint(void) {
    return 5;
}
/* wasmos_ipc_call registers an await on its server before sending; every
 * server here lives, so the await is always taken. */
int32_t wasmos_ipc_peer_await(int32_t waiter, int32_t awaited) {
    (void)waiter;
    (void)awaited;
    return 0;
}
int32_t wasmos_ipc_select_one(int32_t endpoint) {
    (void)endpoint;
    return 0;
}
int32_t wasmos_ipc_yield(void) {
    return 0;
}

/* -------------------------------------------------------------- observers */

#define TRACE_MAX 32
static struct {
    const char* who;
    int32_t type;
    int32_t request_id;
    int32_t arg0;
    uint32_t destination; /* the endpoint the message arrived on */
} g_trace[TRACE_MAX];
static int g_trace_count;

/* Appends one dispatch record. `who` is the label a case passed as the
 * callback's user pointer, so it names the ROUTE the message took. Records past
 * TRACE_MAX are dropped while g_trace_count keeps counting, which is why
 * traced() bounds its own scan. */
static void trace(const char* who, const wasmos_ipc_message_t* m) {
    if (g_trace_count < TRACE_MAX) {
        g_trace[g_trace_count].who = who;
        g_trace[g_trace_count].type = m ? m->type : -1;
        g_trace[g_trace_count].request_id = m ? m->request_id : -1;
        g_trace[g_trace_count].arg0 = m ? m->arg0 : -1;
        g_trace[g_trace_count].destination = m ? m->destination : 0u;
    }
    g_trace_count++;
}

/* The three dispatch routes the loop can pick, each recording the label it was
 * registered with so a case can tell which one ran. They are otherwise
 * identical: the route names come from the label, not from the function. */
static void on_intent(void* user, const wasmos_ipc_message_t* m) {
    trace(user ? (const char*)user : "intent", m);
}
static void on_handler(void* user, const wasmos_ipc_message_t* m) {
    trace(user ? (const char*)user : "handler", m);
}
static void on_default(void* user, const wasmos_ipc_message_t* m) {
    trace(user ? (const char*)user : "default", m);
}

/* The timeout route. It takes no message -- an elapsed window is not a delivery
 * -- so it traces against a zeroed one and is told apart by its label like the
 * others. */
static void on_timeout_trace(void* user) {
    wasmos_ipc_message_t empty;
    memset(&empty, 0, sizeof(empty));
    trace(user ? (const char*)user : "timeout", &empty);
}

/* Returns the scripted kernel side and the trace to their defaults: an empty
 * inbox, no recorded sends, successful select calls, and no injected wait
 * delivery. Loop objects are NOT touched -- each case declares its own on the
 * stack -- so a case that resets mid-way keeps the loop it already built, which
 * is how the "same reply arriving twice" and "cancelled intent" checks are
 * written. */
static void reset(void) {
    g_select_added_count = 0;
    memset(g_inbox, 0, sizeof(g_inbox));
    g_inbox_head = 0;
    g_inbox_count = 0;
    memset(&g_last, 0, sizeof(g_last));
    memset(g_sent, 0, sizeof(g_sent));
    g_sent_count = 0;
    g_send_result = 0;
    g_select_create_result = 1;
    g_select_add_result = 0;
    g_select_wait_calls = 0;
    g_select_destroy_calls = 0;
    g_select_wait_timeout_calls = 0;
    g_last_wait_timeout_ms = -1;
    g_deliver_on_wait = 0;
    g_trace_count = 0;
    memset(g_trace, 0, sizeof(g_trace));
}

/* How many dispatches went to `who`, compared by string value. Only the first
 * TRACE_MAX records exist, so this undercounts a case that overflows the
 * trace. */
static int traced(const char* who) {
    int n = 0;
    for (int i = 0; i < g_trace_count && i < TRACE_MAX; ++i) {
        if (g_trace[i].who && strcmp(g_trace[i].who, who) == 0) {
            n++;
        }
    }
    return n;
}

/* ------------------------------------------------------------------ tests */

static void test_init_builds_a_select_set(void) {
    reset();
    wasmos_sys_event_loop_t loop;
    wasmos_sys_event_loop_init(&loop, 7, 100);
    CHECK(loop.receiver_endpoint == 7, "the receiver endpoint is recorded");
    CHECK(loop.next_request_id == 100, "the request-id base is honoured");
    CHECK(loop.select_id == 1, "a select set is created and kept");

    /* A set that cannot watch the endpoint is worse than none: it would block
     * forever on something it is not watching. It must be destroyed, not kept. */
    reset();
    g_select_add_result = -1;
    wasmos_sys_event_loop_init(&loop, 7, 1);
    CHECK(loop.select_id == -1, "a set that could not watch the endpoint is discarded");
    CHECK(g_select_destroy_calls == 1, "and destroyed rather than leaked");

    /* No endpoint means no set at all. */
    reset();
    wasmos_sys_event_loop_init(&loop, -1, 1);
    CHECK(loop.select_id == -1, "a loop with no receiver endpoint has no select set");
}

/* The documented priority rule: a reply resolves its intent even when a
 * handler is registered for the same message type. Without it, a service that
 * handles type X and also calls out with type X eats its own reply. */
static void test_an_intent_wins_over_a_type_handler(void) {
    reset();
    wasmos_sys_event_loop_t loop;
    wasmos_sys_event_loop_init(&loop, 1, 500);
    wasmos_sys_event_register(&loop, 0x4242, on_handler, (void*)"handler");
    wasmos_sys_event_set_default(&loop, on_default, (void*)"default");

    int32_t rid = 0;
    CHECK(wasmos_sys_intent_send(
              &loop, 9, 1, 0x4242, 1, 2, 3, 4, on_intent, (void*)"intent", &rid) == 0,
          "the intent is sent");
    CHECK(rid == 500, "and takes the seeded request id");
    CHECK(g_sent_count == 1 && g_sent[0].request_id == 500 && g_sent[0].destination == 9,
          "the request really went out, correlated");

    inbox_push(0x4242, rid, 0x77);
    CHECK(wasmos_sys_event_loop_poll(&loop, 4) == 1, "one message is handled");
    CHECK(traced("intent") == 1, "the intent callback ran");
    CHECK(traced("handler") == 0, "the same-type handler did not");
    CHECK(traced("default") == 0, "nor the default");
    CHECK(g_trace[0].arg0 == 0x77, "and it received the reply payload");

    /* The intent slot is released, so the same reply arriving twice is not
     * delivered twice. */
    reset();
    inbox_push(0x4242, rid, 0x77);
    CHECK(wasmos_sys_event_loop_poll(&loop, 4) == 1, "a repeat of the same reply is consumed");
    CHECK(traced("intent") == 0, "but the resolved intent does not fire again");
    CHECK(traced("handler") == 1, "it falls through to the type handler instead");
}

/* Regression: #554 -- a reply was matched by request id alone, so another
 * peer's request that happened to carry the same id (the vt subscribes to a
 * new serial driver with id 1, which is also that driver's first request id)
 * was taken as the awaited registration reply. The driver read it as a refused
 * registration and gave up, which device-manager reported as "declined the
 * device"; the serial console never came up on that boot. */
static void test_another_peers_id_is_not_the_reply(void) {
    reset();
    wasmos_sys_event_loop_t loop;
    wasmos_sys_event_loop_init(&loop, 1, 1);
    wasmos_sys_event_register(&loop, 0x502, on_handler, (void*)"handler");

    int32_t rid = 0;
    CHECK(wasmos_sys_intent_send(
              &loop, PEER_EP, 1, 0x4242, 0, 0, 0, 0, on_intent, (void*)"intent", &rid) == 0 &&
              rid == 1,
          "the request goes out as id 1");
    /* A third endpoint's request with the same id arrives first. */
    inbox_push_from(17, 0x502, rid, 0x55);
    CHECK(wasmos_sys_event_loop_poll(&loop, 4) == 1, "it is delivered");
    CHECK(traced("intent") == 0, "but not as the reply");
    CHECK(traced("handler") == 1 && g_trace[0].arg0 == 0x55, "its type's handler gets it");
    reset();
    inbox_push(0x4243, rid, 0x66);
    CHECK(wasmos_sys_event_loop_poll(&loop, 4) == 1, "the real reply is delivered");
    CHECK(traced("intent") == 1 && g_trace[0].arg0 == 0x66,
          "and resolves the intent, which was still pending");
}

static void test_unmatched_replies_fall_through_to_handler_then_default(void) {
    reset();
    wasmos_sys_event_loop_t loop;
    wasmos_sys_event_loop_init(&loop, 1, 1);
    wasmos_sys_event_register(&loop, 0x10, on_handler, (void*)"handler");
    wasmos_sys_event_set_default(&loop, on_default, (void*)"default");

    inbox_push(0x10, 999, 1); /* a request_id no intent is waiting for */
    inbox_push(0x11, 999, 2); /* and a type nothing handles */
    CHECK(wasmos_sys_event_loop_poll(&loop, 4) == 2, "both messages are handled");
    CHECK(traced("handler") == 1, "the known type goes to its handler");
    CHECK(traced("default") == 1, "the unknown type goes to the default");

    /* With no default registered, an unroutable message is still consumed --
     * it must not wedge the loop. */
    reset();
    wasmos_sys_event_loop_t bare;
    wasmos_sys_event_loop_init(&bare, 1, 1);
    inbox_push(0x99, 1, 1);
    CHECK(wasmos_sys_event_loop_poll(&bare, 4) == 1,
          "an unroutable message is consumed rather than left to block the loop");
    CHECK(g_trace_count == 0, "and nothing was dispatched");
}

static void test_the_budget_bounds_the_work_per_poll(void) {
    reset();
    wasmos_sys_event_loop_t loop;
    wasmos_sys_event_loop_init(&loop, 1, 1);
    wasmos_sys_event_set_default(&loop, on_default, (void*)"default");
    for (int i = 0; i < 10; ++i) {
        inbox_push(0x20, 0, i);
    }

    CHECK(wasmos_sys_event_loop_poll(&loop, 3) == 3, "a budget of three handles three");
    CHECK(traced("default") == 3, "three dispatches");
    CHECK(g_inbox_count == 7, "and the rest stay queued for the next poll");

    /* Zero is coerced to one, so a caller cannot accidentally build a poll
     * that makes no progress. */
    g_trace_count = 0;
    CHECK(wasmos_sys_event_loop_poll(&loop, 0) == 1, "a budget of zero still handles one");
    CHECK(g_inbox_count == 6, "exactly one was taken");
}

/* The no-busy-poll rule: an empty endpoint must reach the blocking wait rather
 * than spin. */
static void test_an_empty_endpoint_blocks_instead_of_spinning(void) {
    reset();
    wasmos_sys_event_loop_t loop;
    wasmos_sys_event_loop_init(&loop, 1, 1);
    wasmos_sys_event_set_default(&loop, on_default, (void*)"default");

    CHECK(wasmos_sys_event_loop_poll(&loop, 4) == 0, "an empty poll returns having handled none");
    CHECK(g_select_wait_calls == 1, "having blocked exactly once, not spun the whole budget");

    /* And a message that only arrives once the loop is blocked is picked up. */
    reset();
    g_deliver_on_wait = 1;
    CHECK(wasmos_sys_event_loop_poll(&loop, 4) == 1, "the message delivered during the block runs");
    CHECK(traced("default") == 1, "and is dispatched");
    CHECK(g_select_wait_calls == 1, "with a single block");

    /* A loop with no select set must not block; it just reports nothing. */
    reset();
    wasmos_sys_event_loop_t bare;
    g_select_create_result = -1;
    wasmos_sys_event_loop_init(&bare, 1, 1);
    CHECK(bare.select_id == -1, "no select set");
    CHECK(wasmos_sys_event_loop_poll(&bare, 4) == 0, "the poll returns immediately");
    CHECK(g_select_wait_calls == 0, "without attempting to block on a set it does not have");
}

static void test_intent_capacity_and_release(void) {
    reset();
    wasmos_sys_event_loop_t loop;
    wasmos_sys_event_loop_init(&loop, 1, 1);

    int32_t ids[WASMOS_SYS_INTENT_MAX];
    int filled = 0;
    for (int i = 0; i < WASMOS_SYS_INTENT_MAX; ++i) {
        if (wasmos_sys_intent_send(&loop, 9, 1, 0x30, 0, 0, 0, 0, on_intent, 0, &ids[i]) == 0) {
            filled++;
        }
    }
    CHECK(filled == WASMOS_SYS_INTENT_MAX, "the table holds exactly WASMOS_SYS_INTENT_MAX intents");

    int32_t overflow = 0;
    CHECK(wasmos_sys_intent_send(&loop, 9, 1, 0x30, 0, 0, 0, 0, on_intent, 0, &overflow) == -1,
          "the next intent is refused rather than overwriting one");
    CHECK(g_sent_count == WASMOS_SYS_INTENT_MAX, "and nothing extra went on the wire");

    /* Every id is distinct — a duplicate would cross-wire two replies. */
    int distinct = 1;
    for (int i = 0; i < WASMOS_SYS_INTENT_MAX; ++i) {
        for (int j = i + 1; j < WASMOS_SYS_INTENT_MAX; ++j) {
            if (ids[i] == ids[j]) {
                distinct = 0;
            }
        }
    }
    CHECK(distinct, "every outstanding intent has a distinct request id");

    /* Resolving one frees its slot. */
    inbox_push(0x30, ids[3], 1);
    (void)wasmos_sys_event_loop_poll(&loop, 1);
    CHECK(wasmos_sys_intent_send(&loop, 9, 1, 0x30, 0, 0, 0, 0, on_intent, 0, &overflow) == 0,
          "resolving an intent returns its slot");

    /* So does cancelling one. */
    wasmos_sys_intent_cancel(&loop, ids[5]);
    CHECK(wasmos_sys_intent_send(&loop, 9, 1, 0x30, 0, 0, 0, 0, on_intent, 0, &overflow) == 0,
          "cancelling an intent returns its slot");

    /* A cancelled intent must not fire when its reply finally turns up. */
    g_trace_count = 0;
    inbox_push(0x30, ids[5], 1);
    (void)wasmos_sys_event_loop_poll(&loop, 1);
    CHECK(traced("intent") == 0, "the cancelled intent's late reply does not run its callback");
}

static void test_a_failed_send_does_not_strand_an_intent_slot(void) {
    reset();
    wasmos_sys_event_loop_t loop;
    wasmos_sys_event_loop_init(&loop, 1, 1);

    g_send_result = -3; /* WASMOS_FULL: the destination queue is full */
    int32_t rid = 0;
    CHECK(wasmos_sys_intent_send(&loop, 9, 1, 0x40, 0, 0, 0, 0, on_intent, 0, &rid) == -1,
          "a send failure is reported");
    g_send_result = 0;

    /* A leaked slot would leave room for one fewer than WASMOS_SYS_INTENT_MAX. */
    int filled = 0;
    for (int i = 0; i < WASMOS_SYS_INTENT_MAX; ++i) {
        int32_t id = 0;
        if (wasmos_sys_intent_send(&loop, 9, 1, 0x40, 0, 0, 0, 0, on_intent, 0, &id) == 0) {
            filled++;
        }
    }
    CHECK(filled == WASMOS_SYS_INTENT_MAX, "the failed send released its slot");
}

static void test_intent_send_validates_its_arguments(void) {
    reset();
    wasmos_sys_event_loop_t loop;
    wasmos_sys_event_loop_init(&loop, 1, 1);
    int32_t rid = 0;
    CHECK(wasmos_sys_intent_send(0, 9, 1, 1, 0, 0, 0, 0, on_intent, 0, &rid) == -1,
          "a NULL loop is refused");
    CHECK(wasmos_sys_intent_send(&loop, 9, 1, 1, 0, 0, 0, 0, 0, 0, &rid) == -1,
          "an intent with no resolve callback is refused — it could never be delivered");
    CHECK(g_sent_count == 0, "and neither reaches the wire");

    /* out_request_id is optional. */
    CHECK(wasmos_sys_intent_send(&loop, 9, 1, 1, 0, 0, 0, 0, on_intent, 0, 0) == 0,
          "omitting out_request_id is allowed");
}

/* The caller-supplied-id variant exists for correlation ids minted outside the
 * loop, so its duplicate check carries the whole guarantee: two intents on one
 * id would make the first reply resolve an arbitrary one of them. */
static void test_a_caller_supplied_request_id_must_be_unique(void) {
    reset();
    wasmos_sys_event_loop_t loop;
    wasmos_sys_event_loop_init(&loop, 1, 1);

    CHECK(wasmos_sys_intent_send_with_request_id(
              &loop, 9, 1, 77, 0x50, 0, 0, 0, 0, on_intent, (void*)"first") == 0,
          "a caller-supplied id is accepted");
    CHECK(wasmos_sys_intent_send_with_request_id(
              &loop, 9, 1, 77, 0x50, 0, 0, 0, 0, on_intent, (void*)"second") == -1,
          "a second intent on the same id is refused");
    CHECK(g_sent_count == 1, "and the duplicate never reaches the wire");

    CHECK(wasmos_sys_intent_send_with_request_id(&loop, 9, 1, 0, 0x50, 0, 0, 0, 0, on_intent, 0) ==
              -1,
          "a zero request id is refused — zero is the unset marker");
    CHECK(wasmos_sys_intent_send_with_request_id(&loop, 9, 1, -5, 0x50, 0, 0, 0, 0, on_intent, 0) ==
              -1,
          "so is a negative one");

    inbox_push(0x50, 77, 0xC1);
    (void)wasmos_sys_event_loop_poll(&loop, 1);
    CHECK(traced("first") == 1, "the reply resolves the intent that owns the id");
    CHECK(traced("second") == 0, "and only that one");
}

static void test_handler_registration_replaces_and_bounds(void) {
    reset();
    wasmos_sys_event_loop_t loop;
    wasmos_sys_event_loop_init(&loop, 1, 1);

    CHECK(wasmos_sys_event_register(&loop, 0x60, on_handler, (void*)"first") == 0, "register");
    CHECK(wasmos_sys_event_register(&loop, 0x60, on_handler, (void*)"second") == 0,
          "re-registering the same type is accepted");
    inbox_push(0x60, 0, 1);
    (void)wasmos_sys_event_loop_poll(&loop, 1);
    CHECK(traced("second") == 1 && traced("first") == 0,
          "the second registration replaces the first rather than adding a duplicate");

    int filled = 1; /* 0x60 already occupies one slot */
    for (int i = 1; i < WASMOS_SYS_HANDLER_MAX; ++i) {
        if (wasmos_sys_event_register(&loop, 0x60 + i, on_handler, 0) == 0) {
            filled++;
        }
    }
    CHECK(filled == WASMOS_SYS_HANDLER_MAX, "the table holds exactly WASMOS_SYS_HANDLER_MAX types");
    CHECK(wasmos_sys_event_register(&loop, 0x1000, on_handler, 0) == -1,
          "one more distinct type is refused");
    CHECK(wasmos_sys_event_register(&loop, 0x60, on_handler, (void*)"third") == 0,
          "but replacing an already-registered type still works when full");
    CHECK(wasmos_sys_event_register(0, 1, on_handler, 0) == -1, "a NULL loop is refused");
}

static void test_a_null_loop_poll_is_safe(void) {
    reset();
    CHECK(wasmos_sys_event_loop_poll(0, 4) == 0, "polling a NULL loop handles nothing");
    wasmos_sys_intent_cancel(0, 1);
    wasmos_sys_event_set_default(0, on_default, 0);
    CHECK(g_trace_count == 0, "and none of the NULL-tolerant calls dispatch anything");
}

/* -------------------------------------------------------------------- main */

/* wasmos_ipc_select_wait_timeout reports three outcomes through one int32_t.
 * Ready and timeout are interchangeable to a caller that loops and re-polls. A
 * FAILURE is not: a failed wait returns IMMEDIATELY, so a caller that reads it
 * as a timeout stops parking and spins at full speed. wasmos_sys_wait_classify
 * separates the three; the idle waits in cli.c, ata.c, virtio_rng.c,
 * virtio_net.c and device_manager.c gate on its wasmos_sys_wait_parked form. */
static void test_a_timed_wait_is_classified(void) {
    CHECK(wasmos_sys_wait_classify(0) == WASMOS_SYS_WAIT_READY,
          "endpoint 0 is a ready endpoint, not an error");
    CHECK(wasmos_sys_wait_classify(7) == WASMOS_SYS_WAIT_READY, "as is any endpoint id");
    CHECK(wasmos_sys_wait_classify(WASMOS_TIMEOUT) == WASMOS_SYS_WAIT_TIMEOUT,
          "the window elapsing is a timeout");
    CHECK(wasmos_sys_wait_classify(WASMOS_DENIED) == WASMOS_SYS_WAIT_FAILED,
          "any other negative status is a failure");
    CHECK(wasmos_sys_wait_classify(-1) == WASMOS_SYS_WAIT_FAILED, "including the unspecific one");
}

/* The distinction only earns its keep if a caller can act on it: a failed wait
 * must be reported as not-parked so the loop can stop rather than spin. */
static void test_a_failed_wait_is_not_a_park(void) {
    CHECK(wasmos_sys_wait_parked(WASMOS_TIMEOUT) != 0, "a timeout did park for the interval");
    CHECK(wasmos_sys_wait_parked(3) != 0, "a ready endpoint did park until it was ready");
    CHECK(wasmos_sys_wait_parked(WASMOS_DENIED) == 0, "a failure did not park at all");
}

/* A loop with no timeout keeps parking on the untimed wait, which is the
 * behaviour every loop written before the clock existed relies on. */
static void test_a_loop_without_a_timeout_parks_untimed(void) {
    wasmos_sys_event_loop_t loop;
    reset();
    wasmos_sys_event_loop_init(&loop, 0x7000, 1);
    CHECK(loop.poll_timeout_ms == 0, "init leaves the loop without a clock");
    CHECK(loop.on_timeout == 0, "and without a timeout handler");

    (void)wasmos_sys_event_loop_poll(&loop, 1);
    CHECK(g_select_wait_calls == 1, "an empty poll parks on the untimed wait");
    CHECK(g_select_wait_timeout_calls == 0, "and never on the bounded one");
}

/* With a timeout set, poll takes the bounded branch and passes the interval
 * through. This is what lets a reactor hold a deadline without driving its own
 * pump. */
static void test_a_timeout_bounds_the_park(void) {
    wasmos_sys_event_loop_t loop;
    reset();
    wasmos_sys_event_loop_init(&loop, 0x7000, 1);
    loop.poll_timeout_ms = 250;

    (void)wasmos_sys_event_loop_poll(&loop, 1);
    CHECK(g_select_wait_timeout_calls == 1, "an empty poll parks on the bounded wait");
    CHECK(g_select_wait_calls == 0, "and not on the untimed one");
    CHECK(g_last_wait_timeout_ms == 250, "the loop's interval is what it asks for");
}

/* An elapsed window with nothing delivered runs on_timeout. Without this the
 * bounded park would be pointless: poll would return having done nothing and
 * whoever was waiting would still be waiting. */
static void test_an_elapsed_window_runs_the_timeout_handler(void) {
    wasmos_sys_event_loop_t loop;
    reset();
    wasmos_sys_event_loop_init(&loop, 0x7000, 1);
    loop.poll_timeout_ms = 10;
    loop.on_timeout = on_timeout_trace;
    loop.timeout_user = (void*)"tick";

    int handled = wasmos_sys_event_loop_poll(&loop, 1);
    CHECK(handled == 0, "an elapsed window handled no message");
    CHECK(traced("tick") == 1, "but it did run the timeout handler");
}

/* A message that arrives during the bounded window is dispatched as usual, and
 * the timeout handler does NOT run: a poll reports one outcome, not both. */
static void test_a_message_during_the_window_beats_the_timeout(void) {
    wasmos_sys_event_loop_t loop;
    reset();
    wasmos_sys_event_loop_init(&loop, 0x7000, 1);
    loop.poll_timeout_ms = 10;
    loop.on_timeout = on_timeout_trace;
    loop.timeout_user = (void*)"tick";
    wasmos_sys_event_set_default(&loop, on_default, (void*)"default");
    g_deliver_on_wait = 1;

    int handled = wasmos_sys_event_loop_poll(&loop, 1);
    CHECK(handled == 1, "the delivered message was handled");
    CHECK(traced("default") == 1, "by the default handler");
    CHECK(traced("tick") == 0, "and the timeout handler did not also run");
}

/* A timeout with no handler installed is inert rather than a crash: the field
 * is optional, and a loop may want a bounded park purely to re-check its own
 * state on return. */
static void test_a_timeout_without_a_handler_is_inert(void) {
    wasmos_sys_event_loop_t loop;
    reset();
    wasmos_sys_event_loop_init(&loop, 0x7000, 1);
    loop.poll_timeout_ms = 10;

    int handled = wasmos_sys_event_loop_poll(&loop, 1);
    CHECK(handled == 0, "nothing was handled");
    CHECK(g_select_wait_timeout_calls == 1, "and the bounded park still happened");
}

/* A liveness probe is answered by the loop itself: HEALTH_RESP back to the
 * prober, from the loop's endpoint, with the probe's request id. It reaches no
 * intent -- not even one whose request id it carries -- no handler for its
 * type, and not the default; the intent it collided with stays pending. */
static void test_a_health_probe_is_answered_by_the_loop(void) {
    reset();
    wasmos_sys_event_loop_t loop;
    wasmos_sys_event_loop_init(&loop, 1, 700);
    wasmos_sys_event_register(&loop, WASMOS_IPC_HEALTH_REQ, on_handler, (void*)"handler");
    wasmos_sys_event_set_default(&loop, on_default, (void*)"default");
    int32_t rid = 0;
    CHECK(wasmos_sys_intent_send(
              &loop, 9, 1, 0x4242, 0, 0, 0, 0, on_intent, (void*)"intent", &rid) == 0,
          "an intent is pending");

    inbox_push(WASMOS_IPC_HEALTH_REQ, rid, 0);
    g_inbox[(g_inbox_head + g_inbox_count - 1) % INBOX_MAX].source = 9;
    CHECK(wasmos_sys_event_loop_poll(&loop, 4) == 1, "the probe is handled");
    CHECK(traced("intent") == 0 && traced("handler") == 0 && traced("default") == 0,
          "and nobody else sees it");
    CHECK(g_sent_count == 2, "one answer went out");
    CHECK(g_sent[1].type == WASMOS_IPC_HEALTH_RESP && g_sent[1].destination == 9 &&
              g_sent[1].source == 1 && g_sent[1].request_id == rid,
          "HEALTH_RESP to the prober, from the loop's endpoint, with its request id");

    reset();
    inbox_push(0x4242, rid, 0x55);
    CHECK(wasmos_sys_event_loop_poll(&loop, 4) == 1 && traced("intent") == 1,
          "the intent the probe's id matched still resolves");
}

/* A loop takes messages from every endpoint it was given, each joining its one
 * select set; handlers tell them apart by msg->destination. */
static void test_added_endpoints_join_the_select_set_and_are_drained(void) {
    reset();
    wasmos_sys_event_loop_t loop;
    wasmos_sys_event_loop_init(&loop, 1, 800);
    CHECK(wasmos_sys_event_loop_add_endpoint(&loop, 5) == WASMOS_ERR_NONE &&
              wasmos_sys_event_loop_add_endpoint(&loop, 6) == WASMOS_ERR_NONE,
          "two endpoints join the loop");
    CHECK(g_select_added_count == 3 && g_select_added[0] == 1 && g_select_added[1] == 5 &&
              g_select_added[2] == 6,
          "the receiver and both added endpoints are in the loop's select set");
    wasmos_sys_event_register(&loop, 0x7100, on_handler, (void*)"handler");
    inbox_push_to(6, PEER_EP, 0x7100, 0, 0x66);
    inbox_push_to(5, PEER_EP, 0x7100, 0, 0x55);
    CHECK(wasmos_sys_event_loop_poll(&loop, 8) == 2, "both are delivered by one poll");
    CHECK(g_trace_count == 2, "the handler ran for each");
    int seen5 = 0, seen6 = 0;
    for (int i = 0; i < g_trace_count; ++i) {
        seen5 |= g_trace[i].arg0 == 0x55 && g_trace[i].destination == 5;
        seen6 |= g_trace[i].arg0 == 0x66 && g_trace[i].destination == 6;
    }
    CHECK(seen5 && seen6, "each names the endpoint it arrived on");
}

/* The endpoints are taken from in turn, so one with a backlog cannot keep the
 * others waiting. */
static void test_endpoints_are_taken_from_in_turn(void) {
    reset();
    wasmos_sys_event_loop_t loop;
    wasmos_sys_event_loop_init(&loop, 1, 900);
    (void)wasmos_sys_event_loop_add_endpoint(&loop, 5);
    wasmos_sys_event_register(&loop, 0x7100, on_handler, (void*)"handler");
    for (int i = 0; i < 3; ++i) {
        inbox_push_to(1, PEER_EP, 0x7100, 0, 0x10 + i);
    }
    for (int i = 0; i < 3; ++i) {
        inbox_push_to(5, PEER_EP, 0x7100, 0, 0x50 + i);
    }
    CHECK(wasmos_sys_event_loop_poll(&loop, 4) == 4, "four of six in one budget");
    CHECK(g_trace_count == 4 && g_trace[0].destination != g_trace[1].destination &&
              g_trace[1].destination != g_trace[2].destination &&
              g_trace[2].destination != g_trace[3].destination,
          "alternating between the receiver and the added endpoint");
}

/* A request sent from an added endpoint is answered there, and its reply
 * resolves the intent like any other. */
static void test_a_reply_on_an_added_endpoint_resolves_its_intent(void) {
    reset();
    wasmos_sys_event_loop_t loop;
    wasmos_sys_event_loop_init(&loop, 1, 1000);
    (void)wasmos_sys_event_loop_add_endpoint(&loop, 5);
    int32_t rid = 0;
    CHECK(wasmos_sys_intent_send(
              &loop, PEER_EP, 5, 0x4343, 0, 0, 0, 0, on_intent, (void*)"intent", &rid) == 0,
          "a request goes out from the added endpoint");
    inbox_push_to(5, PEER_EP, 0x4343, rid, 0x77);
    CHECK(wasmos_sys_event_loop_poll(&loop, 4) == 1 && traced("intent") == 1,
          "its reply resolves the intent");
}

/* A liveness probe is answered from the endpoint that was probed. */
static void test_a_probe_on_an_added_endpoint_is_answered_from_it(void) {
    reset();
    wasmos_sys_event_loop_t loop;
    wasmos_sys_event_loop_init(&loop, 1, 1100);
    (void)wasmos_sys_event_loop_add_endpoint(&loop, 5);
    inbox_push_to(5, PEER_EP, WASMOS_IPC_HEALTH_REQ, 42, 0);
    CHECK(wasmos_sys_event_loop_poll(&loop, 4) == 1, "the probe is handled");
    CHECK(g_sent_count == 1 && g_sent[0].type == WASMOS_IPC_HEALTH_RESP && g_sent[0].source == 5 &&
              g_sent[0].destination == PEER_EP,
          "HEALTH_RESP comes from the probed endpoint");
}

/* add_endpoint refuses what a select set cannot take or the loop already has. */
static void test_add_endpoint_refusals(void) {
    reset();
    wasmos_sys_event_loop_t loop;
    wasmos_sys_event_loop_init(&loop, 1, 1200);
    CHECK(wasmos_sys_event_loop_add_endpoint(NULL, 5) == WASMOS_INVAL, "a NULL loop");
    CHECK(wasmos_sys_event_loop_add_endpoint(&loop, -1) == WASMOS_INVAL, "a negative endpoint");
    CHECK(wasmos_sys_event_loop_add_endpoint(&loop, 1) == WASMOS_INVAL, "the receiver again");
    CHECK(wasmos_sys_event_loop_add_endpoint(&loop, 5) == WASMOS_ERR_NONE &&
              wasmos_sys_event_loop_add_endpoint(&loop, 5) == WASMOS_INVAL,
          "an endpoint twice");
    for (int32_t ep = 6; ep < 6 + WASMOS_SYS_LOOP_EXTRA_ENDPOINTS - 1; ++ep) {
        CHECK(wasmos_sys_event_loop_add_endpoint(&loop, ep) == WASMOS_ERR_NONE, "room left");
    }
    CHECK(wasmos_sys_event_loop_add_endpoint(&loop, 99) == WASMOS_FULL,
          "past what a select set watches");

    reset();
    g_select_create_result = -1;
    wasmos_sys_event_loop_t bare;
    wasmos_sys_event_loop_init(&bare, 1, 1300);
    CHECK(wasmos_sys_event_loop_add_endpoint(&bare, 5) == WASMOS_NOENT,
          "a loop without a select set has nothing to add to");
}

int main(void) {
    struct {
        const char* name;
        void (*fn)(void);
    } tests[] = {
        {"L20 a timed wait is classified", test_a_timed_wait_is_classified},
        {"L21 a failed wait is not a park", test_a_failed_wait_is_not_a_park},
        {"L1 init builds a select set", test_init_builds_a_select_set},
        {"L2 an intent wins over a type handler", test_an_intent_wins_over_a_type_handler},
        {"L2b another peer's id is not the reply", test_another_peers_id_is_not_the_reply},
        {"L3 unmatched replies fall through",
         test_unmatched_replies_fall_through_to_handler_then_default},
        {"L4 the budget bounds the work", test_the_budget_bounds_the_work_per_poll},
        {"L5 an empty endpoint blocks", test_an_empty_endpoint_blocks_instead_of_spinning},
        {"L6 intent capacity and release", test_intent_capacity_and_release},
        {"L7 a failed send frees its slot", test_a_failed_send_does_not_strand_an_intent_slot},
        {"L8 intent send validates arguments", test_intent_send_validates_its_arguments},
        {"L9 a caller-supplied id must be unique",
         test_a_caller_supplied_request_id_must_be_unique},
        {"L10 handler registration replaces and bounds",
         test_handler_registration_replaces_and_bounds},
        {"L11 a NULL loop poll is safe", test_a_null_loop_poll_is_safe},
        {"L12 no timeout parks untimed", test_a_loop_without_a_timeout_parks_untimed},
        {"L13 a timeout bounds the park", test_a_timeout_bounds_the_park},
        {"L14 an elapsed window runs on_timeout", test_an_elapsed_window_runs_the_timeout_handler},
        {"L15 a message beats the timeout", test_a_message_during_the_window_beats_the_timeout},
        {"L16 a timeout with no handler is inert", test_a_timeout_without_a_handler_is_inert},
        {"L17 a health probe is answered by the loop", test_a_health_probe_is_answered_by_the_loop},
        {"L22 added endpoints join the select set and are drained",
         test_added_endpoints_join_the_select_set_and_are_drained},
        {"L23 endpoints are taken from in turn", test_endpoints_are_taken_from_in_turn},
        {"L24 a reply on an added endpoint resolves its intent",
         test_a_reply_on_an_added_endpoint_resolves_its_intent},
        {"L25 a probe on an added endpoint is answered from it",
         test_a_probe_on_an_added_endpoint_is_answered_from_it},
        {"L26 add_endpoint refusals", test_add_endpoint_refusals},
    };

    /* Randomized order: a case that leaks state must not be able to make its
     * neighbour pass. Replay a failure with WASMOS_TEST_SEED. */
    const int test_count = (int)(sizeof(tests) / sizeof(tests[0]));
    int order[WASMOS_TEST_MAX_CASES];
    const uint64_t seed = wasmos_test_shuffle(order, test_count);

    for (int i = 0; i < test_count; ++i) {
        int before = g_failures;
        printf("  ... %s\n", tests[order[i]].name);
        fflush(stdout);
        tests[order[i]].fn();
        if (g_failures != before) {
            printf("[fail] %s\n", tests[order[i]].name);
        }
    }
    printf("test_libsys_event_loop: %d checks, %d failures\n", g_checks, g_failures);
    if (g_failures != 0) {
        wasmos_test_report_seed(seed);
    }
    return g_failures == 0 ? 0 : 1;
}
