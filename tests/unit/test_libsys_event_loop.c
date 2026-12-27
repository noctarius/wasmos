/* test_libsys_event_loop.c — host tests for the libsys service event loop.
 *
 * wasmos_sys_event_loop_* is the dispatch core every WASM service runs: it
 * correlates replies to outstanding intents, routes unsolicited traffic to
 * type handlers, and falls back to a default. The priority rule it implements
 * -- replies before unsolicited traffic -- is stated in
 * docs/architecture/09-process-and-ipc.md and otherwise only in the control
 * flow of wasmos_sys_event_loop_poll.
 *
 * The dispatch core is src/shared/libsys/event_loop.c, built under
 * WASMOS_COROUTINES_RUNTIME_WASM over the WASM hostcall imports, and off wasm
 * WASMOS_WASM_IMPORT expands to nothing, so this file supplies its own
 * definitions of those imports: the kernel side becomes a scripted queue and
 * the dispatch logic runs unmodified. Nothing runs under WARP here;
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
#include "stubs_ipc_message.h"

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

/* An endpoint whose receive fails as a destroyed one does (WASMOS_NOENT); -1
 * for none. */
static int32_t g_dead_endpoint = -1;

/* Doorbells 40 and 41: a scripted notification counter each, read and cleared
 * by wasmos_ipc_notification_take, which counts its calls. g_ring_on_wait
 * raises doorbell 40 from inside the next wait, which then reports a wake with
 * no message, as a doorbell wake does. */
#define DOORBELL_EP 40
static uint32_t g_bell[2];
static int g_bell_takes;
static int g_ring_on_wait;
/* The scheduler clock wasmos_sched_ticks reports. A bounded wait that times out
 * advances it by its timeout, as an elapsed window does. */
static uint32_t g_ticks;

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

/* Queues a PROC_IPC_ERROR from `source` as the PM sends one: arg0 names the
 * request it answers and arg1 carries the code. */
static void inbox_push_error(int32_t source, int32_t request_id, int32_t request_type,
                             int32_t code) {
    inbox_push_from(source, PROC_IPC_ERROR, request_id, request_type);
    g_inbox[(g_inbox_head + g_inbox_count - 1) % INBOX_MAX].arg1 = (uint32_t)code;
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
    if (endpoint == g_dead_endpoint) {
        return WASMOS_NOENT;
    }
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

/* Host calls that receive, counted so a case can pin how many a poll costs. */
static int g_try_recv_calls;
static int g_wait_recv_calls;

int32_t wasmos_ipc_try_recv_messages(int32_t endpoint, wasmos_ipc_message_t* out, int32_t len) {
    (void)len;
    g_try_recv_calls++;
    return stub_ipc_message_take(wasmos_ipc_drain(endpoint), out);
}

int32_t wasmos_ipc_recv_messages(int32_t endpoint, wasmos_ipc_message_t* out, int32_t len) {
    (void)len;
    return stub_ipc_message_take(wasmos_ipc_select_one(endpoint), out);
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
    if (g_ring_on_wait > 0) {
        g_ring_on_wait--;
        g_bell[0]++;
    }
    if (g_deliver_on_wait > 0) {
        g_deliver_on_wait--;
        inbox_push(0x7000, 0, 0xBB);
    }
    return 0;
}

int32_t wasmos_ipc_notification_take(int32_t endpoint) {
    g_bell_takes++;
    if (endpoint != DOORBELL_EP && endpoint != DOORBELL_EP + 1) {
        return WASMOS_NOENT;
    }
    const uint32_t count = g_bell[endpoint - DOORBELL_EP];
    g_bell[endpoint - DOORBELL_EP] = 0;
    return (int32_t)count;
}

int32_t wasmos_sched_ticks(void) {
    return (int32_t)g_ticks;
}

/* The bounded park. Like wasmos_ipc_select_wait it does not actually block --
 * see the MODELLING NOTE. It reports WASMOS_TIMEOUT, which is what an elapsed
 * window looks like to the loop, unless it delivers: that is a wake, reported
 * as ready, and what lets a case show that a message beats the timeout to the
 * handler. */
int32_t wasmos_ipc_select_wait_timeout(int32_t sel, int32_t timeout_ms) {
    (void)sel;
    g_select_wait_timeout_calls++;
    g_last_wait_timeout_ms = timeout_ms;
    if (g_ring_on_wait > 0) {
        g_ring_on_wait--;
        g_bell[0]++;
        return DOORBELL_EP;
    }
    if (g_deliver_on_wait > 0) {
        g_deliver_on_wait--;
        inbox_push(0x7000, 0, 0xBB);
        return 0;
    }
    g_ticks += (uint32_t)(((uint64_t)(uint32_t)timeout_ms * WASMOS_SCHED_TICK_HZ + 999u) / 1000u);
    return WASMOS_TIMEOUT;
}

/* One host call, in the kernel's order (stubs_ipc_message.h): a message
 * already queued on `endpoint` is returned without waiting; otherwise the wait
 * it names runs (counted with the plain waits, and delivering on them as they
 * do), then a receive from `endpoint` alone. */
int32_t wasmos_ipc_select_wait_recv(int32_t sel, int32_t endpoint, wasmos_ipc_message_t* out,
                                    int32_t len, int32_t timeout_ms) {
    (void)len;
    g_wait_recv_calls++;
    const int32_t queued = stub_ipc_message_take(wasmos_ipc_drain(endpoint), out);
    if (queued != 0) {
        return queued; /* the kernel's wait returns at once on a queued message */
    }
    const int32_t waited = timeout_ms > 0 ? wasmos_ipc_select_wait_timeout(sel, timeout_ms)
                                          : wasmos_ipc_select_wait(sel);
    return waited < 0 ? waited : stub_ipc_message_take(wasmos_ipc_drain(endpoint), out);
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
/* The blocking receive of the request helpers. A forced g_select_one_result is
 * returned as is (a failing receive reports a negative code); otherwise it
 * takes the next scripted message for `endpoint` and reports 1. An empty inbox
 * also reports -1: a real receive would block forever, and a case that reaches
 * it has scripted too few replies. */
static int32_t g_select_one_result;
int32_t wasmos_ipc_select_one(int32_t endpoint) {
    if (g_select_one_result != 0) {
        return g_select_one_result;
    }
    return wasmos_ipc_drain(endpoint) == 1 ? 1 : -1;
}

/* The yields between retries only count: nothing else runs on the host. */
static int g_yields;
int32_t wasmos_sched_yield(void) {
    g_yields++;
    return 0;
}

/* One scripted transfer buffer. Each g_xfer_*_result is what its host call
 * reports; read copies g_xfer_contents out when it succeeds, and release counts
 * so a case can pin that every exit path gives the buffer back. */
#define XFER_BUFFER_ID 3
static int32_t g_xfer_size;
static int32_t g_xfer_acquire_result;
static int32_t g_xfer_write_result;
static int32_t g_xfer_borrow_result;
static int32_t g_xfer_read_result;
static int g_xfer_releases;
static const char* g_xfer_contents;
int32_t wasmos_xfer_buffer_size(void) {
    return g_xfer_size;
}
int32_t wasmos_xfer_buffer_acquire(int32_t minimum_size) {
    (void)minimum_size;
    return g_xfer_acquire_result;
}
int32_t wasmos_xfer_buffer_write(int32_t buffer_id, const void* src, int32_t len, int32_t offset) {
    (void)buffer_id;
    (void)src;
    (void)len;
    (void)offset;
    return g_xfer_write_result;
}
int32_t wasmos_xfer_buffer_borrow(int32_t grantee, int32_t buffer_id, int32_t flags) {
    (void)grantee;
    (void)buffer_id;
    (void)flags;
    return g_xfer_borrow_result;
}
int32_t wasmos_xfer_buffer_read(int32_t buffer_id, void* dst, int32_t len, int32_t offset) {
    (void)buffer_id;
    if (g_xfer_read_result != 0) {
        return g_xfer_read_result;
    }
    if (g_xfer_contents) {
        memcpy(dst, g_xfer_contents + offset, (size_t)len);
    }
    return 0;
}
int32_t wasmos_xfer_buffer_release(int32_t buffer_id) {
    (void)buffer_id;
    g_xfer_releases++;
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
    g_try_recv_calls = 0;
    g_wait_recv_calls = 0;
    g_dead_endpoint = -1;
    g_select_destroy_calls = 0;
    g_select_wait_timeout_calls = 0;
    g_last_wait_timeout_ms = -1;
    g_deliver_on_wait = 0;
    g_trace_count = 0;
    memset(g_trace, 0, sizeof(g_trace));
    g_select_one_result = 0;
    g_yields = 0;
    g_xfer_size = 4096;
    g_xfer_acquire_result = XFER_BUFFER_ID;
    g_xfer_write_result = 0;
    g_xfer_borrow_result = 7;
    g_xfer_read_result = 0;
    g_xfer_releases = 0;
    g_xfer_contents = 0;
    g_bell[0] = g_bell[1] = 0;
    g_bell_takes = 0;
    g_ring_on_wait = 0;
    g_ticks = 0;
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
    /* Regression: #658. The refusal names the full table. */
    CHECK(wasmos_sys_intent_send(&loop, 9, 1, 0x30, 0, 0, 0, 0, on_intent, 0, &overflow) ==
              WASMOS_ERR_LIBSYS_INTENT_TABLE_FULL,
          "the next intent is refused as a full table rather than overwriting one");
    CHECK(
        wasmos_sys_intent_send_with_request_id(&loop, 9, 1, 4000, 0x30, 0, 0, 0, 0, on_intent, 0) ==
            WASMOS_ERR_LIBSYS_INTENT_TABLE_FULL,
        "and so is one with a caller-chosen id");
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

    /* Regression: #658. The send's own status is what the caller gets. */
    g_send_result = WASMOS_FULL; /* the destination queue is full */
    int32_t rid = 0;
    CHECK(wasmos_sys_intent_send(&loop, 9, 1, 0x40, 0, 0, 0, 0, on_intent, 0, &rid) == WASMOS_FULL,
          "a send failure is reported with the send's status");
    CHECK(wasmos_sys_intent_send_with_request_id(
              &loop, 9, 1, 4100, 0x40, 0, 0, 0, 0, on_intent, 0) == WASMOS_FULL,
          "by both forms");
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
    /* Regression: #658: each refusal is WASMOS_ERR_LIBSYS_BAD_ARGS. */
    CHECK(wasmos_sys_intent_send(0, 9, 1, 1, 0, 0, 0, 0, on_intent, 0, &rid) ==
              WASMOS_ERR_LIBSYS_BAD_ARGS,
          "a NULL loop is refused");
    CHECK(wasmos_sys_intent_send(&loop, 9, 1, 1, 0, 0, 0, 0, 0, 0, &rid) ==
              WASMOS_ERR_LIBSYS_BAD_ARGS,
          "an intent with no resolve callback is refused — it could never be delivered");
    CHECK(wasmos_sys_event_set_default(&loop, 0, 0) == WASMOS_ERR_LIBSYS_BAD_ARGS,
          "a default handler with no callback is refused");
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
              &loop, 9, 1, 77, 0x50, 0, 0, 0, 0, on_intent, (void*)"second") ==
              WASMOS_ERR_LIBSYS_DUPLICATE_REQUEST_ID,
          "a second intent on the same id is refused as a duplicate (Regression: #658)");
    CHECK(g_sent_count == 1, "and the duplicate never reaches the wire");

    CHECK(wasmos_sys_intent_send_with_request_id(&loop, 9, 1, 0, 0x50, 0, 0, 0, 0, on_intent, 0) ==
              WASMOS_ERR_LIBSYS_BAD_ARGS,
          "a zero request id is refused — zero is the unset marker");
    CHECK(wasmos_sys_intent_send_with_request_id(&loop, 9, 1, -5, 0x50, 0, 0, 0, 0, on_intent, 0) ==
              WASMOS_ERR_LIBSYS_BAD_ARGS,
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
    CHECK(wasmos_sys_event_register(&loop, 0x1000, on_handler, 0) ==
              WASMOS_ERR_LIBSYS_HANDLER_TABLE_FULL,
          "one more distinct type is refused as a full table (Regression: #658)");
    CHECK(wasmos_sys_event_register(&loop, 0x60, on_handler, (void*)"third") == 0,
          "but replacing an already-registered type still works when full");
    CHECK(wasmos_sys_event_register(0, 1, on_handler, 0) == WASMOS_ERR_LIBSYS_BAD_ARGS,
          "a NULL loop is refused");
}

/* A NULL loop is refused by poll and drain with WASMOS_ERR_LIBSYS_BAD_ARGS, as
 * the native loop's poll refuses it. */
static void test_a_null_loop_poll_is_refused(void) {
    reset();
    CHECK(wasmos_sys_event_loop_poll(0, 4) == WASMOS_ERR_LIBSYS_BAD_ARGS,
          "polling a NULL loop is BAD_ARGS");
    CHECK(wasmos_sys_event_loop_drain(0, 4) == WASMOS_ERR_LIBSYS_BAD_ARGS,
          "draining a NULL loop is BAD_ARGS");
    wasmos_sys_intent_cancel(0, 1);
    wasmos_sys_event_set_default(0, on_default, 0);
    CHECK(g_trace_count == 0, "and none of the NULL-tolerant calls dispatch anything");
}

/* ------------------------------------------------ the blocking helpers */

#define PROC_EP 20
#define FS_EP 21
#define REPLY_EP 5

/* Regression: #658. A failed receive is named, not a bare -1: the code
 * ipc_recv_messages reports is passed on (#671). */
static void test_recv_matching_names_a_failed_receive(void) {
    reset();
    wasmos_ipc_message_t reply;
    g_select_one_result = WASMOS_NOENT; /* the receive's code for an unknown endpoint */
    CHECK(wasmos_sys_ipc_recv_matching(REPLY_EP, 40, &reply) == WASMOS_NOENT,
          "a receive that fails passes on the receive's code");
    g_select_one_result = 0;
    inbox_push(0x99, 39, 0);
    inbox_push(0x99, 40, 0x1234);
    CHECK(wasmos_sys_ipc_recv_matching(REPLY_EP, 40, &reply) == 0 && reply.arg0 == 0x1234,
          "the matching reply is still delivered past another id");
}

/* Regression: #658. await_reply tells a bad argument, a failed receive and an
 * exhausted retry budget apart. */
static void test_await_reply_names_each_failure(void) {
    reset();
    wasmos_ipc_message_t reply;
    CHECK(wasmos_sys_ipc_await_reply(-1, 40, &reply, 0, 0, "t", 0) == WASMOS_ERR_LIBSYS_BAD_ARGS,
          "a negative endpoint is BAD_ARGS");
    CHECK(wasmos_sys_ipc_await_reply(REPLY_EP, 40, 0, 0, 0, "t", 0) == WASMOS_ERR_LIBSYS_BAD_ARGS,
          "a NULL reply record is BAD_ARGS");
    g_select_one_result = WASMOS_NOENT;
    CHECK(wasmos_sys_ipc_await_reply(REPLY_EP, 40, &reply, 0, 0, "t", 0) == WASMOS_NOENT,
          "a receive that fails passes on the receive's code");
    g_select_one_result = 0;
    inbox_push(0x99, 41, 0);
    inbox_push(0x99, 42, 0);
    CHECK(wasmos_sys_ipc_await_reply(REPLY_EP, 40, &reply, 0, 0, "t", 2) ==
              WASMOS_ERR_LIBSYS_NO_REPLY,
          "two other messages exhaust a budget of two as NO_REPLY");
}

/* Regression: #658. A sync spawn reports the PM's own code, a reply it cannot
 * read as UNEXPECTED_REPLY, and a send failure as the send's status. */
static void test_spawn_sync_reports_the_pm_code(void) {
    reset();
    inbox_push_from(PROC_EP, PROC_IPC_RESP, 50, 42);
    CHECK(wasmos_sys_spawn_sync(PROC_EP, REPLY_EP, 1, 0, 50) == 42, "a spawned child's pid");
    inbox_push_error(PROC_EP, 51, PROC_IPC_SPAWN_SYNC, WASMOS_ERR_PROC_SPAWN_FS_READ);
    CHECK(wasmos_sys_spawn_sync(PROC_EP, REPLY_EP, 1, 0, 51) == WASMOS_ERR_PROC_SPAWN_FS_READ,
          "PROC_IPC_ERROR's code is passed on");
    inbox_push_error(PROC_EP, 52, PROC_IPC_SPAWN_PATH_SYNC, 0);
    CHECK(wasmos_sys_spawn_path_sync(PROC_EP, REPLY_EP, 4, 0, 52) ==
              WASMOS_ERR_LIBSYS_UNEXPECTED_REPLY,
          "an error that carries no code is UNEXPECTED_REPLY");
    inbox_push_from(PROC_EP, 0x77, 53, 9);
    CHECK(wasmos_sys_spawn_path_sync(PROC_EP, REPLY_EP, 4, 0, 53) ==
              WASMOS_ERR_LIBSYS_UNEXPECTED_REPLY,
          "a reply of another type is UNEXPECTED_REPLY");
    g_send_result = WASMOS_DENIED;
    CHECK(wasmos_sys_spawn_sync(PROC_EP, REPLY_EP, 1, 0, 54) == WASMOS_DENIED,
          "a refused send is the send's status");
}

/* Regression: #658. A lookup that never resolves names that, after yielding
 * between its attempts. */
static void test_svc_lookup_retry_names_an_unresolved_name(void) {
    reset();
    inbox_push_from(PROC_EP, SVC_IPC_LOOKUP_RESP, 60, -1);
    inbox_push_from(PROC_EP, SVC_IPC_LOOKUP_RESP, 61, -1);
    CHECK(wasmos_sys_svc_lookup_retry(PROC_EP, REPLY_EP, "absent", 60, 2) ==
              WASMOS_ERR_LIBSYS_NOT_REGISTERED,
          "two unknown-name answers are NOT_REGISTERED");
    CHECK(g_yields == 2, "with a yield after each attempt");
    inbox_push_from(PROC_EP, SVC_IPC_LOOKUP_RESP, 70, 33);
    CHECK(wasmos_sys_svc_lookup_retry(PROC_EP, REPLY_EP, "present", 70, 2) == 33,
          "a registered name resolves to its endpoint");
}

/* Regression: #658. The grantee-side buffer helpers name a bad argument and
 * pass the host call's refusal on. */
static void test_buffer_helpers_pass_the_refusal_on(void) {
    reset();
    char buf[8];
    CHECK(wasmos_sys_buffer_read(0, buf, 4, 0) == WASMOS_ERR_LIBSYS_BAD_ARGS, "buffer id 0");
    CHECK(wasmos_sys_buffer_write(3, 0, 4, 0) == WASMOS_ERR_LIBSYS_BAD_ARGS, "a NULL source");
    CHECK(wasmos_sys_buffer_read(3, buf, -1, 0) == WASMOS_ERR_LIBSYS_BAD_ARGS, "a negative length");
    g_xfer_read_result = WASMOS_ERR_XFER_BUFFER_NOT_FOUND;
    CHECK(wasmos_sys_buffer_read(3, buf, 4, 0) == WASMOS_ERR_XFER_BUFFER_NOT_FOUND,
          "a refused read is the host call's code");
    g_xfer_write_result = WASMOS_ERR_XFER_BUFFER_NO_ACCESS;
    CHECK(wasmos_sys_buffer_write(3, buf, 4, 0) == WASMOS_ERR_XFER_BUFFER_NO_ACCESS,
          "a refused write is the host call's code");
}

/* Regression: #658. fs_read_path reports the filesystem's code and each of its
 * own refusals, and gives the buffer back on every path that acquired it. */
static void test_fs_read_path_reports_the_fs_code(void) {
    char out[16];
    reset();
    g_xfer_contents = "hello";
    inbox_push_from(FS_EP, FS_IPC_RESP, 80, 5);
    CHECK(wasmos_sys_fs_read_path(FS_EP, REPLY_EP, 80, "/a", out, sizeof(out)) == 5 &&
              strcmp(out, "hello") == 0,
          "a read returns its length and text");

    reset();
    inbox_push_from(FS_EP, FS_IPC_ERROR, 81, WASMOS_ERR_FS_NOT_FOUND);
    CHECK(wasmos_sys_fs_read_path(FS_EP, REPLY_EP, 81, "/a", out, sizeof(out)) ==
              WASMOS_ERR_FS_NOT_FOUND,
          "FS_IPC_ERROR's code is passed on");
    CHECK(g_xfer_releases == 1, "and the buffer is released");

    reset();
    inbox_push_from(FS_EP, FS_IPC_RESP, 82, WASMOS_ERR_FS_NOT_FOUND);
    CHECK(wasmos_sys_fs_read_path(FS_EP, REPLY_EP, 82, "/a", out, sizeof(out)) ==
              WASMOS_ERR_FS_NOT_FOUND,
          "a negative read length is passed on as the code it is");

    reset();
    inbox_push_from(FS_EP, 0x77, 83, 0);
    CHECK(wasmos_sys_fs_read_path(FS_EP, REPLY_EP, 83, "/a", out, sizeof(out)) ==
              WASMOS_ERR_LIBSYS_UNEXPECTED_REPLY,
          "a reply of another type is UNEXPECTED_REPLY");

    reset();
    g_select_one_result = WASMOS_NOENT;
    CHECK(wasmos_sys_fs_read_path(FS_EP, REPLY_EP, 84, "/a", out, sizeof(out)) == WASMOS_NOENT,
          "a failed receive passes on the receive's code");
    CHECK(g_xfer_releases == 1, "and the buffer is released");

    reset();
    CHECK(wasmos_sys_fs_read_path(FS_EP, REPLY_EP, 85, 0, out, sizeof(out)) ==
              WASMOS_ERR_LIBSYS_BAD_ARGS,
          "a NULL path is BAD_ARGS");
    CHECK(wasmos_sys_fs_read_path(FS_EP, REPLY_EP, 85, "", out, sizeof(out)) ==
              WASMOS_ERR_LIBSYS_BAD_ARGS,
          "an empty path is BAD_ARGS");
    g_xfer_size = 2;
    CHECK(wasmos_sys_fs_read_path(FS_EP, REPLY_EP, 85, "/abc", out, sizeof(out)) ==
              WASMOS_ERR_LIBSYS_PATH_TOO_LONG,
          "a path past the transfer buffer is PATH_TOO_LONG");

    reset();
    g_xfer_acquire_result = WASMOS_ERR_XFER_BUFFER_INVALID_SIZE;
    CHECK(wasmos_sys_fs_read_path(FS_EP, REPLY_EP, 86, "/a", out, sizeof(out)) ==
              WASMOS_ERR_XFER_BUFFER_INVALID_SIZE,
          "a refused acquire is the host call's code");
    reset();
    g_xfer_borrow_result = WASMOS_ERR_XFER_BUFFER_NO_ACCESS;
    CHECK(wasmos_sys_fs_read_path(FS_EP, REPLY_EP, 87, "/a", out, sizeof(out)) ==
              WASMOS_ERR_XFER_BUFFER_NO_ACCESS,
          "a refused grant is the host call's code");
    CHECK(g_xfer_releases == 1, "and the buffer is released");
    reset();
    g_send_result = WASMOS_DENIED;
    CHECK(wasmos_sys_fs_read_path(FS_EP, REPLY_EP, 88, "/a", out, sizeof(out)) == WASMOS_DENIED,
          "a refused send is the send's status");
    CHECK(g_xfer_releases == 1, "and the buffer is released");

    reset();
    g_xfer_write_result = WASMOS_ERR_XFER_BUFFER_NO_ACCESS;
    CHECK(wasmos_sys_fs_read_path(FS_EP, REPLY_EP, 89, "/a", out, sizeof(out)) ==
              WASMOS_ERR_XFER_BUFFER_NO_ACCESS,
          "a refused path write is the host call's code");
    CHECK(g_xfer_releases == 1, "and the buffer is released");

    reset();
    inbox_push_from(FS_EP, FS_IPC_RESP, 90, 3);
    g_xfer_read_result = WASMOS_ERR_XFER_BUFFER_NOT_FOUND;
    CHECK(wasmos_sys_fs_read_path(FS_EP, REPLY_EP, 90, "/a", out, sizeof(out)) ==
              WASMOS_ERR_XFER_BUFFER_NOT_FOUND,
          "a refused read of the blob is the host call's code");
    CHECK(g_xfer_releases == 1, "and the buffer is released");

    reset();
    char small[4];
    g_xfer_contents = "abcdefgh";
    inbox_push_from(FS_EP, FS_IPC_RESP, 91, 8);
    CHECK(wasmos_sys_fs_read_path(FS_EP, REPLY_EP, 91, "/a", small, sizeof(small)) == 3 &&
              strcmp(small, "abc") == 0,
          "a blob past out_text is truncated to its room and terminated");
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

/* A poll that parks and the receive that follows are one host call: the wait
 * hands back the message it woke for, so neither a queued message nor one that
 * arrives during the park costs an empty receive beside it. */
static void test_a_parked_poll_is_one_host_call(void) {
    reset();
    wasmos_sys_event_loop_t loop;
    wasmos_sys_event_loop_init(&loop, 1, 1);
    wasmos_sys_event_set_default(&loop, on_default, (void*)"default");

    inbox_push(0x7000, 0, 0xAA);
    CHECK(wasmos_sys_event_loop_poll(&loop, 1) == 1, "a queued message is handled");
    CHECK(g_wait_recv_calls == 1 && g_try_recv_calls == 0,
          "by one wait-and-receive, with no receive beside it");

    reset();
    g_deliver_on_wait = 1;
    CHECK(wasmos_sys_event_loop_poll(&loop, 1) == 1, "a message arriving during the park runs");
    CHECK(g_wait_recv_calls == 1 && g_try_recv_calls == 0, "again by one wait-and-receive alone");
}

/* An endpoint a caller added to the loop's select set itself (not through
 * add_endpoint) wakes the park, but its message is the caller's: poll leaves it
 * queued and reports nothing handled, so the caller can serve it. */
static void test_a_foreign_endpoint_in_the_set_is_left_queued(void) {
    reset();
    wasmos_sys_event_loop_t loop;
    wasmos_sys_event_loop_init(&loop, 1, 1);
    wasmos_sys_event_set_default(&loop, on_default, (void*)"default");
    (void)wasmos_ipc_select_add(loop.select_id, 7);
    inbox_push_to(7, PEER_EP, 0x7100, 0, 0x77);

    CHECK(wasmos_sys_event_loop_poll(&loop, 1) == 0, "the poll handles nothing");
    CHECK(g_trace_count == 0, "no handler saw the foreign message");
    CHECK(g_inbox_count == 1, "it is still queued for its owner");
}

/* Taking in turn holds one message per poll too: the park starts at the
 * endpoint whose turn it is, so a receiver with a backlog cannot keep an added
 * endpoint waiting. */
static void test_single_message_polls_take_in_turn(void) {
    reset();
    wasmos_sys_event_loop_t loop;
    wasmos_sys_event_loop_init(&loop, 1, 900);
    (void)wasmos_sys_event_loop_add_endpoint(&loop, 5);
    wasmos_sys_event_register(&loop, 0x7100, on_handler, (void*)"handler");
    for (int i = 0; i < 3; ++i) {
        inbox_push_to(1, PEER_EP, 0x7100, 0, 0x10 + i);
        inbox_push_to(5, PEER_EP, 0x7100, 0, 0x50 + i);
    }
    for (int i = 0; i < 4; ++i) {
        CHECK(wasmos_sys_event_loop_poll(&loop, 1) == 1, "each poll handles one");
    }
    CHECK(g_trace_count == 4 && g_trace[0].destination != g_trace[1].destination &&
              g_trace[1].destination != g_trace[2].destination &&
              g_trace[2].destination != g_trace[3].destination,
          "alternating between the receiver and the added endpoint");
}

/* A receive that fails on the receiver endpoint itself passes the turn on as
 * a failure on an added endpoint does: the drain goes on with the other
 * endpoints and returns how many it dispatched, as the native loop's does. */
static void test_a_failing_receiver_does_not_end_the_drain(void) {
    reset();
    wasmos_sys_event_loop_t loop;
    wasmos_sys_event_loop_init(&loop, 1, 1);
    (void)wasmos_sys_event_loop_add_endpoint(&loop, 5);
    wasmos_sys_event_register(&loop, 0x7100, on_handler, (void*)"handler");
    g_dead_endpoint = 1;
    inbox_push_to(5, PEER_EP, 0x7100, 0, 0x11);
    inbox_push_to(5, PEER_EP, 0x7100, 0, 0x12);
    CHECK(wasmos_sys_event_loop_drain(&loop, 4) == 2,
          "the added endpoint's messages are taken past a failing receiver");
    CHECK(g_trace_count == 2 && g_trace[1].arg0 == 0x12, "in order");
    CHECK(wasmos_sys_event_loop_drain(&loop, 4) == 0,
          "a failing receiver with nothing elsewhere is an empty drain");
}

/* An added endpoint destroyed while it holds the loop's turn is passed over,
 * as an empty one is: a park whose receive from it fails takes from the loop's
 * other endpoints instead of reporting nothing, so the receiver's queue is
 * still served. */
static void test_a_dead_endpoint_does_not_hold_the_turn(void) {
    reset();
    wasmos_sys_event_loop_t loop;
    wasmos_sys_event_loop_init(&loop, 1, 1);
    (void)wasmos_sys_event_loop_add_endpoint(&loop, 5);
    wasmos_sys_event_register(&loop, 0x7100, on_handler, (void*)"handler");
    inbox_push_to(1, PEER_EP, 0x7100, 0, 0x10);
    CHECK(wasmos_sys_event_loop_poll(&loop, 1) == 1, "the receiver's message passes the turn on");

    g_dead_endpoint = 5;
    inbox_push_to(1, PEER_EP, 0x7100, 0, 0x11);
    inbox_push_to(1, PEER_EP, 0x7100, 0, 0x12);
    CHECK(wasmos_sys_event_loop_poll(&loop, 1) == 1, "the dead endpoint's turn delivers");
    CHECK(wasmos_sys_event_loop_poll(&loop, 1) == 1, "and so does the next poll");
    CHECK(g_trace_count == 3 && g_trace[2].arg0 == 0x12, "the receiver's messages arrive in order");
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

/* Regression: #817 -- intent_send drew its ids with next_request_id++, which
 * overflows a signed int after 2^31 requests (undefined behaviour) and hands
 * out ids of 0 and below, which wasmos_sys_intent_cancel refuses, so such an
 * intent could never be cancelled. Ids stay positive: the id after INT32_MAX
 * is 1, and a counter seeded at 0 or below starts at 1. */
static int intents_in_use(const wasmos_sys_event_loop_t* loop) {
    int n = 0;
    for (int i = 0; i < WASMOS_SYS_INTENT_MAX; ++i) {
        n += loop->intents[i].in_use ? 1 : 0;
    }
    return n;
}

static void test_request_ids_stay_positive(void) {
    wasmos_sys_event_loop_t loop;
    int32_t first = 0;
    int32_t second = 0;
    reset();
    wasmos_sys_event_loop_init(&loop, 1, 0x7FFFFFFF);
    CHECK(wasmos_sys_intent_send(&loop, 9, 1, 0x60, 0, 0, 0, 0, on_intent, 0, &first) == 0 &&
              wasmos_sys_intent_send(&loop, 9, 1, 0x60, 0, 0, 0, 0, on_intent, 0, &second) == 0,
          "two intents are sent across the top of the id range");
    CHECK(first == 0x7FFFFFFF, "the last positive id is used");
    CHECK(second == 1, "and the next one wraps to 1, never to a negative id");
    wasmos_sys_intent_cancel(&loop, second);
    CHECK(intents_in_use(&loop) == 1, "the wrapped id can be cancelled");

    reset();
    wasmos_sys_event_loop_init(&loop, 1, 0);
    CHECK(wasmos_sys_intent_send(&loop, 9, 1, 0x60, 0, 0, 0, 0, on_intent, 0, &first) == 0 &&
              first == 1,
          "a loop seeded at 0 hands out 1 first");
}

/* The kernel's hangup of `dead`: request id 0, from no endpoint (doc 09,
 * "Peer Hangup"), queued on every endpoint. */
static void inbox_push_hangup(int32_t dead) {
    inbox_push_from((int32_t)UINT32_MAX, WASMOS_IPC_HANGUP, 0, dead);
}

/* Regression: #798 -- a hangup settled no intent: an intent whose server ended
 * held its slot for the life of the loop, though its reply could never come,
 * and a loop that lost sixteen servers could send nothing more. The hangup
 * releases every intent addressed to the ended endpoint, leaves the others,
 * never calls on_resolve with the hangup, and still reaches the owner's
 * HANGUP handler (#155). */
static void test_a_hangup_releases_its_servers_intents(void) {
    wasmos_sys_event_loop_t loop;
    reset();
    wasmos_sys_event_loop_init(&loop, 1, 10);
    (void)wasmos_sys_event_register(&loop, WASMOS_IPC_HANGUP, on_handler, (void*)"hangup");
    CHECK(wasmos_sys_intent_send(&loop, PEER_EP, 1, 0x60, 0, 0, 0, 0, on_intent, 0, 0) == 0 &&
              wasmos_sys_intent_send(&loop, PEER_EP, 1, 0x61, 0, 0, 0, 0, on_intent, 0, 0) == 0 &&
              wasmos_sys_intent_send(&loop, 12, 1, 0x62, 0, 0, 0, 0, on_intent, 0, 0) == 0,
          "three requests, two to the server that will end");
    inbox_push_hangup(PEER_EP);
    CHECK(wasmos_sys_event_loop_poll(&loop, 1) == 1, "the hangup is delivered");
    CHECK(intents_in_use(&loop) == 1, "the ended server's intents are released");
    CHECK(!traced("intent"), "no on_resolve runs with a hangup");
    CHECK(traced("hangup"), "the owner's HANGUP handler hears of the end");
}

/* ------------------------------------- doorbells, timers, hooks (doc 33) */

static void on_bell(void* user) {
    wasmos_ipc_message_t empty;
    memset(&empty, 0, sizeof(empty));
    trace(user ? (const char*)user : "bell", &empty);
}

/* Every poll takes every doorbell, also when a message is delivered: a sender
 * keeps the queue non-empty and the doorbell callback still runs each turn
 * (docs/architecture/33-completion-ports.md, "Event-Loop Support"). */
static void test_doorbells_are_taken_on_every_poll(void) {
    wasmos_sys_event_loop_t loop;
    reset();
    wasmos_sys_event_loop_init(&loop, 0x7000, 1);
    wasmos_sys_event_set_default(&loop, on_default, (void*)"default");
    CHECK(wasmos_sys_event_loop_add_doorbell(&loop, DOORBELL_EP, on_bell, (void*)"bell") ==
              WASMOS_ERR_NONE,
          "a doorbell joins the loop");
    CHECK(g_select_added_count == 2 && g_select_added[1] == DOORBELL_EP,
          "and its select set, after the receiver");
    for (int round = 0; round < 4; ++round) {
        inbox_push(0x7001, 0, round);
        inbox_push(0x7001, 0, round);
        g_bell[0]++;
        CHECK(wasmos_sys_event_loop_poll(&loop, 1) == 1, "a message is delivered each turn");
        CHECK(traced("bell") == round + 1, "and the doorbell is answered in the same turn");
    }
    CHECK(g_inbox_count == 4, "the queue never ran dry");
    CHECK(wasmos_sys_event_loop_drain(&loop, 8) == 4, "drain delivers the rest");
    CHECK(traced("bell") == 4, "an unraised doorbell runs nothing");
    CHECK(g_bell_takes == 5, "but is taken once per poll and per drain");
}

/* A doorbell wake is not a timeout: on_timeout runs only when the wait itself
 * returned WASMOS_TIMEOUT. */
static void test_a_doorbell_wake_never_runs_on_timeout(void) {
    wasmos_sys_event_loop_t loop;
    reset();
    wasmos_sys_event_loop_init(&loop, 0x7000, 1);
    loop.poll_timeout_ms = 10;
    loop.on_timeout = on_timeout_trace;
    loop.timeout_user = (void*)"tick";
    (void)wasmos_sys_event_loop_add_doorbell(&loop, DOORBELL_EP, on_bell, (void*)"bell");
    g_ring_on_wait = 1;
    CHECK(wasmos_sys_event_loop_poll(&loop, 1) == 0, "a doorbell wake delivers no message");
    CHECK(traced("bell") == 1, "it runs the doorbell callback");
    CHECK(traced("tick") == 0, "and not on_timeout");
    CHECK(wasmos_sys_event_loop_poll(&loop, 1) == 0, "an elapsed window delivers nothing");
    CHECK(traced("tick") == 1, "and runs on_timeout");
    CHECK(traced("bell") == 1, "and no doorbell callback");
}

/* Timers fire in deadline order across the tick counter's wrap. A park is
 * bounded by the earliest timer, and a wake for a timer does not run
 * on_timeout. A cancelled timer never fires, and a due timer is not waited
 * for. */
static void test_timers_fire_in_deadline_order(void) {
    wasmos_sys_event_loop_t loop;
    wasmos_sys_timer_t late, early, middle, cancelled;
    reset();
    memset(&late, 0, sizeof(late));
    memset(&early, 0, sizeof(early));
    memset(&middle, 0, sizeof(middle));
    memset(&cancelled, 0, sizeof(cancelled));
    wasmos_sys_event_loop_init(&loop, 0x7000, 1);
    loop.poll_timeout_ms = 1000;
    loop.on_timeout = on_timeout_trace;
    loop.timeout_user = (void*)"tick";
    g_ticks = 0xFFFFFFF0u; /* every deadline below wraps */
    CHECK(wasmos_sys_event_loop_add_timer(&loop, &late, 100, on_bell, (void*)"late") == 0 &&
              wasmos_sys_event_loop_add_timer(&loop, &early, 20, on_bell, (void*)"early") == 0 &&
              wasmos_sys_event_loop_add_timer(&loop, &cancelled, 40, on_bell, (void*)"x") == 0 &&
              wasmos_sys_event_loop_add_timer(&loop, &middle, 60, on_bell, (void*)"middle") == 0,
          "four timers armed out of order");
    CHECK(wasmos_sys_event_loop_add_timer(&loop, &late, -1, on_bell, 0) ==
                  WASMOS_ERR_LIBSYS_BAD_ARGS &&
              wasmos_sys_event_loop_add_timer(&loop, &late, 1, 0, 0) == WASMOS_ERR_LIBSYS_BAD_ARGS,
          "a negative deadline or a NULL callback is refused as BAD_ARGS");
    wasmos_sys_event_loop_cancel_timer(&loop, &cancelled);

    CHECK(wasmos_sys_event_loop_poll(&loop, 1) == 0, "the first park ends on a timer");
    CHECK(g_last_wait_timeout_ms == 20, "bounded by the earliest deadline");
    CHECK(wasmos_sys_event_loop_poll(&loop, 1) == 0 && g_last_wait_timeout_ms == 40,
          "then by the next one");
    CHECK(wasmos_sys_event_loop_poll(&loop, 1) == 0 && g_last_wait_timeout_ms == 40,
          "and the last");
    CHECK(g_trace_count == 3 && strcmp(g_trace[0].who, "early") == 0 &&
              strcmp(g_trace[1].who, "middle") == 0 && strcmp(g_trace[2].who, "late") == 0,
          "in deadline order, across the wrap");
    CHECK(traced("x") == 0 && !cancelled.armed, "the cancelled timer never ran");
    CHECK(traced("tick") == 0, "a timer's wake is not the loop's timeout");

    CHECK(wasmos_sys_event_loop_add_timer(&loop, &early, 0, on_bell, (void*)"due") == 0,
          "a timer due now");
    const int parks = g_select_wait_timeout_calls + g_select_wait_calls;
    CHECK(wasmos_sys_event_loop_poll(&loop, 1) == 0 && traced("due") == 1, "runs on the next poll");
    CHECK(g_select_wait_timeout_calls + g_select_wait_calls == parks, "without a park");
    CHECK(wasmos_sys_event_loop_poll(&loop, 1) == 0 && g_last_wait_timeout_ms == 1000 &&
              traced("tick") == 1,
          "with no timer left, poll_timeout_ms bounds the park and on_timeout runs");
}

static void on_hook_hangup(void* user, const wasmos_ipc_message_t* m) {
    trace((const char*)user, m);
}

/* Two hangup hooks and the app's HANGUP handler all see one hangup, hooks
 * first, in the order they were added; a removed hook sees no more. */
static void test_hangup_hooks_and_the_handler_see_one_hangup(void) {
    wasmos_sys_event_loop_t loop;
    wasmos_sys_hangup_hook_t one = {0, on_hook_hangup, (void*)"hook1"};
    wasmos_sys_hangup_hook_t two = {0, on_hook_hangup, (void*)"hook2"};
    wasmos_sys_hangup_hook_t empty = {0, 0, 0};
    reset();
    wasmos_sys_event_loop_init(&loop, 1, 10);
    (void)wasmos_sys_event_register(&loop, WASMOS_IPC_HANGUP, on_handler, (void*)"hangup");
    CHECK(wasmos_sys_event_loop_add_hangup_hook(&loop, &one) == 0 &&
              wasmos_sys_event_loop_add_hangup_hook(&loop, &two) == 0 &&
              wasmos_sys_event_loop_add_hangup_hook(&loop, &one) == 0,
          "two hooks added, one of them twice");
    CHECK(wasmos_sys_event_loop_add_hangup_hook(&loop, &empty) == WASMOS_ERR_LIBSYS_BAD_ARGS,
          "a hook without a callback is refused as BAD_ARGS");
    inbox_push_hangup(PEER_EP);
    CHECK(wasmos_sys_event_loop_poll(&loop, 1) == 1, "the hangup is delivered once");
    CHECK(g_trace_count == 3 && strcmp(g_trace[0].who, "hook1") == 0 &&
              strcmp(g_trace[1].who, "hook2") == 0 && strcmp(g_trace[2].who, "hangup") == 0,
          "to both hooks in order, then to the app's handler");
    wasmos_sys_event_loop_remove_hangup_hook(&loop, &one);
    inbox_push_hangup(PEER_EP);
    (void)wasmos_sys_event_loop_poll(&loop, 1);
    CHECK(traced("hook1") == 1 && traced("hook2") == 2 && traced("hangup") == 2,
          "a removed hook sees no more hangups");
}

/* The wait count a pre-park hook saw, so a case can pin that it ran BEFORE the
 * wait. */
static int g_park_hook_saw_waits;
static void on_park_hook(void* user) {
    g_park_hook_saw_waits = g_wait_recv_calls;
    on_bell(user);
}

/* The timer and hook refusals name the libsys domain, as the native loop's do
 * (test_libsys_event_loop_native.c, test_timer_and_hook_refusals_are_bad_args). */
static void test_timer_and_hook_refusals_are_bad_args(void) {
    wasmos_sys_event_loop_t loop;
    wasmos_sys_timer_t timer;
    wasmos_sys_hangup_hook_t hangup = {0, 0, 0};
    wasmos_sys_park_hook_t park = {0, 0, 0};
    memset(&timer, 0, sizeof(timer));
    reset();
    wasmos_sys_event_loop_init(&loop, 0x7000, 1);
    CHECK(wasmos_sys_event_loop_add_timer(NULL, &timer, 1, on_bell, NULL) ==
                  WASMOS_ERR_LIBSYS_BAD_ARGS &&
              wasmos_sys_event_loop_add_timer(&loop, NULL, 1, on_bell, NULL) ==
                  WASMOS_ERR_LIBSYS_BAD_ARGS &&
              wasmos_sys_event_loop_add_timer(&loop, &timer, 1, NULL, NULL) ==
                  WASMOS_ERR_LIBSYS_BAD_ARGS &&
              wasmos_sys_event_loop_add_timer(&loop, &timer, -1, on_bell, NULL) ==
                  WASMOS_ERR_LIBSYS_BAD_ARGS,
          "a timer refusal is BAD_ARGS");
    CHECK(wasmos_sys_event_loop_add_hangup_hook(&loop, &hangup) == WASMOS_ERR_LIBSYS_BAD_ARGS &&
              wasmos_sys_event_loop_add_hangup_hook(NULL, &hangup) == WASMOS_ERR_LIBSYS_BAD_ARGS,
          "a hangup hook refusal is BAD_ARGS");
    CHECK(wasmos_sys_event_loop_add_park_hook(&loop, &park) == WASMOS_ERR_LIBSYS_BAD_ARGS &&
              wasmos_sys_event_loop_add_park_hook(NULL, &park) == WASMOS_ERR_LIBSYS_BAD_ARGS,
          "a park hook refusal is BAD_ARGS");
}

/* Pre-park hooks run immediately before every park, in the order they were
 * added, and not on a poll that does not park or on a drain. */
static void test_park_hooks_run_before_every_park(void) {
    wasmos_sys_event_loop_t loop;
    wasmos_sys_park_hook_t first = {0, on_park_hook, (void*)"park1"};
    wasmos_sys_park_hook_t second = {0, on_bell, (void*)"park2"};
    wasmos_sys_timer_t due;
    memset(&due, 0, sizeof(due));
    reset();
    wasmos_sys_event_loop_init(&loop, 0x7000, 1);
    CHECK(wasmos_sys_event_loop_add_park_hook(&loop, &first) == 0 &&
              wasmos_sys_event_loop_add_park_hook(&loop, &second) == 0,
          "two pre-park hooks");
    for (int round = 1; round <= 3; ++round) {
        (void)wasmos_sys_event_loop_poll(&loop, 1);
        CHECK(traced("park1") == round && traced("park2") == round, "each runs before each park");
        CHECK(g_park_hook_saw_waits == round - 1, "before the wait, not after it");
    }
    CHECK(strcmp(g_trace[0].who, "park1") == 0 && strcmp(g_trace[1].who, "park2") == 0,
          "in the order they were added");
    (void)wasmos_sys_event_loop_add_timer(&loop, &due, 0, on_bell, (void*)"due");
    (void)wasmos_sys_event_loop_poll(&loop, 1);
    (void)wasmos_sys_event_loop_drain(&loop, 1);
    CHECK(traced("due") == 1 && traced("park1") == 3, "a poll that does not park runs no hook");
    wasmos_sys_event_loop_remove_park_hook(&loop, &second);
    (void)wasmos_sys_event_loop_poll(&loop, 1);
    CHECK(traced("park1") == 4 && traced("park2") == 3, "a removed hook no longer runs");
}

/* A pre-park hook that arms a timer, once: the loop and the timer it arms, and
 * the deadline in milliseconds. The cases arm 40 ms, a whole number of ticks
 * at WASMOS_SCHED_TICK_HZ (250), so the park's bound is exactly 40. */
static wasmos_sys_event_loop_t* g_arming_loop;
static wasmos_sys_timer_t g_armed_timer;
static int32_t g_arm_ms;
static void on_park_arm_timer(void* user) {
    on_bell(user);
    if (!g_armed_timer.armed && g_arm_ms >= 0) {
        (void)wasmos_sys_event_loop_add_timer(
            g_arming_loop, &g_armed_timer, g_arm_ms, on_bell, (void*)"armed");
        g_arm_ms = -1;
    }
}

/* Regression: #1108 -- the park's bound was computed before the pre-park hooks
 * ran, so a timer a hook armed did not bound the park it ran for: with no
 * poll_timeout_ms the park was unbounded. A timer a hook arms bounds that park
 * (and beats a later poll_timeout_ms, without running on_timeout); one that is
 * already due means the poll does not park at all. */
static void test_a_timer_a_park_hook_arms_bounds_the_park(void) {
    wasmos_sys_event_loop_t loop;
    wasmos_sys_park_hook_t arm = {0, on_park_arm_timer, (void*)"hook"};
    reset();
    memset(&g_armed_timer, 0, sizeof(g_armed_timer));
    wasmos_sys_event_loop_init(&loop, 0x7000, 1);
    g_arming_loop = &loop;
    g_arm_ms = 40;
    CHECK(wasmos_sys_event_loop_add_park_hook(&loop, &arm) == 0, "a hook that arms a timer");
    (void)wasmos_sys_event_loop_poll(&loop, 1);
    CHECK(traced("hook") == 1, "the hook ran for the park");
    CHECK(g_select_wait_calls == 0 && g_select_wait_timeout_calls == 1 &&
              g_last_wait_timeout_ms == 40,
          "the park is bounded by the timer the hook armed, not unbounded");
    CHECK(traced("armed") == 1, "and the timer runs after that park");

    reset();
    memset(&g_armed_timer, 0, sizeof(g_armed_timer));
    wasmos_sys_event_loop_init(&loop, 0x7000, 1);
    loop.poll_timeout_ms = 1000;
    loop.on_timeout = on_timeout_trace;
    loop.timeout_user = (void*)"tick";
    g_arming_loop = &loop;
    g_arm_ms = 40;
    arm.next = 0;
    CHECK(wasmos_sys_event_loop_add_park_hook(&loop, &arm) == 0, "the hook on a timed loop");
    (void)wasmos_sys_event_loop_poll(&loop, 1);
    CHECK(g_last_wait_timeout_ms == 40, "the hook's timer beats poll_timeout_ms");
    CHECK(traced("armed") == 1 && traced("tick") == 0, "its wake is not the loop's timeout");

    reset();
    memset(&g_armed_timer, 0, sizeof(g_armed_timer));
    wasmos_sys_event_loop_init(&loop, 0x7000, 1);
    g_arming_loop = &loop;
    g_arm_ms = 0;
    arm.next = 0;
    CHECK(wasmos_sys_event_loop_add_park_hook(&loop, &arm) == 0, "a hook that arms a due timer");
    (void)wasmos_sys_event_loop_poll(&loop, 1);
    CHECK(g_select_wait_calls == 0 && g_select_wait_timeout_calls == 0 && g_wait_recv_calls == 0,
          "a timer due after the hooks means no park");
    CHECK(traced("armed") == 1, "and it runs on that poll");
}

/* Regression: #1109 -- add_endpoint took an endpoint already registered as a
 * doorbell, which then entered the message rotation and took one of the
 * loop's endpoint slots. It is refused, as the native and AS loops refuse it,
 * and the loop is left as it was. */
static void test_add_endpoint_refuses_a_doorbell(void) {
    wasmos_sys_event_loop_t loop;
    reset();
    wasmos_sys_event_loop_init(&loop, 0x7000, 1);
    CHECK(wasmos_sys_event_loop_add_doorbell(&loop, DOORBELL_EP, on_bell, 0) == 0,
          "fixture: a doorbell");
    CHECK(wasmos_sys_event_loop_add_endpoint(&loop, DOORBELL_EP) == WASMOS_INVAL,
          "the doorbell as an endpoint is refused");
    CHECK(loop.extra_count == 0, "and takes no endpoint slot");
}

/* add_doorbell refuses what add_endpoint refuses, and a third doorbell. */
static void test_add_doorbell_refusals(void) {
    wasmos_sys_event_loop_t loop;
    reset();
    wasmos_sys_event_loop_init(&loop, 0x7000, 1);
    CHECK(wasmos_sys_event_loop_add_endpoint(&loop, 0x7001) == 0, "fixture: an added endpoint");
    CHECK(wasmos_sys_event_loop_add_doorbell(0, DOORBELL_EP, on_bell, 0) == WASMOS_INVAL,
          "a NULL loop");
    CHECK(wasmos_sys_event_loop_add_doorbell(&loop, DOORBELL_EP, 0, 0) == WASMOS_INVAL,
          "a NULL callback");
    CHECK(wasmos_sys_event_loop_add_doorbell(&loop, -1, on_bell, 0) == WASMOS_INVAL,
          "a negative endpoint");
    CHECK(wasmos_sys_event_loop_add_doorbell(&loop, 0x7000, on_bell, 0) == WASMOS_INVAL,
          "the receiver endpoint");
    CHECK(wasmos_sys_event_loop_add_doorbell(&loop, 0x7001, on_bell, 0) == WASMOS_INVAL,
          "an added endpoint");
    CHECK(wasmos_sys_event_loop_add_doorbell(&loop, DOORBELL_EP, on_bell, 0) == 0 &&
              wasmos_sys_event_loop_add_doorbell(&loop, DOORBELL_EP + 1, on_bell, 0) == 0,
          "two doorbells");
    CHECK(wasmos_sys_event_loop_add_doorbell(&loop, DOORBELL_EP, on_bell, 0) == WASMOS_INVAL,
          "a repeat");
    CHECK(wasmos_sys_event_loop_add_doorbell(&loop, 50, on_bell, 0) == WASMOS_FULL, "a third");
    g_select_create_result = 0;
    wasmos_sys_event_loop_init(&loop, 0x7000, 1);
    CHECK(wasmos_sys_event_loop_add_doorbell(&loop, DOORBELL_EP, on_bell, 0) == WASMOS_NOENT,
          "a loop without a select set");
}

static int g_random_done;
static int32_t g_random_status;
static void on_random_done(void* user, int32_t status) {
    (void)user;
    g_random_done++;
    g_random_status = status;
}

/* Regression: #798 -- the entropy helpers' outstanding chunk waited forever on
 * a provider that ended: the provider's hangup finishes the request with
 * WASMOS_PEER_GONE, releasing its transfer buffer, rather than leaving
 * on_complete never to run. */
static void test_a_providers_hangup_finishes_a_random_request(void) {
    wasmos_sys_event_loop_t loop;
    wasmos_sys_random_request_t request;
    uint32_t value = 0;
    reset();
    g_xfer_size = 64;
    g_xfer_acquire_result = 3;
    g_xfer_borrow_result = 1;
    g_random_done = 0;
    g_random_status = 0;
    wasmos_sys_event_loop_init(&loop, 1, 10);
    CHECK(wasmos_sys_random_int_async(&loop, PEER_EP, &value, &request, on_random_done, 0) == 0,
          "the request is on the wire");
    inbox_push_hangup(PEER_EP);
    (void)wasmos_sys_event_loop_poll(&loop, 1);
    CHECK(g_random_done == 1, "on_complete runs once the provider has ended");
    CHECK(g_random_status == WASMOS_PEER_GONE, "with WASMOS_PEER_GONE");
    CHECK(g_xfer_releases == 1, "and the transfer buffer is released");
    CHECK(intents_in_use(&loop) == 0, "no intent is left behind");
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
        {"L11 a NULL loop poll is refused", test_a_null_loop_poll_is_refused},
        {"L12 no timeout parks untimed", test_a_loop_without_a_timeout_parks_untimed},
        {"L13 a timeout bounds the park", test_a_timeout_bounds_the_park},
        {"L14 an elapsed window runs on_timeout", test_an_elapsed_window_runs_the_timeout_handler},
        {"L15 a message beats the timeout", test_a_message_during_the_window_beats_the_timeout},
        {"L16 a timeout with no handler is inert", test_a_timeout_without_a_handler_is_inert},
        {"L17 a health probe is answered by the loop", test_a_health_probe_is_answered_by_the_loop},
        {"L22 added endpoints join the select set and are drained",
         test_added_endpoints_join_the_select_set_and_are_drained},
        {"L23 endpoints are taken from in turn", test_endpoints_are_taken_from_in_turn},
        {"L33 a parked poll is one host call", test_a_parked_poll_is_one_host_call},
        {"L34 a foreign endpoint in the set is left queued",
         test_a_foreign_endpoint_in_the_set_is_left_queued},
        {"L35 single-message polls take in turn", test_single_message_polls_take_in_turn},
        {"L36 a dead endpoint does not hold the turn", test_a_dead_endpoint_does_not_hold_the_turn},
        {"L49 a failing receiver does not end the drain",
         test_a_failing_receiver_does_not_end_the_drain},
        {"L24 a reply on an added endpoint resolves its intent",
         test_a_reply_on_an_added_endpoint_resolves_its_intent},
        {"L25 a probe on an added endpoint is answered from it",
         test_a_probe_on_an_added_endpoint_is_answered_from_it},
        {"L26 add_endpoint refusals", test_add_endpoint_refusals},
        {"L37 request ids stay positive", test_request_ids_stay_positive},
        {"L38 a hangup releases its server's intents", test_a_hangup_releases_its_servers_intents},
        {"L39 a provider's hangup finishes a random request",
         test_a_providers_hangup_finishes_a_random_request},
        {"L40 doorbells are taken on every poll", test_doorbells_are_taken_on_every_poll},
        {"L41 a doorbell wake never runs on_timeout", test_a_doorbell_wake_never_runs_on_timeout},
        {"L42 timers fire in deadline order", test_timers_fire_in_deadline_order},
        {"L43 hangup hooks and the handler see one hangup",
         test_hangup_hooks_and_the_handler_see_one_hangup},
        {"L44 pre-park hooks run before every park", test_park_hooks_run_before_every_park},
        {"L48 timer and hook refusals are BAD_ARGS", test_timer_and_hook_refusals_are_bad_args},
        {"L45 add_doorbell refusals", test_add_doorbell_refusals},
        {"L46 a timer a park hook arms bounds the park",
         test_a_timer_a_park_hook_arms_bounds_the_park},
        {"L47 add_endpoint refuses a doorbell", test_add_endpoint_refuses_a_doorbell},
        {"L27 recv_matching names a failed receive", test_recv_matching_names_a_failed_receive},
        {"L28 await_reply names each failure", test_await_reply_names_each_failure},
        {"L29 spawn_sync reports the PM code", test_spawn_sync_reports_the_pm_code},
        {"L30 svc_lookup_retry names an unresolved name",
         test_svc_lookup_retry_names_an_unresolved_name},
        {"L31 buffer helpers pass the refusal on", test_buffer_helpers_pass_the_refusal_on},
        {"L32 fs_read_path reports the FS code", test_fs_read_path_reports_the_fs_code},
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
        wasmos_test_case_begin(tests[order[i]].name);
        tests[order[i]].fn();
        wasmos_test_case_end();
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
