/* test_ipc.c — host tests for the REAL kernel IPC layer (src/kernel/ipc.c).
 *
 * ipc.c is linked against the real poll.c, sched_event.c, idtable.c and list
 * implementations, so the block/wake handoff under test is the kernel's own.
 * This file stubs only what those reach outside themselves: the timer, the
 * thread table, the two scheduler entry points, and malloc. The spinlock, slab
 * and kpanic stubs live in their own tests/unit/stubs_*.c.
 *
 * MODELLING NOTE (blocking). In the kernel, process_yield(PROCESS_RUN_BLOCKED)
 * does not return until a waker resumes the thread, so everything after it in
 * sched_event_wait runs post-wake. A host stub cannot suspend, so process_yield
 * returns immediately and the caller sees a "spurious wake" — which is exactly
 * the contract ipc_recv_blocking_for / ipc_select_wait document (return
 * IPC_EMPTY, caller retries). To test the delivered-while-blocked path, a test
 * installs a yield hook: it runs at the point where the thread is parked in the
 * wait list with no IPC lock held, which is precisely where a real waker on
 * another CPU would run. So the wake really goes through sched_event_wake_one
 * and the real wait-list handoff, not a fabricated one.
 *
 * Timeout behaviour is not re-tested here: sched_event.c owns the deadline
 * machinery and test_sched_event.c covers it. This file asserts only that IPC
 * hands the timeout through and that the untimed paths behave.
 */

#include <stdio.h>

#include "test_shuffle.h"
#include <stdlib.h>
#include <string.h>

#include "ipc.h"
#include "poll.h"
#include "sched.h"
#include "sched_event.h"
#include "thread.h"

/* poll.c allocates its watcher nodes, and kmem/list_alloc grow the endpoint
 * table, through malloc. Defining it here routes both through a switch so the
 * allocation-failure paths -- otherwise unreachable -- can be driven. free is
 * deliberately NOT defined: aligned_alloc memory is freeable by the host free,
 * so the substitution stays one-sided and minimal. */
static int g_malloc_fail;

void* malloc(size_t n) {
    if (g_malloc_fail) {
        return 0;
    }
    return aligned_alloc(16u, (n + 15u) & ~(size_t)15u);
}

/* Every kernel allocation of the suite asks the slab first (kmem_alloc through
 * kalloc_small), so this count of slab requests says whether a call allocated.
 * It refuses nothing. */
static int g_slab_requests;
int stubs_slab_refuse(size_t size);
int stubs_slab_refuse(size_t size) {
    (void)size;
    ++g_slab_requests;
    return 0;
}

static int g_failures;
static int g_checks;

/* Record one assertion. A failed condition is counted and printed with its
 * source line, and the case CONTINUES -- so one case can report several
 * failures, and every assertion after a failure still runs. The counters are
 * file-global and cumulative; main's exit status is the only pass/fail signal a
 * caller sees. */
#define CHECK(cond, msg)                                                                           \
    do {                                                                                           \
        g_checks++;                                                                                \
        if (!(cond)) {                                                                             \
            g_failures++;                                                                          \
            printf("  [FAIL] %s (%s:%d)\n", (msg), __FILE__, __LINE__);                            \
        }                                                                                          \
    } while (0)

/* ------------------------------------------------------------------ stubs */

/* The fixture's stand-in for the kernel's thread table and per-CPU state.
 * g_current_tid names the pool thread the next IPC call acts as; g_now is the
 * tick clock timer_ticks reports; g_yield_calls and g_wake_calls count stub
 * entries since the last reset_threads, which is how a case asserts that a path
 * did or did not block and woke exactly one thread. */
#define POOL_MAX 8
static thread_t g_pool[POOL_MAX];
static uint32_t g_current_tid;
static uint64_t g_now;
static int g_yield_calls;
static int g_wake_calls;

static thread_t* g_last_woken;

/* Runs inside process_yield, i.e. with the caller parked in the wait list and
 * no IPC lock held — where a waker on another CPU would run. Fires once. */
static void (*g_yield_hook)(void);

/* When set, process_yield leaves the caller parked instead of modelling the
 * spurious wake. That is the state a real blocked thread is in between the
 * yield and its waker, and it is the only way a single host thread can build up
 * several simultaneous waiters on one endpoint. */
static int g_park;

/* The tick clock is a fixture variable: it advances only where a case assigns
 * g_now, never on its own, so a deadline expires exactly where a case says it
 * does. The kernel counts timer interrupts instead, and scales milliseconds by
 * the configured tick rate (rounding up); here one tick is one millisecond, so
 * a timeout in ms and a deadline in ticks compare directly. */
uint64_t timer_ticks(void) {
    return g_now;
}

uint64_t timer_ms_to_ticks(uint32_t ms) {
    return (uint64_t)ms;
}

/* Index the fake table, as the kernel does, bounded by POOL_MAX. Returning 0
 * past the pool ends sched_timeout_check's scan there, as the kernel's ends at
 * the table's current size. Like the kernel's, this hands back the slot
 * whatever state it is in. */
thread_t* thread_table_at(uint32_t index) {
    return (index < POOL_MAX) ? &g_pool[index] : 0;
}

/* Resolve a tid by scanning the pool. The kernel takes the thread-table lock and
 * skips THREAD_STATE_UNUSED slots; this stub is unlocked -- the file is
 * single-threaded -- and matches on tid alone, so a slot the kernel would treat
 * as free is still reachable here. reset_threads numbers the pool 1..POOL_MAX,
 * so no entry answers to tid 0. */
thread_t* thread_get(uint32_t tid) {
    for (uint32_t i = 0; i < POOL_MAX; ++i) {
        if (g_pool[i].tid == tid) {
            return &g_pool[i];
        }
    }
    return 0;
}

/* The kernel reads the executing CPU's current thread; the fixture's "current
 * CPU" is g_current_tid, which a case (or park_recv) sets to choose which pool
 * thread acts. */
uint32_t thread_current_tid(void) {
    return g_current_tid;
}

/* Unconditional write. The kernel validates the edge against the thread state
 * machine under the table lock and silently drops an illegal one -- notably any
 * attempt to leave ZOMBIE -- so a transition the real kernel would refuse takes
 * effect here. Unknown tids are ignored, as in the kernel. */
void thread_set_state(uint32_t tid, thread_state_t state, thread_block_reason_t reason) {
    thread_t* t = thread_get(tid);
    if (t) {
        t->state = state;
        t->block_reason = reason;
    }
}

/* Count the wake, record its target in g_last_woken, and mark the thread READY.
 * The kernel's version claims the wake against the thread's completion path,
 * drops it unless the thread is genuinely BLOCKED, enqueues it on a run queue
 * and may request a preemption. None of that is modelled, so a stale or
 * duplicate wake the real scheduler would discard is still counted here -- the
 * cases therefore assert on the count and the order, not on runnability. */
void sched_wake_thread(thread_t* t) {
    g_wake_calls++;
    g_last_woken = t;
    if (t) {
        t->state = THREAD_STATE_READY;
    }
}

/* Returns immediately, because a host stub cannot suspend its caller; see the
 * MODELLING NOTE at the top of the file for what that does and does not change.
 * An installed g_yield_hook fires at most once, before the unlink, so a case
 * arms it again for each blocking call it wants a waker for. */
void process_yield(process_run_result_t result) {
    (void)result;
    g_yield_calls++;
    thread_t* self = thread_get(g_current_tid);
    if (g_yield_hook) {
        void (*hook)(void) = g_yield_hook;
        g_yield_hook = 0; /* once */
        hook();
    }
    if (g_park) {
        return; /* stay in the wait list; see g_park */
    }
    /* With no waker, model the spurious wake: every real resume path (waker,
     * timeout, abort) unlinks the thread before it runs again, so leaving the
     * node linked here would corrupt the next block. */
    if (self) {
        sched_event_t* ev = self->wait_event;
        if (ev) {
            ksync_spinlock_lock(&ev->lock);
            if (self->wait_event == ev) {
                list_head_del(&self->event_node);
                self->wait_event = 0;
            }
            ksync_spinlock_unlock(&ev->lock);
        }
        self->state = THREAD_STATE_RUNNING;
    }
}

/* --------------------------------------------------------------- fixtures */

/* Context ids. IPC_CONTEXT_KERNEL (0) is privileged, so every ordinary actor
 * needs a non-zero one. */
#define CTX_A 11u
#define CTX_B 22u

static uint32_t g_next_ctx = 100u;

/* A fresh owner context per test: ipc_init cannot be called twice (it re-inits
 * the endpoint list and leaks the old backing store), so tests isolate
 * themselves by owner and release what they created. */
static uint32_t fresh_ctx(void) {
    return g_next_ctx++;
}

/* Re-arm the whole thread fixture: a pool of RUNNING threads with tids
 * 1..POOL_MAX and self-linked list nodes, the tick clock, both counters, the
 * yield hook, the park switch and the allocation-failure switch. It touches no
 * IPC state -- ipc_init runs once in main, and endpoints, select sets and their
 * per-context quotas survive it, which is why a case works under a fresh_ctx()
 * and releases what it created. */
static void reset_threads(void) {
    memset(g_pool, 0, sizeof(g_pool));
    for (uint32_t i = 0; i < POOL_MAX; ++i) {
        g_pool[i].tid = i + 1u;
        g_pool[i].state = THREAD_STATE_RUNNING;
        list_head_init(&g_pool[i].event_node);
        list_head_init(&g_pool[i].sched_node);
    }
    g_current_tid = 1;
    g_now = 100;
    g_yield_calls = 0;
    g_wake_calls = 0;
    g_yield_hook = 0;
    g_last_woken = 0;
    g_park = 0;
    g_malloc_fail = 0;
}

/* Park `t` in `ep`'s wait list through the real blocking path and leave it
 * there. Returns with the thread genuinely linked into ep->event.wait_list by
 * sched_event_wait, so a later send/abort exercises the real handoff. */
static void park_recv(uint32_t ctx, uint32_t ep, thread_t* t) {
    ipc_message_t scratch;
    uint32_t saved = g_current_tid;
    g_current_tid = t->tid;
    g_park = 1;
    (void)ipc_recv_blocking_for(ctx, ep, &scratch);
    g_park = 0;
    t->state = THREAD_STATE_BLOCKED; /* the scheduler would leave it blocked */
    g_current_tid = saved;
}

/* How many of the `n` threads are still parked: holding an event and linked into
 * its wait list. The endpoint argument is unused -- parking is observed from the
 * thread side, which is where a botched handoff shows up. */
static int waiters_on(uint32_t ep_unused, thread_t** ts, int n) {
    (void)ep_unused;
    int parked = 0;
    for (int i = 0; i < n; ++i) {
        if (ts[i]->wait_event && !list_head_empty(&ts[i]->event_node)) {
            parked++;
        }
    }
    return parked;
}

static thread_t* self_thread(void) {
    return thread_get(g_current_tid);
}

/* Build a message whose every payload field is derived from `a0`, so a case can
 * tell the right message from a misdelivered or half-copied one: arg1..arg3
 * follow a0 and request_id is a0 folded with a constant. destination is poisoned
 * rather than left clear, which separates "send stamped it" from "it already
 * held the target id". */
static ipc_message_t msg_of(uint32_t source, uint32_t type, uint32_t a0) {
    ipc_message_t m;
    memset(&m, 0, sizeof(m));
    m.type = type;
    m.source = source;
    m.destination = 0xDEADBEEFu; /* must be overwritten by send */
    m.request_id = a0 ^ 0x5A5Au;
    m.arg0 = a0;
    m.arg1 = a0 + 1u;
    m.arg2 = a0 + 2u;
    m.arg3 = a0 + 3u;
    return m;
}

/* The endpoint's queued-message count, or 0xFFFFFFFF when the query itself
 * fails. That is a sentinel and not a count, so a case comparing against a
 * number never mistakes a rejected query for an answer. */
static uint32_t count_of(uint32_t ep) {
    uint32_t n = 0xFFFFFFFFu;
    if (ipc_endpoint_count(ep, &n) != IPC_OK) {
        return 0xFFFFFFFFu;
    }
    return n;
}

/* Send as the kernel, which skips the source-ownership check. */
static int ksend(uint32_t ep, uint32_t a0) {
    ipc_message_t m = msg_of(IPC_ENDPOINT_NONE, 7u, a0);
    return ipc_send(ep, &m);
}

/* --------------------------------------------------- endpoint lifecycle */

static void test_create_assigns_distinct_ids(void) {
    uint32_t ctx = fresh_ctx();
    uint32_t a = 0, b = 0, c = 0;
    CHECK(ipc_endpoint_create(ctx, &a) == IPC_OK, "create succeeds");
    CHECK(ipc_endpoint_create(ctx, &b) == IPC_OK, "create succeeds");
    CHECK(ipc_notification_create(ctx, &c) == IPC_OK, "notification create succeeds");
    CHECK(a != 0 && b != 0 && c != 0, "no endpoint is id 0");
    CHECK(a != IPC_ENDPOINT_NONE && b != IPC_ENDPOINT_NONE && c != IPC_ENDPOINT_NONE,
          "no endpoint is the reserved NONE id");
    CHECK(a != b && b != c && a != c, "ids are distinct");
    CHECK(a < b && b < c, "ids are handed out monotonically");
    CHECK(count_of(a) == 0, "a fresh endpoint is empty");

    uint32_t owner = 0;
    CHECK(ipc_endpoint_owner(a, &owner) == IPC_OK && owner == ctx, "owner is the creating context");
    CHECK(ipc_endpoint_owner(c, &owner) == IPC_OK && owner == ctx,
          "notification owner is the creating context");

    ipc_endpoints_release_owner(ctx);
}

static void test_create_rejects_a_null_out_param(void) {
    CHECK(ipc_endpoint_create(CTX_A, 0) == IPC_ERR_INVALID, "create(NULL) is INVALID");
    CHECK(ipc_notification_create(CTX_A, 0) == IPC_ERR_INVALID,
          "notification_create(NULL) is INVALID");
}

static void test_reserved_and_unknown_ids_are_invalid(void) {
    uint32_t out = 0;
    ipc_message_t m;
    memset(&m, 0, sizeof(m));

    CHECK(ipc_endpoint_owner(0, &out) == IPC_ERR_NOENT, "endpoint id 0 is not a handle");
    CHECK(ipc_endpoint_owner(IPC_ENDPOINT_NONE, &out) == IPC_ERR_NOENT,
          "the NONE sentinel is not a handle");
    CHECK(ipc_endpoint_owner(0x7FFFFFFFu, &out) == IPC_ERR_NOENT, "an unknown id is INVALID");
    CHECK(ipc_endpoint_count(0x7FFFFFFFu, &out) == IPC_ERR_NOENT, "count of an unknown id");
    CHECK(ipc_send(0x7FFFFFFFu, &m) == IPC_ERR_NOENT, "send to an unknown id");
    CHECK(ipc_recv(0x7FFFFFFFu, &m) == IPC_ERR_NOENT, "recv from an unknown id");
    CHECK(ipc_notify(0x7FFFFFFFu) == IPC_ERR_NOENT, "notify to an unknown id");
    CHECK(ipc_wait(0x7FFFFFFFu) == IPC_ERR_NOENT, "wait on an unknown id");
}

static void test_query_rejects_null_out_params(void) {
    uint32_t ctx = fresh_ctx();
    uint32_t ep = 0;
    (void)ipc_endpoint_create(ctx, &ep);
    /* Both take ep->lock before the NULL check, so this also pins that the
     * lock is released on the rejection path — a leaked lock would deadlock
     * the very next lookup below. */
    CHECK(ipc_endpoint_owner(ep, 0) == IPC_ERR_INVALID, "owner(NULL) is INVALID");
    CHECK(ipc_endpoint_count(ep, 0) == IPC_ERR_INVALID, "count(NULL) is INVALID");
    CHECK(count_of(ep) == 0, "the endpoint is still usable after a rejected query");
    ipc_endpoints_release_owner(ctx);
}

/* ------------------------------------------------------- queue semantics */

static void test_queue_is_fifo_across_ring_wrap(void) {
    uint32_t ctx = fresh_ctx();
    uint32_t ep = 0;
    (void)ipc_endpoint_create(ctx, &ep);

    /* Deliberately not a multiple of the depth: the head/tail modulo must be
     * exercised at an offset, not just from index 0. */
    uint32_t next_send = 0;
    uint32_t next_recv = 0;
    int order_ok = 1;
    int payload_ok = 1;
    for (int round = 0; round < 7; ++round) {
        for (int i = 0; i < 5; ++i) {
            if (ksend(ep, next_send) != IPC_OK) {
                order_ok = 0;
            }
            next_send++;
        }
        for (int i = 0; i < 3; ++i) {
            ipc_message_t got;
            memset(&got, 0, sizeof(got));
            if (ipc_recv(ep, &got) != IPC_OK) {
                order_ok = 0;
                continue;
            }
            if (got.arg0 != next_recv) {
                order_ok = 0;
            }
            if (got.arg1 != next_recv + 1u || got.arg2 != next_recv + 2u ||
                got.arg3 != next_recv + 3u || got.request_id != (next_recv ^ 0x5A5Au) ||
                got.type != 7u) {
                payload_ok = 0;
            }
            next_recv++;
        }
    }
    CHECK(order_ok, "every send lands and comes back in FIFO order across the wrap");
    CHECK(payload_ok, "the whole message body survives the queue");
    CHECK(count_of(ep) == next_send - next_recv, "count tracks the outstanding messages");

    /* Drain and confirm the tail of the sequence is still in order. */
    int drain_ok = 1;
    while (next_recv < next_send) {
        ipc_message_t got;
        memset(&got, 0, sizeof(got));
        if (ipc_recv(ep, &got) != IPC_OK || got.arg0 != next_recv) {
            drain_ok = 0;
            break;
        }
        next_recv++;
    }
    CHECK(drain_ok, "the drain stays in FIFO order");
    CHECK(count_of(ep) == 0, "a fully drained endpoint reports zero");
    CHECK(ipc_recv(ep, &(ipc_message_t){0}) == IPC_EMPTY, "recv on an empty endpoint is EMPTY");

    ipc_endpoints_release_owner(ctx);
}

static void test_queue_full_is_reported_and_recovers(void) {
    uint32_t ctx = fresh_ctx();
    uint32_t ep = 0;
    (void)ipc_endpoint_create(ctx, &ep);

    int fill_ok = 1;
    for (uint32_t i = 0; i < IPC_QUEUE_DEPTH; ++i) {
        if (ksend(ep, i) != IPC_OK) {
            fill_ok = 0;
        }
    }
    CHECK(fill_ok, "the queue accepts exactly IPC_QUEUE_DEPTH messages");
    CHECK(count_of(ep) == IPC_QUEUE_DEPTH, "a full queue reports the full depth");
    CHECK(ksend(ep, 999u) == IPC_ERR_FULL, "the overflowing send is refused with FULL");
    CHECK(count_of(ep) == IPC_QUEUE_DEPTH, "a refused send does not change the count");

    ipc_message_t got;
    CHECK(ipc_recv(ep, &got) == IPC_OK && got.arg0 == 0, "the head is still the first message");
    CHECK(ksend(ep, 999u) == IPC_OK, "freeing a slot re-opens the queue");

    /* The refused message must not have displaced anything: the remaining
     * sequence is 1..DEPTH-1 followed by the one accepted after the drain. */
    int seq_ok = 1;
    for (uint32_t i = 1; i < IPC_QUEUE_DEPTH; ++i) {
        ipc_message_t m;
        if (ipc_recv(ep, &m) != IPC_OK || m.arg0 != i) {
            seq_ok = 0;
        }
    }
    ipc_message_t last;
    if (ipc_recv(ep, &last) != IPC_OK || last.arg0 != 999u) {
        seq_ok = 0;
    }
    CHECK(seq_ok, "a FULL rejection leaves the queued sequence untouched");

    ipc_endpoints_release_owner(ctx);
}

static void test_send_stamps_the_destination(void) {
    uint32_t ctx = fresh_ctx();
    uint32_t ep = 0;
    (void)ipc_endpoint_create(ctx, &ep);
    ipc_message_t m = msg_of(IPC_ENDPOINT_NONE, 1u, 5u);
    CHECK(m.destination != ep, "the caller's destination field starts wrong");
    CHECK(ipc_send(ep, &m) == IPC_OK, "send succeeds");
    ipc_message_t got;
    memset(&got, 0, sizeof(got));
    CHECK(ipc_recv(ep, &got) == IPC_OK, "recv succeeds");
    CHECK(got.destination == ep, "send overwrites destination with the target endpoint");
    CHECK(m.destination != ep, "send does not write through the caller's const message");
    ipc_endpoints_release_owner(ctx);
}

static void test_send_and_recv_reject_null_payloads(void) {
    uint32_t ctx = fresh_ctx();
    uint32_t ep = 0;
    (void)ipc_endpoint_create(ctx, &ep);
    CHECK(ipc_send(ep, 0) == IPC_ERR_INVALID, "send(NULL) is INVALID");
    CHECK(ksend(ep, 42u) == IPC_OK, "a message is queued");
    CHECK(ipc_recv(ep, 0) == IPC_ERR_INVALID, "recv(NULL) is INVALID");
    CHECK(count_of(ep) == 1, "a rejected recv does not consume the message");
    ipc_message_t got;
    CHECK(ipc_recv(ep, &got) == IPC_OK && got.arg0 == 42u, "the message is still deliverable");
    ipc_endpoints_release_owner(ctx);
}

/* ----------------------------------------------------------- permissions */

static void test_send_requires_a_source_the_sender_owns(void) {
    uint32_t ep_a = 0, ep_b = 0, target = 0;
    (void)ipc_endpoint_create(CTX_A, &ep_a);
    (void)ipc_endpoint_create(CTX_B, &ep_b);
    (void)ipc_endpoint_create(CTX_B, &target);

    ipc_message_t m = msg_of(ep_a, 1u, 1u);
    CHECK(ipc_send_from(CTX_A, target, &m) == IPC_OK, "a sender may send with its own source");

    m.source = ep_b;
    CHECK(ipc_send_from(CTX_A, target, &m) == IPC_ERR_PERM,
          "a sender may not forge another context's source");

    m.source = IPC_ENDPOINT_NONE;
    CHECK(ipc_send_from(CTX_A, target, &m) == IPC_ERR_PERM,
          "a non-kernel sender may not omit its source");

    m.source = 0x7FFFFFFFu;
    CHECK(ipc_send_from(CTX_A, target, &m) == IPC_ERR_PERM, "an unknown source endpoint is PERM");

    m.source = IPC_ENDPOINT_NONE;
    CHECK(ipc_send_from(IPC_CONTEXT_KERNEL, target, &m) == IPC_OK,
          "the kernel context bypasses the source check");

    /* The permission check must run before the destination lookup, so a forged
     * source is refused even when the destination does not exist. */
    m.source = ep_b;
    CHECK(ipc_send_from(CTX_A, 0x7FFFFFFFu, &m) == IPC_ERR_PERM,
          "the source check precedes the destination lookup");

    CHECK(count_of(target) == 2, "exactly the two permitted sends landed");

    ipc_endpoints_release_owner(CTX_A);
    ipc_endpoints_release_owner(CTX_B);
}

static void test_recv_requires_ownership(void) {
    uint32_t ep = 0;
    (void)ipc_endpoint_create(CTX_A, &ep);
    CHECK(ksend(ep, 1u) == IPC_OK, "a message is queued");

    ipc_message_t got;
    CHECK(ipc_recv_for(CTX_B, ep, &got) == IPC_ERR_PERM, "a non-owner may not receive");
    CHECK(count_of(ep) == 1, "a refused receive does not consume the message");
    CHECK(ipc_recv_for(IPC_CONTEXT_KERNEL, ep, &got) == IPC_OK, "the kernel may receive anywhere");

    CHECK(ksend(ep, 2u) == IPC_OK, "another message is queued");
    CHECK(ipc_recv_for(CTX_A, ep, &got) == IPC_OK && got.arg0 == 2u, "the owner receives");

    ipc_endpoints_release_owner(CTX_A);
}

/* -------------------------------------------------- endpoint type safety */

static void test_message_and_notification_endpoints_do_not_mix(void) {
    uint32_t ctx = fresh_ctx();
    uint32_t msg_ep = 0, note_ep = 0;
    (void)ipc_endpoint_create(ctx, &msg_ep);
    CHECK(ipc_notification_create(ctx, &note_ep) == IPC_OK, "the notification endpoint is created");

    ipc_message_t m = msg_of(IPC_ENDPOINT_NONE, 1u, 1u);
    ipc_message_t got;

    CHECK(ipc_send(note_ep, &m) == IPC_ERR_UNSUPPORTED,
          "send to a notification endpoint is INVALID");
    CHECK(ipc_recv(note_ep, &got) == IPC_ERR_UNSUPPORTED,
          "recv from a notification endpoint is INVALID");
    CHECK(ipc_recv_blocking_for(ctx, note_ep, &got) == IPC_ERR_UNSUPPORTED,
          "blocking recv on a notification endpoint is INVALID");
    CHECK(ipc_endpoint_wait_for(ctx, note_ep, 0) == IPC_ERR_UNSUPPORTED,
          "endpoint_wait on a notification endpoint is INVALID");

    CHECK(ipc_notify(msg_ep) == IPC_ERR_UNSUPPORTED, "notify on a message endpoint is INVALID");
    CHECK(ipc_wait(msg_ep) == IPC_ERR_UNSUPPORTED, "wait on a message endpoint is INVALID");

    /* Neither endpoint was disturbed by the rejected cross-type calls. */
    CHECK(count_of(msg_ep) == 0, "the message endpoint is untouched");
    CHECK(ipc_wait(note_ep) == IPC_EMPTY, "the notification endpoint is untouched");

    ipc_endpoints_release_owner(ctx);
}

/* ---------------------------------------------------------- notifications */

static void test_notifications_count_up_and_down(void) {
    uint32_t ctx = fresh_ctx();
    uint32_t ep = 0;
    CHECK(ipc_notification_create(ctx, &ep) == IPC_OK, "the notification endpoint is created");

    CHECK(ipc_wait_for(ctx, ep) == IPC_EMPTY, "an unsignalled notification waits empty");
    CHECK(ipc_notify_from(ctx, ep) == IPC_OK, "the owner may notify");
    CHECK(ipc_notify_from(IPC_CONTEXT_KERNEL, ep) == IPC_OK, "the kernel may notify");
    CHECK(ipc_notify_from(CTX_B, ep) == IPC_ERR_PERM, "a foreign context may not notify");

    CHECK(ipc_wait_for(CTX_B, ep) == IPC_ERR_PERM, "a foreign context may not consume");
    CHECK(ipc_wait_for(ctx, ep) == IPC_OK, "the first signal is consumed");
    CHECK(ipc_wait_for(ctx, ep) == IPC_OK, "the second signal is consumed");
    CHECK(ipc_wait_for(ctx, ep) == IPC_EMPTY, "the counter does not go negative");
    CHECK(ipc_wait_for(IPC_CONTEXT_KERNEL, ep) == IPC_EMPTY, "and stays empty for the kernel too");

    ipc_endpoints_release_owner(ctx);
}

/* ------------------------------------------ non-blocking polls stay quiet */

/* Regression tripwire for the invariant both non-blocking poll paths in ipc.c
 * state: they must not register a waiter. One that did would let a later sender
 * "wake" a thread that never blocked, pushing a RUNNING thread back to READY on
 * another CPU. */
static void test_non_blocking_polls_do_not_arm_a_waiter(void) {
    uint32_t ctx = fresh_ctx();
    uint32_t msg_ep = 0, note_ep = 0;
    (void)ipc_endpoint_create(ctx, &msg_ep);
    CHECK(ipc_notification_create(ctx, &note_ep) == IPC_OK, "the notification endpoint is created");
    reset_threads();
    thread_t* self = self_thread();

    ipc_message_t got;
    CHECK(ipc_recv_for(ctx, msg_ep, &got) == IPC_EMPTY, "the poll finds nothing");
    CHECK(self->wait_event == 0, "recv_for did not park the caller on an event");
    CHECK(list_head_empty(&self->event_node), "recv_for did not link the caller into a wait list");
    CHECK(self->state == THREAD_STATE_RUNNING, "recv_for left the caller runnable");
    CHECK(g_yield_calls == 0, "recv_for did not yield");

    CHECK(ipc_wait_for(ctx, note_ep) == IPC_EMPTY, "the notification poll finds nothing");
    CHECK(self->wait_event == 0, "wait_for did not park the caller on an event");
    CHECK(list_head_empty(&self->event_node), "wait_for did not link the caller into a wait list");
    CHECK(g_yield_calls == 0, "wait_for did not yield");

    /* And a later send must therefore wake nobody. */
    CHECK(ksend(msg_ep, 1u) == IPC_OK, "a message arrives afterwards");
    CHECK(g_wake_calls == 0, "the send woke no thread, because none was parked");

    ipc_endpoints_release_owner(ctx);
}

/* ------------------------------------------------------- blocking receive */

/* Arguments for hook_send, the stand-in waker: one kernel-sourced message
 * carrying arg0 == g_hook_arg0, delivered to g_hook_ep while the caller is
 * parked. Set both before installing g_yield_hook. */
static uint32_t g_hook_ep;
static uint32_t g_hook_arg0;

static void hook_send(void) {
    (void)ksend(g_hook_ep, g_hook_arg0);
}

static void test_blocking_recv_takes_a_ready_message_without_blocking(void) {
    uint32_t ctx = fresh_ctx();
    uint32_t ep = 0;
    (void)ipc_endpoint_create(ctx, &ep);
    reset_threads();
    CHECK(ksend(ep, 77u) == IPC_OK, "a message is already queued");

    ipc_message_t got;
    memset(&got, 0, sizeof(got));
    CHECK(ipc_recv_blocking_for(ctx, ep, &got) == IPC_OK, "the ready message is returned");
    CHECK(got.arg0 == 77u, "and it is the right one");
    CHECK(g_yield_calls == 0, "a ready message never blocks");
    CHECK(count_of(ep) == 0, "the message was consumed");

    ipc_endpoints_release_owner(ctx);
}

static void test_blocking_recv_receives_a_message_sent_while_parked(void) {
    uint32_t ctx = fresh_ctx();
    uint32_t ep = 0;
    (void)ipc_endpoint_create(ctx, &ep);
    reset_threads();
    thread_t* self = self_thread();

    g_hook_ep = ep;
    g_hook_arg0 = 88u;
    g_yield_hook = hook_send;

    ipc_message_t got;
    memset(&got, 0, sizeof(got));
    CHECK(ipc_recv_blocking_for(ctx, ep, &got) == IPC_OK, "the parked receiver is served");
    CHECK(got.arg0 == 88u, "with the message the waker sent");
    CHECK(g_yield_calls == 1, "it blocked exactly once");
    CHECK(g_wake_calls == 1, "the send woke the parked receiver");
    CHECK(self->pend_state == SCHED_PEND_OK, "the wake carried a normal pend state");
    CHECK(self->wait_event == 0, "the waker unlinked it from the event");
    CHECK(list_head_empty(&self->event_node), "and from the wait list");
    CHECK(count_of(ep) == 0, "the message was consumed by the woken receiver");

    ipc_endpoints_release_owner(ctx);
}

static void test_blocking_recv_reports_a_spurious_wake_as_empty(void) {
    uint32_t ctx = fresh_ctx();
    uint32_t ep = 0;
    (void)ipc_endpoint_create(ctx, &ep);
    reset_threads();

    ipc_message_t got;
    memset(&got, 0, sizeof(got));
    CHECK(ipc_recv_blocking_for(ctx, ep, &got) == IPC_EMPTY,
          "waking with nothing queued reports EMPTY, not a stale message");
    CHECK(g_yield_calls == 1, "it did block");
    CHECK(list_head_empty(&self_thread()->event_node), "the caller is off the wait list");

    /* The documented contract is "retry", so a retry must still work. */
    CHECK(ksend(ep, 5u) == IPC_OK, "a message arrives");
    CHECK(ipc_recv_blocking_for(ctx, ep, &got) == IPC_OK && got.arg0 == 5u,
          "the retry after a spurious wake succeeds");

    ipc_endpoints_release_owner(ctx);
}

static void test_blocking_recv_enforces_ownership_and_arguments(void) {
    uint32_t ctx = fresh_ctx();
    uint32_t ep = 0;
    (void)ipc_endpoint_create(ctx, &ep);
    reset_threads();
    ipc_message_t got;

    CHECK(ipc_recv_blocking_for(ctx, ep, 0) == IPC_ERR_INVALID, "a NULL out message is INVALID");
    CHECK(ipc_recv_blocking_for(ctx, 0x7FFFFFFFu, &got) == IPC_ERR_NOENT,
          "an unknown endpoint is INVALID");
    CHECK(ipc_recv_blocking_for(CTX_B, ep, &got) == IPC_ERR_PERM, "a non-owner may not block here");
    CHECK(g_yield_calls == 0, "none of the rejections blocked");

    ipc_endpoints_release_owner(ctx);
}

/* ------------------------------------------------ readable-without-consume */

static void test_endpoint_wait_does_not_consume_the_message(void) {
    uint32_t ctx = fresh_ctx();
    uint32_t ep = 0;
    (void)ipc_endpoint_create(ctx, &ep);
    reset_threads();
    CHECK(ksend(ep, 3u) == IPC_OK, "a message is queued");

    CHECK(ipc_endpoint_wait_for(ctx, ep, 0) == IPC_OK, "an already-readable endpoint returns OK");
    CHECK(g_yield_calls == 0, "and does not block");
    CHECK(count_of(ep) == 1, "and does not dequeue");

    ipc_message_t got;
    CHECK(ipc_recv_for(ctx, ep, &got) == IPC_OK && got.arg0 == 3u,
          "the caller drains it itself afterwards");

    /* Now the blocking arm: parked, then a sender makes it readable. */
    g_hook_ep = ep;
    g_hook_arg0 = 4u;
    g_yield_hook = hook_send;
    CHECK(ipc_endpoint_wait_for(ctx, ep, 0) == IPC_OK, "the parked waiter is woken");
    CHECK(g_yield_calls == 1, "it blocked once");
    CHECK(count_of(ep) == 1, "the wake still leaves the message for the caller to drain");

    ipc_endpoints_release_owner(ctx);
}

static void test_endpoint_wait_enforces_ownership(void) {
    uint32_t ctx = fresh_ctx();
    uint32_t ep = 0;
    (void)ipc_endpoint_create(ctx, &ep);
    reset_threads();
    CHECK(ipc_endpoint_wait_for(CTX_B, ep, 0) == IPC_ERR_PERM, "a non-owner may not wait");
    CHECK(ipc_endpoint_wait_for(ctx, 0x7FFFFFFFu, 0) == IPC_ERR_NOENT,
          "an unknown endpoint is INVALID");
    CHECK(g_yield_calls == 0, "neither rejection blocked");
    ipc_endpoints_release_owner(ctx);
}

/* ----------------------------------------------------- owner teardown */

static void test_release_owner_frees_only_that_owners_endpoints(void) {
    uint32_t keep = fresh_ctx();
    uint32_t drop = fresh_ctx();
    uint32_t k1 = 0, k2 = 0, d1 = 0, d2 = 0, d3 = 0;
    (void)ipc_endpoint_create(keep, &k1);
    CHECK(ipc_notification_create(keep, &k2) == IPC_OK, "the notification endpoint is created");
    (void)ipc_endpoint_create(drop, &d1);
    (void)ipc_endpoint_create(drop, &d2);
    CHECK(ipc_notification_create(drop, &d3) == IPC_OK, "the notification endpoint is created");
    CHECK(ksend(d1, 1u) == IPC_OK, "the doomed endpoint has traffic queued");
    CHECK(ksend(k1, 1u) == IPC_OK, "so does the surviving one");

    ipc_endpoints_release_owner(drop);

    uint32_t out = 0;
    CHECK(ipc_endpoint_owner(d1, &out) == IPC_ERR_NOENT, "a released endpoint is gone");
    CHECK(ipc_endpoint_owner(d2, &out) == IPC_ERR_NOENT, "every one of them is gone");
    CHECK(ipc_endpoint_owner(d3, &out) == IPC_ERR_NOENT, "notifications included");
    CHECK(ipc_endpoint_owner(k1, &out) == IPC_OK && out == keep, "another owner is untouched");
    CHECK(count_of(k1) == 1, "and keeps its queued traffic");
    CHECK(ipc_wait_for(keep, k2) == IPC_EMPTY, "its notification endpoint still answers");

    ipc_endpoints_release_owner(keep);
}

static void test_release_owner_ignores_the_kernel_context(void) {
    uint32_t ep = 0;
    (void)ipc_endpoint_create(IPC_CONTEXT_KERNEL, &ep);
    ipc_endpoints_release_owner(IPC_CONTEXT_KERNEL);
    uint32_t out = 0xFFu;
    CHECK(ipc_endpoint_owner(ep, &out) == IPC_OK && out == IPC_CONTEXT_KERNEL,
          "release_owner(0) is a no-op, so it cannot sweep the whole table");
    /* No way to release it again; it stays for the rest of the run by design. */
}

static uint32_t g_release_ctx;

static void hook_release_owner(void) {
    ipc_endpoints_release_owner(g_release_ctx);
}

static void test_release_owner_aborts_a_blocked_receiver(void) {
    uint32_t ctx = fresh_ctx();
    uint32_t ep = 0;
    (void)ipc_endpoint_create(ctx, &ep);
    reset_threads();
    thread_t* self = self_thread();

    g_release_ctx = ctx;
    g_yield_hook = hook_release_owner;

    ipc_message_t got;
    memset(&got, 0, sizeof(got));
    int rc = ipc_recv_blocking_for(ctx, ep, &got);
    CHECK(rc == IPC_ERR_PEER_GONE,
          "a receiver blocked on a destroyed endpoint learns the endpoint went away");
    CHECK(g_wake_calls == 1, "the teardown woke it");
    CHECK(self->pend_state == SCHED_PEND_ABORT, "with an ABORT pend state");
    CHECK(list_head_empty(&self->event_node), "and unlinked it from the wait list");
    CHECK(self->wait_event == 0, "and cleared its event pointer");
}

/* --------------------------------------------------------- select sets */

static void test_select_create_add_and_destroy(void) {
    uint32_t ctx = fresh_ctx();
    uint32_t sel = 0, ep = 0;
    (void)ipc_endpoint_create(ctx, &ep);

    CHECK(ipc_select_create(ctx, 0) == IPC_ERR_INVALID, "create(NULL) is INVALID");
    CHECK(ipc_select_create(ctx, &sel) == IPC_OK, "create succeeds");
    CHECK(sel != 0, "select ids are never 0");
    CHECK(ipc_select_add(sel, ep, ctx) == IPC_OK, "add succeeds");

    /* An endpoint that does not resolve is refused. Recording it would hand
     * back a set the caller believes is watching something it is not. */
    CHECK(ipc_select_add(sel, 0x7FFFFFFFu, ctx) == IPC_ERR_NOENT,
          "an endpoint that does not resolve is refused, not silently recorded");

    ipc_select_destroy(sel, ctx);
    CHECK(ipc_select_add(sel, ep, ctx) == IPC_ERR_NOENT, "a destroyed set rejects add");
    ipc_endpoints_release_owner(ctx);
}

static void test_select_rejects_bad_ids_and_foreign_owners(void) {
    uint32_t ctx = fresh_ctx();
    uint32_t sel = 0, ep = 0, ready = 0;
    ipc_message_t msg;
    (void)ipc_endpoint_create(ctx, &ep);
    (void)ipc_select_create(ctx, &sel);

    CHECK(ipc_select_add(0, ep, ctx) == IPC_ERR_NOENT, "select id 0 is not a handle");
    CHECK(ipc_select_add(0xFFFFu, ep, ctx) == IPC_ERR_NOENT, "an out-of-range select id");
    CHECK(ipc_select_add(sel, ep, CTX_B) == IPC_ERR_PERM, "a foreign owner may not add");
    CHECK(ipc_select_wait(sel, CTX_B, &ready, 0) == IPC_ERR_PERM, "a foreign owner may not wait");
    CHECK(ipc_select_wait(sel, ctx, 0, 0) == IPC_ERR_INVALID, "wait(NULL) is INVALID");
    CHECK(ipc_select_recv(sel, ctx, &ready, 0, 0) == IPC_ERR_INVALID, "recv(NULL) is INVALID");
    CHECK(ipc_select_recv(0xFFFFu, ctx, &ready, &msg, 0) == IPC_ERR_NOENT,
          "recv on an out-of-range select id");

    /* A foreign destroy must not tear down someone else's set. */
    ipc_select_destroy(sel, CTX_B);
    CHECK(ipc_select_add(sel, ep, ctx) == IPC_OK, "the set survived the foreign destroy");

    ipc_select_destroy(sel, ctx);
    ipc_endpoints_release_owner(ctx);
}

static void test_select_watch_capacity_is_enforced(void) {
    uint32_t ctx = fresh_ctx();
    uint32_t sel = 0;
    uint32_t eps[IPC_SELECT_EPS_MAX + 1u];
    for (uint32_t i = 0; i < IPC_SELECT_EPS_MAX + 1u; ++i) {
        eps[i] = 0;
        (void)ipc_endpoint_create(ctx, &eps[i]);
    }
    (void)ipc_select_create(ctx, &sel);

    int add_ok = 1;
    for (uint32_t i = 0; i < IPC_SELECT_EPS_MAX; ++i) {
        if (ipc_select_add(sel, eps[i], ctx) != IPC_OK) {
            add_ok = 0;
        }
    }
    CHECK(add_ok, "a set accepts IPC_SELECT_EPS_MAX endpoints");
    CHECK(ipc_select_add(sel, eps[IPC_SELECT_EPS_MAX], ctx) == IPC_ERR_FULL,
          "the next one is refused with FULL");

    ipc_select_destroy(sel, ctx);
    ipc_endpoints_release_owner(ctx);
}

/* ipc_select_add takes any endpoint that resolves, with no type check, so a set
 * may watch a NOTIFICATION endpoint. Nothing can park on such an endpoint's own
 * sched_event -- both blocking waits demand a MESSAGE endpoint and ipc_wait_for
 * polls -- so the poll hub is the only route by which raising a notification can
 * make a watching set ready. Without it a service selecting on a notification
 * endpoint parks forever while notifications pile up behind it. */
static void test_a_notification_wakes_a_watching_select(void) {
    uint32_t ctx = fresh_ctx();
    uint32_t note = 0, sel = 0;
    CHECK(ipc_notification_create(ctx, &note) == IPC_OK, "a notification endpoint is created");
    CHECK(ipc_select_create(ctx, &sel) == IPC_OK, "and a select set");
    CHECK(ipc_select_add(sel, note, ctx) == IPC_OK, "which is allowed to watch it");

    reset_threads();
    CHECK(ipc_notify_from(ctx, note) == IPC_OK, "raising a notification succeeds");

    uint32_t ready = 0xAAu;
    CHECK(ipc_select_wait(sel, ctx, &ready, 0) == IPC_OK,
          "the watching set is ready, not parked forever");
    CHECK(ready == note, "and names the endpoint that was notified");
    CHECK(ipc_wait_for(ctx, note) == IPC_OK, "the notification itself is still there to consume");

    ipc_select_destroy(sel, ctx);
    ipc_endpoints_release_owner(ctx);
}

/* An endpoint's poll hub is allocated lazily, when a select set first watches
 * it, and released when the endpoint goes; skipping the release leaks one hub
 * per torn-down context for the life of the machine.
 *
 * The live count comes from a poll.c test seam because the hub is not reachable
 * from here: ipc.c holds the only pointer and drops it on teardown. */
static void test_teardown_releases_the_poll_hub(void) {
    uint32_t ctx = fresh_ctx();
    const uint32_t before = poll_test_live_structs();

    uint32_t ep = 0;
    CHECK(ipc_endpoint_create(ctx, &ep) == IPC_OK, "an endpoint is created");
    uint32_t sel = 0;
    CHECK(ipc_select_create(ctx, &sel) == IPC_OK, "and a select set");
    CHECK(ipc_select_add(sel, ep, ctx) == IPC_OK, "watching it, which allocates the hub");
    CHECK(poll_test_live_structs() == (uint32_t)(before + 1u),
          "the hub is allocated lazily, on the add");

    ipc_select_destroy(sel, ctx);
    ipc_endpoints_release_owner(ctx);
    CHECK(poll_test_live_structs() == before, "and released when the endpoint goes");
}

/* Both the select table and the endpoint table grow out of kernel memory, so
 * without a per-context cap one context can consume all of either and starve
 * every other -- a service that cannot create its select set cannot park, and
 * one that cannot create an endpoint cannot be reached at all.
 *
 * The cap is per context (IPC_SELECT_PER_CONTEXT_MAX / IPC_ENDPOINT_PER_CONTEXT_MAX),
 * so the property worth pinning is the OTHER context still working; the refusal
 * on its own would be satisfied by a global limit too. */
static void test_select_sets_are_capped_per_context(void) {
    uint32_t greedy = fresh_ctx();
    uint32_t ids[IPC_SELECT_PER_CONTEXT_MAX + 4u];
    uint32_t n = 0;
    while (n < IPC_SELECT_PER_CONTEXT_MAX + 4u) {
        uint32_t sel = 0;
        if (ipc_select_create(greedy, &sel) != IPC_OK) {
            break;
        }
        ids[n++] = sel;
    }
    CHECK(n == IPC_SELECT_PER_CONTEXT_MAX, "a context gets exactly its quota of select sets");

    uint32_t refused = 0;
    CHECK(ipc_select_create(greedy, &refused) == IPC_ERR_FULL,
          "and the next one is refused with FULL");

    /* The point of the quota: someone else can still work. */
    uint32_t neighbour = fresh_ctx();
    uint32_t theirs = 0;
    CHECK(ipc_select_create(neighbour, &theirs) == IPC_OK,
          "another context is not starved by the greedy one");
    ipc_select_destroy(theirs, neighbour);

    /* Releasing one frees the quota, not just the slot. */
    ipc_select_destroy(ids[0], greedy);
    uint32_t again = 0;
    CHECK(ipc_select_create(greedy, &again) == IPC_OK, "destroying one frees the quota again");
    ids[0] = again;
    for (uint32_t i = 0; i < n; ++i) {
        ipc_select_destroy(ids[i], greedy);
    }
}

/* Regression: 2026-11-26-select-sets-outlive-owner -- process teardown released
 * a dead context's endpoints but not its select sets. A process that exited
 * without ipc_select_destroy left every set it held allocated, its id live, its
 * watchers registered on whichever endpoints it watched, and its slice of the
 * per-context quota charged, all for the life of the kernel.
 *
 * The owner fills its quota, one set watching an endpoint another context owns,
 * and dies; its sets must be gone and its quota whole again. */
static void test_an_owners_death_releases_its_select_sets(void) {
    uint32_t owner = fresh_ctx();
    uint32_t other = fresh_ctx();
    uint32_t foreign_ep = 0;
    uint32_t ids[IPC_SELECT_PER_CONTEXT_MAX];
    (void)ipc_endpoint_create(other, &foreign_ep);
    for (uint32_t i = 0; i < IPC_SELECT_PER_CONTEXT_MAX; ++i) {
        ids[i] = 0;
        CHECK(ipc_select_create(owner, &ids[i]) == IPC_OK, "the owner fills its quota");
    }
    CHECK(ipc_select_add(ids[0], foreign_ep, owner) == IPC_OK,
          "one set watches another context's endpoint");

    ipc_endpoints_release_owner(owner);

    uint32_t gone = 0;
    for (uint32_t i = 0; i < IPC_SELECT_PER_CONTEXT_MAX; ++i) {
        if (ipc_select_add(ids[i], foreign_ep, IPC_CONTEXT_KERNEL) == IPC_ERR_NOENT) {
            gone++;
        }
    }
    CHECK(gone == IPC_SELECT_PER_CONTEXT_MAX, "every set of the dead owner is gone");

    uint32_t again[IPC_SELECT_PER_CONTEXT_MAX];
    uint32_t created = 0;
    for (uint32_t i = 0; i < IPC_SELECT_PER_CONTEXT_MAX; ++i) {
        if (ipc_select_create(owner, &again[created]) == IPC_OK) {
            created++;
        }
    }
    CHECK(created == IPC_SELECT_PER_CONTEXT_MAX, "and its whole quota is free again");

    /* The watched endpoint lives on and still works, with no watcher left on
     * it pointing into a released set. */
    ipc_message_t msg;
    memset(&msg, 0, sizeof(msg));
    CHECK(ipc_send(foreign_ep, &msg) == IPC_OK, "the endpoint it watched still takes a send");

    for (uint32_t i = 0; i < created; ++i) {
        ipc_select_destroy(again[i], owner);
    }
    ipc_endpoints_release_owner(other);
}

static void test_endpoints_are_capped_per_context(void) {
    uint32_t greedy = fresh_ctx();
    uint32_t n = 0;
    while (n < IPC_ENDPOINT_PER_CONTEXT_MAX + 4u) {
        uint32_t ep = 0;
        if (ipc_endpoint_create(greedy, &ep) != IPC_OK) {
            break;
        }
        n++;
    }
    CHECK(n == IPC_ENDPOINT_PER_CONTEXT_MAX, "a context gets exactly its quota of endpoints");

    uint32_t refused = 0;
    CHECK(ipc_endpoint_create(greedy, &refused) == IPC_ERR_FULL,
          "and the next one is refused with FULL");

    uint32_t neighbour = fresh_ctx();
    uint32_t theirs = 0;
    CHECK(ipc_endpoint_create(neighbour, &theirs) == IPC_OK,
          "another context is not starved by the greedy one");

    /* Notification endpoints come from the same table, so they share the cap
     * rather than opening a second door to the same exhaustion. */
    uint32_t note = 0;
    CHECK(ipc_notification_create(greedy, &note) == IPC_ERR_FULL,
          "notifications are covered by the same quota");

    ipc_endpoints_release_owner(greedy);
    uint32_t after = 0;
    CHECK(ipc_endpoint_create(greedy, &after) == IPC_OK, "releasing the context frees its quota");
    ipc_endpoints_release_owner(greedy);
    ipc_endpoints_release_owner(neighbour);
}

/* The select table grows on demand in IPC_SELECT_TABLE_CHUNK-sized chunks, so
 * the ceiling a single context can reach is its own IPC_SELECT_PER_CONTEXT_MAX
 * allowance: the create loop below stops there, not at table exhaustion. What is
 * pinned is that hitting the ceiling reports FULL and that every slot comes back
 * once the sets are destroyed — a leaked slot would silently cap how many
 * services can ever run. */
static void test_select_table_exhausts_and_recovers(void) {
    uint32_t ctx = fresh_ctx();
    uint32_t ids[64];
    uint32_t n = 0;
    while (n < 64) {
        uint32_t sel = 0;
        if (ipc_select_create(ctx, &sel) != IPC_OK) {
            break;
        }
        ids[n++] = sel;
    }
    CHECK(n > 0, "at least one set can be created");
    uint32_t overflow = 0;
    CHECK(ipc_select_create(ctx, &overflow) == IPC_ERR_FULL, "an exhausted table reports FULL");

    for (uint32_t i = 0; i < n; ++i) {
        ipc_select_destroy(ids[i], ctx);
    }
    uint32_t again = 0;
    CHECK(ipc_select_create(ctx, &again) == IPC_OK, "destroying the sets returns the slots");
    ipc_select_destroy(again, ctx);
}

static void test_select_listen_validates_and_builds(void) {
    uint32_t ctx = fresh_ctx();
    uint32_t sel = 0;
    uint32_t eps[3] = {0, 0, 0};
    for (int i = 0; i < 3; ++i) {
        (void)ipc_endpoint_create(ctx, &eps[i]);
    }

    CHECK(ipc_select_listen(ctx, 0, 3, &sel) == IPC_ERR_INVALID, "listen(NULL endpoints)");
    CHECK(ipc_select_listen(ctx, eps, 0, &sel) == IPC_ERR_INVALID, "listen(count 0)");
    CHECK(ipc_select_listen(ctx, eps, 3, 0) == IPC_ERR_INVALID, "listen(NULL out)");

    CHECK(ipc_select_listen(ctx, eps, 3, &sel) == IPC_OK, "listen builds the set");
    CHECK(ksend(eps[1], 9u) == IPC_OK, "a message arrives on the middle endpoint");
    uint32_t ready = 0;
    CHECK(ipc_select_wait(sel, ctx, &ready, 0) == IPC_OK, "the set reports readiness");
    CHECK(ready == eps[1], "and names the endpoint that actually got the message");
    ipc_select_destroy(sel, ctx);

    ipc_endpoints_release_owner(ctx);
}

/* listen() destroys the half-built set when an add fails. If it leaked the
 * slot instead, a service that retried would burn through the table. */
static void test_select_listen_does_not_leak_on_failure(void) {
    uint32_t ctx = fresh_ctx();
    uint32_t too_many[IPC_SELECT_EPS_MAX + 1u];
    for (uint32_t i = 0; i < IPC_SELECT_EPS_MAX + 1u; ++i) {
        too_many[i] = 0;
        (void)ipc_endpoint_create(ctx, &too_many[i]);
    }

    int leaked = 0;
    for (int attempt = 0; attempt < 64; ++attempt) {
        uint32_t sel = 0xFFFFu;
        if (ipc_select_listen(ctx, too_many, IPC_SELECT_EPS_MAX + 1u, &sel) != IPC_ERR_FULL) {
            leaked = 1;
            break;
        }
    }
    CHECK(!leaked, "a failed listen never runs the table out of slots");

    /* Prove the table really is intact: it must still hold a full complement. */
    uint32_t probe = 0;
    CHECK(ipc_select_create(ctx, &probe) == IPC_OK, "the table still has free slots");
    ipc_select_destroy(probe, ctx);
    ipc_endpoints_release_owner(ctx);
}

static void test_select_is_signalled_by_a_send_to_a_watched_endpoint(void) {
    uint32_t ctx = fresh_ctx();
    uint32_t sel = 0, a = 0, b = 0;
    (void)ipc_endpoint_create(ctx, &a);
    (void)ipc_endpoint_create(ctx, &b);
    (void)ipc_select_listen(ctx, (uint32_t[]){a, b}, 2, &sel);
    reset_threads();

    CHECK(ksend(b, 1u) == IPC_OK, "a message arrives on a watched endpoint");
    uint32_t ready = 0;
    CHECK(ipc_select_wait(sel, ctx, &ready, 0) == IPC_OK, "the pending readiness is returned");
    CHECK(ready == b, "and names the right endpoint");
    CHECK(g_yield_calls == 0, "a pre-signalled set does not block");

    /* Readiness is the queue, so it persists until the message is taken: a
     * caller that ignores the report is told again rather than losing it. */
    CHECK(ipc_select_wait(sel, ctx, &ready, 0) == IPC_OK && ready == b,
          "an unconsumed message is still ready on the next wait");
    CHECK(g_yield_calls == 0, "and still does not block");

    ipc_message_t got;
    CHECK(ipc_recv_for(ctx, b, &got) == IPC_OK, "once the caller drains it");
    CHECK(ipc_select_wait(sel, ctx, &ready, 0) == IPC_EMPTY, "the set reports nothing ready");
    CHECK(g_yield_calls == 1, "so that wait actually blocks");

    ipc_select_destroy(sel, ctx);
    ipc_endpoints_release_owner(ctx);
}

static void test_select_wakes_a_parked_waiter(void) {
    uint32_t ctx = fresh_ctx();
    uint32_t sel = 0, ep = 0;
    (void)ipc_endpoint_create(ctx, &ep);
    (void)ipc_select_listen(ctx, &ep, 1, &sel);
    reset_threads();

    g_hook_ep = ep;
    g_hook_arg0 = 12u;
    g_yield_hook = hook_send;

    uint32_t ready = 0;
    CHECK(ipc_select_wait(sel, ctx, &ready, 0) == IPC_OK, "the parked waiter is signalled");
    CHECK(ready == ep, "with the endpoint that received the message");
    CHECK(g_yield_calls == 1, "it blocked once");
    CHECK(self_thread()->pend_state == SCHED_PEND_OK, "the wake carried a normal pend state");

    ipc_select_destroy(sel, ctx);
    ipc_endpoints_release_owner(ctx);
}

static void test_select_recv_delivers_and_reports_a_lost_race(void) {
    uint32_t ctx = fresh_ctx();
    uint32_t sel = 0, ep = 0;
    (void)ipc_endpoint_create(ctx, &ep);
    (void)ipc_select_listen(ctx, &ep, 1, &sel);
    reset_threads();

    CHECK(ksend(ep, 21u) == IPC_OK, "a message arrives");
    uint32_t from = 0;
    ipc_message_t got;
    memset(&got, 0, sizeof(got));
    CHECK(ipc_select_recv(sel, ctx, &from, &got, 0) == IPC_OK, "select_recv delivers");
    CHECK(from == ep && got.arg0 == 21u, "with the endpoint and the message");
    CHECK(count_of(ep) == 0, "and consumes it");

    /* Lost race: the set is signalled, but a competing receiver drains the
     * message before select_recv reaches ipc_recv_for. The caller must see
     * EMPTY and loop, not a stale or duplicated message. */
    CHECK(ksend(ep, 22u) == IPC_OK, "another message arrives and signals the set");
    ipc_message_t stolen;
    CHECK(ipc_recv_for(ctx, ep, &stolen) == IPC_OK && stolen.arg0 == 22u,
          "a competing receiver takes it first");
    CHECK(ipc_select_recv(sel, ctx, &from, &got, 0) == IPC_EMPTY,
          "select_recv reports EMPTY rather than inventing a message");

    ipc_select_destroy(sel, ctx);
    ipc_endpoints_release_owner(ctx);
}

static uint32_t g_destroy_sel;
static uint32_t g_destroy_ctx;

static void hook_destroy_select(void) {
    ipc_select_destroy(g_destroy_sel, g_destroy_ctx);
}

static void test_select_destroy_aborts_a_parked_waiter(void) {
    uint32_t ctx = fresh_ctx();
    uint32_t sel = 0, ep = 0;
    (void)ipc_endpoint_create(ctx, &ep);
    (void)ipc_select_listen(ctx, &ep, 1, &sel);
    reset_threads();

    g_destroy_sel = sel;
    g_destroy_ctx = ctx;
    g_yield_hook = hook_destroy_select;

    uint32_t ready = 0xAAu;
    CHECK(ipc_select_wait(sel, ctx, &ready, 0) == IPC_EMPTY,
          "a waiter on a destroyed set is released with EMPTY, not left parked");
    CHECK(g_wake_calls == 1, "the teardown woke it");
    CHECK(self_thread()->pend_state == SCHED_PEND_ABORT, "with an ABORT pend state");
    CHECK(list_head_empty(&self_thread()->event_node), "and unlinked it");

    ipc_endpoints_release_owner(ctx);
}

/* Destroy must remove the set's watcher from every endpoint it watched. A left
 * behind watcher points at a table slot that gets handed to the next service,
 * so a send on the old endpoint would signal a completely unrelated set. */
static void test_destroyed_set_stops_receiving_signals(void) {
    uint32_t ctx = fresh_ctx();
    uint32_t first = 0, ep = 0;
    (void)ipc_endpoint_create(ctx, &ep);
    (void)ipc_select_listen(ctx, &ep, 1, &first);
    ipc_select_destroy(first, ctx);

    /* An unrelated set, watching nothing. Its STORAGE may well be the freed
     * set's -- the table recycles memory -- but its id cannot be, so a stale
     * watcher pointing at that storage is the hazard, not a colliding handle. */
    uint32_t second = 0;
    CHECK(ipc_select_create(ctx, &second) == IPC_OK, "a new set is created");
    CHECK(second != first, "with a fresh id: destroyed ids are never reissued");

    reset_threads();
    CHECK(ksend(ep, 1u) == IPC_OK, "a message arrives on the formerly-watched endpoint");
    uint32_t ready = 0xAAu;
    CHECK(ipc_select_wait(second, ctx, &ready, 0) == IPC_EMPTY,
          "the unrelated set watching nothing is not signalled");

    ipc_select_destroy(second, ctx);
    ipc_endpoints_release_owner(ctx);
}

/* An endpoint torn down with a select watcher still attached must release the
 * watcher storage and stop signalling; the set itself stays usable.  The
 * endpoint belongs to another context, whose death is what tears it down:
 * releasing the set owner's own context would take the set with it. */
static void test_releasing_a_watched_endpoint_leaves_the_set_usable(void) {
    uint32_t ctx = fresh_ctx();
    uint32_t dying = fresh_ctx();
    uint32_t sel = 0, gone = 0, kept = 0;
    (void)ipc_endpoint_create(dying, &gone);
    (void)ipc_endpoint_create(CTX_A, &kept);
    (void)ipc_select_listen(ctx, (uint32_t[]){gone, kept}, 2, &sel);
    reset_threads();

    ipc_endpoints_release_owner(dying); /* drops `gone`, keeps `kept` (CTX_A) */

    CHECK(ksend(kept, 1u) == IPC_OK, "the surviving endpoint still takes traffic");
    uint32_t ready = 0;
    CHECK(ipc_select_wait(sel, ctx, &ready, 0) == IPC_OK, "the set is still signalled");
    CHECK(ready == kept, "by the endpoint that survived");

    ipc_select_destroy(sel, ctx);
    ipc_endpoints_release_owner(CTX_A);
}

static void test_select_signal_tolerates_a_null_set(void) {
    ipc_select_signal(0, 5u);
    CHECK(1, "signalling a NULL set does not fault");
}

/* --------------------------------------------------- multiple waiters */

/* The endpoint's sched_event_t supports N waiters. The service model uses one,
 * but the transport must not corrupt itself when more show up. */
static void test_one_send_wakes_exactly_one_waiter_in_fifo_order(void) {
    uint32_t ctx = fresh_ctx();
    uint32_t ep = 0;
    (void)ipc_endpoint_create(ctx, &ep);
    reset_threads();
    thread_t* a = thread_get(1);
    thread_t* b = thread_get(2);
    thread_t* c = thread_get(3);
    thread_t* all[3] = {a, b, c};

    park_recv(ctx, ep, a);
    park_recv(ctx, ep, b);
    park_recv(ctx, ep, c);
    CHECK(waiters_on(ep, all, 3) == 3, "three receivers are parked on one endpoint");

    g_wake_calls = 0;
    CHECK(ksend(ep, 1u) == IPC_OK, "one message arrives");
    CHECK(g_wake_calls == 1, "exactly one waiter is woken");
    CHECK(g_last_woken == a, "and it is the one that blocked first");
    CHECK(waiters_on(ep, all, 3) == 2, "the other two stay parked");
    CHECK(b->wait_event != 0 && c->wait_event != 0, "with their event pointers intact");

    CHECK(ksend(ep, 2u) == IPC_OK, "a second message arrives");
    CHECK(g_last_woken == b, "the second waiter is next, in FIFO order");
    CHECK(ksend(ep, 3u) == IPC_OK, "a third message arrives");
    CHECK(g_last_woken == c, "then the third");
    CHECK(waiters_on(ep, all, 3) == 0, "the wait list is drained");

    /* Three messages are queued and none was consumed by the wake itself. */
    CHECK(count_of(ep) == 3, "waking a receiver does not dequeue on its behalf");

    ipc_endpoints_release_owner(ctx);
}

static void test_a_send_with_no_waiter_wakes_nobody(void) {
    uint32_t ctx = fresh_ctx();
    uint32_t ep = 0;
    (void)ipc_endpoint_create(ctx, &ep);
    reset_threads();
    thread_t* a = thread_get(1);
    thread_t* all[1] = {a};

    park_recv(ctx, ep, a);
    g_wake_calls = 0;
    CHECK(ksend(ep, 1u) == IPC_OK, "the first send wakes the waiter");
    CHECK(g_wake_calls == 1, "one wake");
    CHECK(waiters_on(ep, all, 1) == 0, "nobody is left parked");
    CHECK(ksend(ep, 2u) == IPC_OK, "a second send finds an empty wait list");
    CHECK(g_wake_calls == 1, "and wakes nobody");

    ipc_endpoints_release_owner(ctx);
}

static void test_release_owner_aborts_every_waiter(void) {
    uint32_t ctx = fresh_ctx();
    uint32_t ep = 0;
    (void)ipc_endpoint_create(ctx, &ep);
    reset_threads();
    thread_t* t[4] = {thread_get(1), thread_get(2), thread_get(3), thread_get(4)};
    for (int i = 0; i < 4; ++i) {
        park_recv(ctx, ep, t[i]);
    }
    CHECK(waiters_on(ep, t, 4) == 4, "four receivers are parked");

    g_wake_calls = 0;
    ipc_endpoints_release_owner(ctx);
    CHECK(g_wake_calls == 4, "teardown wakes all four, not just the first");

    int aborted = 0;
    for (int i = 0; i < 4; ++i) {
        if (t[i]->pend_state == SCHED_PEND_ABORT && t[i]->wait_event == 0 &&
            list_head_empty(&t[i]->event_node)) {
            aborted++;
        }
    }
    CHECK(aborted == 4, "every waiter is aborted and unlinked");
}

/* sched_event_wait removes a thread from a stale wait list before re-adding it.
 * Reached through IPC it means a receiver that moves from one endpoint to
 * another can never be linked into two wait lists at once — which would splice
 * the two lists together on the next wake. */
static void test_a_receiver_moving_between_endpoints_is_in_one_list(void) {
    uint32_t ctx = fresh_ctx();
    uint32_t a = 0, b = 0;
    (void)ipc_endpoint_create(ctx, &a);
    (void)ipc_endpoint_create(ctx, &b);
    reset_threads();
    thread_t* t = thread_get(1);

    park_recv(ctx, a, t);
    CHECK(t->wait_event != 0, "parked on the first endpoint");
    park_recv(ctx, b, t); /* re-blocks without ever being woken from `a` */
    CHECK(t->wait_event != 0, "parked on the second endpoint");

    /* A send to the abandoned endpoint must not find it. */
    g_wake_calls = 0;
    CHECK(ksend(a, 1u) == IPC_OK, "a message arrives on the abandoned endpoint");
    CHECK(g_wake_calls == 0, "the moved receiver is no longer waiting there");
    CHECK(ksend(b, 2u) == IPC_OK, "a message arrives on the current endpoint");
    CHECK(g_wake_calls == 1, "and wakes it exactly once");
    CHECK(g_last_woken == t, "the right thread");

    ipc_endpoints_release_owner(ctx);
}

/* ------------------------------------------------------ queue back pressure */

static void test_a_full_queue_neither_blocks_nor_wakes(void) {
    uint32_t ctx = fresh_ctx();
    uint32_t ep = 0;
    (void)ipc_endpoint_create(ctx, &ep);
    reset_threads();
    for (uint32_t i = 0; i < IPC_QUEUE_DEPTH; ++i) {
        (void)ksend(ep, i);
    }
    thread_t* t = thread_get(1);
    thread_t* all[1] = {t};
    /* Park a receiver even though the queue is full: it takes the blocking
     * path only when count == 0, so this parks nobody. Park on a second
     * endpoint instead and prove the FULL send leaves it alone. */
    uint32_t idle = 0;
    (void)ipc_endpoint_create(ctx, &idle);
    park_recv(ctx, idle, t);

    g_yield_calls = 0;
    g_wake_calls = 0;
    CHECK(ksend(ep, 99u) == IPC_ERR_FULL, "the send is refused");
    CHECK(g_yield_calls == 0, "a refused send never blocks — there is no back pressure");
    CHECK(g_wake_calls == 0, "and never wakes anybody");
    CHECK(waiters_on(idle, all, 1) == 1, "the unrelated waiter is untouched");

    ipc_endpoints_release_owner(ctx);
}

/* A receiver can only park while the queue is empty, so "parked receiver plus a
 * full queue" is reachable only by filling the queue behind its back. That is
 * exactly what a burst of senders does on SMP, and the wake must fire once — on
 * the send that made the endpoint readable — and not again per message. */
static void test_a_burst_wakes_the_parked_receiver_once_and_fills_the_queue(void) {
    uint32_t ctx = fresh_ctx();
    uint32_t ep = 0;
    (void)ipc_endpoint_create(ctx, &ep);
    reset_threads();
    thread_t* t = thread_get(1);
    thread_t* all[1] = {t};
    park_recv(ctx, ep, t);

    g_wake_calls = 0;
    int all_sent = 1;
    for (uint32_t i = 0; i < IPC_QUEUE_DEPTH; ++i) {
        if (ksend(ep, i) != IPC_OK) {
            all_sent = 0;
        }
    }
    CHECK(all_sent, "the whole burst is accepted");
    CHECK(count_of(ep) == IPC_QUEUE_DEPTH, "the queue is full");
    CHECK(g_wake_calls == 1, "the receiver is woken once, by the first message, not per message");
    CHECK(waiters_on(ep, all, 1) == 0, "and is no longer parked");

    /* The woken receiver drains a full queue normally. */
    ipc_message_t got;
    g_current_tid = t->tid;
    CHECK(ipc_recv_blocking_for(ctx, ep, &got) == IPC_OK && got.arg0 == 0u,
          "the woken receiver takes the head of a full queue");
    CHECK(ksend(ep, 99u) == IPC_OK, "and the freed slot is immediately usable");

    ipc_endpoints_release_owner(ctx);
}

static void test_every_message_bit_survives_the_queue(void) {
    uint32_t ctx = fresh_ctx();
    uint32_t ep = 0;
    (void)ipc_endpoint_create(ctx, &ep);
    ipc_message_t m;
    memset(&m, 0xFF, sizeof(m));
    m.source = IPC_ENDPOINT_NONE;
    CHECK(ipc_send(ep, &m) == IPC_OK, "an all-ones message is accepted");
    ipc_message_t got;
    memset(&got, 0, sizeof(got));
    CHECK(ipc_recv(ep, &got) == IPC_OK, "and comes back");
    CHECK(got.type == 0xFFFFFFFFu && got.request_id == 0xFFFFFFFFu && got.arg0 == 0xFFFFFFFFu &&
              got.arg1 == 0xFFFFFFFFu && got.arg2 == 0xFFFFFFFFu && got.arg3 == 0xFFFFFFFFu,
          "with every payload field intact");
    CHECK(got.source == IPC_ENDPOINT_NONE, "the source is carried through verbatim");
    CHECK(got.destination == ep, "only destination is rewritten");
    ipc_endpoints_release_owner(ctx);
}

/* ------------------------------------------------- endpoint table and ids */

static void test_the_table_grows_past_one_chunk(void) {
    uint32_t ctx = fresh_ctx();
    enum { N = 50 };
    uint32_t ids[N];
    int ok = 1;
    for (int i = 0; i < N; ++i) {
        ids[i] = 0;
        if (ipc_endpoint_create(ctx, &ids[i]) != IPC_OK) {
            ok = 0;
        }
    }
    CHECK(ok, "the table grows well past IPC_ENDPOINT_TABLE_CHUNK");

    int distinct = 1, resolvable = 1;
    for (int i = 0; i < N; ++i) {
        uint32_t owner = 0;
        if (ipc_endpoint_owner(ids[i], &owner) != IPC_OK || owner != ctx) {
            resolvable = 0;
        }
        for (int j = i + 1; j < N; ++j) {
            if (ids[i] == ids[j]) {
                distinct = 0;
            }
        }
    }
    CHECK(distinct, "every id is distinct across chunks");
    CHECK(resolvable, "every endpoint resolves after the table has grown");

    /* Traffic on an endpoint in a later chunk must not disturb an earlier one. */
    CHECK(ksend(ids[N - 1], 7u) == IPC_OK, "a send to the last endpoint");
    CHECK(count_of(ids[0]) == 0, "does not land on the first");
    CHECK(count_of(ids[N - 1]) == 1, "it lands where it was addressed");

    ipc_endpoints_release_owner(ctx);
}

static void test_freed_slots_are_reused_without_disturbing_neighbours(void) {
    uint32_t keep_ctx = fresh_ctx();
    uint32_t drop_ctx = fresh_ctx();
    uint32_t keep[4] = {0, 0, 0, 0};
    uint32_t drop[4] = {0, 0, 0, 0};
    /* Interleave so the freed slots sit between live ones inside a chunk. */
    for (int i = 0; i < 4; ++i) {
        (void)ipc_endpoint_create(keep_ctx, &keep[i]);
        (void)ipc_endpoint_create(drop_ctx, &drop[i]);
    }
    for (int i = 0; i < 4; ++i) {
        (void)ksend(keep[i], (uint32_t)i);
    }

    ipc_endpoints_release_owner(drop_ctx);

    uint32_t fresh[4] = {0, 0, 0, 0};
    int ok = 1;
    for (int i = 0; i < 4; ++i) {
        if (ipc_endpoint_create(drop_ctx, &fresh[i]) != IPC_OK) {
            ok = 0;
        }
    }
    CHECK(ok, "the freed slots are handed out again");

    int intact = 1;
    for (int i = 0; i < 4; ++i) {
        ipc_message_t got;
        if (count_of(keep[i]) != 1 || ipc_recv(keep[i], &got) != IPC_OK ||
            got.arg0 != (uint32_t)i) {
            intact = 0;
        }
        if (count_of(fresh[i]) != 0) {
            intact = 0; /* a recycled slot must start empty */
        }
    }
    CHECK(intact, "neighbouring live endpoints keep their queues, recycled ones start clean");

    ipc_endpoints_release_owner(keep_ctx);
    ipc_endpoints_release_owner(drop_ctx);
}

/* The id counter wraps to 1 at IPC_ENDPOINT_NONE. Without a skip, the wrapped
 * id collides with a live endpoint and ipc_endpoint_get — which returns the
 * FIRST match — hands the newcomer's traffic to the older endpoint. */
static void test_a_wrapped_id_never_collides_with_a_live_endpoint(void) {
    uint32_t ctx = fresh_ctx();
    uint32_t low = 0;
    ipc_test_set_next_endpoint_id(1u, 0);
    CHECK(ipc_endpoint_create(ctx, &low) == IPC_OK, "an endpoint takes the low id");
    CHECK(low == 1u, "id 1, as seeded");

    /* Drive the counter to the wrap point and over it. */
    ipc_test_set_next_endpoint_id(IPC_ENDPOINT_NONE - 1u, 0);
    uint32_t last = 0, wrapped = 0;
    CHECK(ipc_endpoint_create(ctx, &last) == IPC_OK, "the last pre-wrap id is issued");
    CHECK(ipc_endpoint_create(ctx, &wrapped) == IPC_OK, "the next create wraps");
    CHECK(wrapped != low, "the wrapped id skips the live endpoint holding id 1");
    CHECK(wrapped != IPC_ENDPOINT_NONE && wrapped != 0, "and is never a reserved value");

    /* Prove routing is unambiguous: traffic for each lands only on that one. */
    CHECK(ksend(wrapped, 42u) == IPC_OK, "a send to the wrapped endpoint");
    CHECK(count_of(low) == 0, "does not land on the endpoint it could have collided with");
    CHECK(count_of(wrapped) == 1, "it lands on the intended endpoint");

    ipc_endpoints_release_owner(ctx);
    /* Rewind the counter for whatever runs next, but leave the wrapped flag SET.
     * idtable_alloc_id (src/shared/idtable.c) scans for a live collision only
     * once that flag is on, so clearing it here would hand the next case low ids
     * with no collision check, and an endpoint still alive at such an id would
     * gain a second, ambiguous owner. The flag is never cleared in production
     * either; the randomized case order makes the difference observable. */
    ipc_test_set_next_endpoint_id(1u, 1);
}

static void test_endpoint_creation_reports_allocation_failure(void) {
    /* With allocation failing, creation succeeds only while recycled slots are
     * left in the chunks already allocated; the first create that needs a new
     * chunk must report FULL rather than hand back a bad handle.
     *
     * Spread across contexts, because IPC_ERR_FULL has two causes and one
     * context alone can only reach the other one: it hits its own quota at
     * IPC_ENDPOINT_PER_CONTEXT_MAX long before the allocator runs dry. Moving to
     * a new context every time the quota is reached keeps the allocator as the
     * thing under test. Everything created here is released below. */
    uint32_t ctxs[64];
    uint32_t ctx_count = 0;
    uint32_t per_ctx = 0;
    int saw_full = 0;
    uint32_t created = 0;

    ctxs[ctx_count++] = fresh_ctx();
    g_malloc_fail = 1;
    for (uint32_t i = 0; i < 4096u; ++i) {
        uint32_t id = 0xFFFFFFFFu;
        if (per_ctx >= IPC_ENDPOINT_PER_CONTEXT_MAX && ctx_count < 64u) {
            ctxs[ctx_count++] = fresh_ctx();
            per_ctx = 0;
        }
        int rc = ipc_endpoint_create(ctxs[ctx_count - 1u], &id);
        if (rc == IPC_ERR_FULL) {
            saw_full = 1;
            CHECK(id == 0xFFFFFFFFu, "a failed create does not write the out-param");
            break;
        }
        if (rc != IPC_OK) {
            break;
        }
        created++;
        per_ctx++;
    }
    g_malloc_fail = 0;
    CHECK(saw_full, "an allocation failure surfaces as IPC_ERR_FULL, not a crash or a bad handle");
    CHECK(created < 4096u, "the loop terminated on the failure, not on its bound");

    /* And the table is still usable once allocation recovers. A fresh context,
     * so this asks about the allocator rather than about a quota. */
    for (uint32_t i = 0; i < ctx_count; ++i) {
        ipc_endpoints_release_owner(ctxs[i]);
    }
    uint32_t recovered_ctx = fresh_ctx();
    uint32_t after = 0;
    CHECK(ipc_endpoint_create(recovered_ctx, &after) == IPC_OK, "the table recovers");
    ipc_endpoints_release_owner(recovered_ctx);
}

/* ------------------------------------------------- notification counters */

static void test_the_notification_counter_saturates(void) {
    uint32_t ctx = fresh_ctx();
    uint32_t ep = 0;
    CHECK(ipc_notification_create(ctx, &ep) == IPC_OK, "the notification endpoint is created");

    CHECK(ipc_test_set_notify_count(ep, UINT32_MAX) == IPC_OK, "seed the counter at the ceiling");
    CHECK(ipc_notify_from(ctx, ep) == IPC_OK, "a notify at the ceiling still succeeds");
    CHECK(ipc_wait_for(ctx, ep) == IPC_OK, "and the counter did not wrap to zero");

    CHECK(ipc_test_set_notify_count(ep, 1u) == IPC_OK, "seed the counter at one");
    CHECK(ipc_wait_for(ctx, ep) == IPC_OK, "the single signal is consumed");
    CHECK(ipc_wait_for(ctx, ep) == IPC_EMPTY, "and the counter stops at zero");

    ipc_endpoints_release_owner(ctx);
}

static void test_interleaved_notify_and_wait_keep_an_exact_count(void) {
    uint32_t ctx = fresh_ctx();
    uint32_t ep = 0;
    CHECK(ipc_notification_create(ctx, &ep) == IPC_OK, "the notification endpoint is created");
    uint32_t expected = 0;
    int ok = 1;
    /* A deterministic but irregular interleaving. */
    for (uint32_t i = 0; i < 500u; ++i) {
        if ((i % 3u) != 2u) {
            if (ipc_notify_from(ctx, ep) != IPC_OK) {
                ok = 0;
            }
            expected++;
        } else {
            int rc = ipc_wait_for(ctx, ep);
            if (expected > 0) {
                if (rc != IPC_OK) {
                    ok = 0;
                }
                expected--;
            } else if (rc != IPC_EMPTY) {
                ok = 0;
            }
        }
    }
    CHECK(ok, "every notify/wait pair agrees over 500 interleaved operations");
    uint32_t drained = 0;
    while (ipc_wait_for(ctx, ep) == IPC_OK) {
        drained++;
        if (drained > 1000u) {
            break;
        }
    }
    CHECK(drained == expected, "the final count matches exactly");
    ipc_endpoints_release_owner(ctx);
}

static void test_release_invalidates_a_signalled_notification(void) {
    uint32_t ctx = fresh_ctx();
    uint32_t ep = 0;
    CHECK(ipc_notification_create(ctx, &ep) == IPC_OK, "the notification endpoint is created");
    CHECK(ipc_notify_from(ctx, ep) == IPC_OK, "a pending signal exists");
    ipc_endpoints_release_owner(ctx);
    CHECK(ipc_wait_for(ctx, ep) == IPC_ERR_NOENT,
          "the released endpoint is gone, pending signal and all");
    CHECK(ipc_notify_from(ctx, ep) == IPC_ERR_NOENT, "and cannot be signalled again");
}

/* --------------------------------------------------- more select coverage */

static void test_select_add_reports_a_failed_watcher_registration(void) {
    uint32_t ctx = fresh_ctx();
    uint32_t sel = 0, ep = 0;
    (void)ipc_endpoint_create(ctx, &ep);
    (void)ipc_select_create(ctx, &sel);

    g_malloc_fail = 1;
    int rc = ipc_select_add(sel, ep, ctx);
    g_malloc_fail = 0;
    CHECK(rc != IPC_OK, "a watcher that could not be registered is not reported as success");

    /* The whole point: a set that reports OK must actually be signalled. */
    CHECK(ipc_select_add(sel, ep, ctx) == IPC_OK, "the retry succeeds once allocation recovers");
    CHECK(ksend(ep, 1u) == IPC_OK, "a message arrives");
    uint32_t ready = 0;
    CHECK(ipc_select_wait(sel, ctx, &ready, 0) == IPC_OK && ready == ep,
          "and the set really is watching");

    ipc_select_destroy(sel, ctx);
    ipc_endpoints_release_owner(ctx);
}

/* A duplicate add is a no-op: the endpoint is already watched, so the set must
 * not gain a second watcher or spend a second of its eight slots. Refusing
 * would be wrong too -- callers build a set from several handles that can
 * legitimately coincide, and failing a harmless call would break them at
 * startup. */
static void test_adding_the_same_endpoint_twice_is_a_no_op(void) {
    uint32_t ctx = fresh_ctx();
    uint32_t sel = 0, ep = 0;
    (void)ipc_endpoint_create(ctx, &ep);
    (void)ipc_select_create(ctx, &sel);
    CHECK(ipc_select_add(sel, ep, ctx) == IPC_OK, "first add");
    CHECK(ipc_select_add(sel, ep, ctx) == IPC_OK, "a duplicate add reports success");
    CHECK(ipc_select_add(sel, ep, ctx) == IPC_OK, "and stays idempotent however often it repeats");
    reset_threads();

    /* Seven more fit: the duplicates cost nothing. */
    uint32_t filler = 0;
    int fit = 0;
    for (uint32_t i = 0; i < IPC_SELECT_EPS_MAX; ++i) {
        (void)ipc_endpoint_create(ctx, &filler);
        if (ipc_select_add(sel, filler, ctx) != IPC_OK) {
            break;
        }
        fit++;
    }
    CHECK(fit == (int)IPC_SELECT_EPS_MAX - 1, "a duplicate consumes no watch slot");

    /* Re-adding an endpoint the set already watches must work even when the
     * set is full -- there is nothing to allocate. */
    CHECK(ipc_select_add(sel, ep, ctx) == IPC_OK, "a duplicate is still accepted on a full set");

    /* And the endpoint is watched exactly once, so one message is one message:
     * a second registration would leave the set ready again after the single
     * message is drained. The slot accounting above proves the dedupe on the
     * inside; this pins the behaviour the caller sees. */
    CHECK(ksend(ep, 1u) == IPC_OK, "one message arrives on the endpoint");
    uint32_t ready = 0;
    CHECK(ipc_select_wait(sel, ctx, &ready, 0) == IPC_OK && ready == ep,
          "the set reports it ready");
    CHECK(count_of(ep) == 1, "with a single message actually queued");
    ipc_message_t got;
    CHECK(ipc_recv_for(ctx, ep, &got) == IPC_OK && got.arg0 == 1u, "which the caller drains");
    CHECK(ipc_select_recv(sel, ctx, &ready, &got, 0) == IPC_EMPTY,
          "after which nothing is ready, not one report per registration");

    /* Destroy must clear BOTH entries. A surviving one would point at a table
     * slot the next service gets handed. */
    ipc_select_destroy(sel, ctx);
    uint32_t next = 0;
    CHECK(ipc_select_create(ctx, &next) == IPC_OK, "a new set is created");
    CHECK(next != sel, "with a fresh id, so a surviving entry cannot be reached by handle");
    reset_threads();
    CHECK(ksend(ep, 2u) == IPC_OK, "a message arrives on the old endpoint");
    ready = 0xAAu;
    CHECK(ipc_select_wait(next, ctx, &ready, 0) == IPC_EMPTY,
          "no leftover watcher signals the set that inherited the slot");

    ipc_select_destroy(next, ctx);
    ipc_endpoints_release_owner(ctx);
}

/* listen() is the convenience wrapper most services use, so a caller that
 * passes the same endpoint twice -- easy to do when the reply and event
 * endpoints turn out to be the same handle -- must behave like two explicit
 * adds rather than failing or double-reporting. */
static void test_listen_tolerates_a_repeated_endpoint(void) {
    uint32_t ctx = fresh_ctx();
    uint32_t a = 0, b = 0, sel = 0;
    (void)ipc_endpoint_create(ctx, &a);
    (void)ipc_endpoint_create(ctx, &b);
    reset_threads();

    CHECK(ipc_select_listen(ctx, (uint32_t[]){a, b, a}, 3, &sel) == IPC_OK,
          "listen accepts a repeated endpoint");

    /* The repeat is deduplicated, so the set spent two slots and not three:
     * IPC_SELECT_EPS_MAX - 2 more still fit. */
    uint32_t filler = 0;
    int fit = 0;
    for (uint32_t i = 0; i < IPC_SELECT_EPS_MAX; ++i) {
        (void)ipc_endpoint_create(ctx, &filler);
        if (ipc_select_add(sel, filler, ctx) != IPC_OK) {
            break;
        }
        fit++;
    }
    CHECK(fit == (int)IPC_SELECT_EPS_MAX - 2, "the repeated endpoint cost one slot, not two");

    CHECK(ksend(a, 5u) == IPC_OK, "a message arrives on the repeated endpoint");
    uint32_t ready = 0;
    ipc_message_t got;
    CHECK(ipc_select_recv(sel, ctx, &ready, &got, 0) == IPC_OK && ready == a,
          "the set reports it ready");
    CHECK(ipc_select_recv(sel, ctx, &ready, &got, 0) == IPC_EMPTY,
          "and the one message is one message, not one per registration");

    /* The endpoint that was NOT repeated still works — the duplicate did not
     * displace it. */
    CHECK(ksend(b, 6u) == IPC_OK, "a message arrives on the other endpoint");
    CHECK(ipc_select_wait(sel, ctx, &ready, 0) == IPC_OK && ready == b,
          "which is still watched too");

    ipc_select_destroy(sel, ctx);
    ipc_endpoints_release_owner(ctx);
}

/* sched_event_wait unlinks a thread from its current wait list before adding
 * it again. Re-blocking on the endpoint you are ALREADY parked on is that
 * unlink and add against the SAME list -- get it wrong and the list head is
 * rewired around the node, silently dropping every waiter queued behind it. */
static void test_re_blocking_on_the_same_endpoint_keeps_the_wait_list_intact(void) {
    uint32_t ctx = fresh_ctx();
    uint32_t ep = 0;
    (void)ipc_endpoint_create(ctx, &ep);
    reset_threads();
    thread_t* a = thread_get(1);
    thread_t* b = thread_get(2);
    thread_t* both[2] = {a, b};

    park_recv(ctx, ep, a);
    park_recv(ctx, ep, b);
    CHECK(waiters_on(ep, both, 2) == 2, "two receivers are parked");

    park_recv(ctx, ep, a); /* a re-blocks on the list it is already in */
    CHECK(waiters_on(ep, both, 2) == 2, "both are still parked after the re-block");

    g_wake_calls = 0;
    CHECK(ksend(ep, 1u) == IPC_OK, "a message arrives");
    CHECK(g_wake_calls == 1, "exactly one waiter is woken");
    CHECK(ksend(ep, 2u) == IPC_OK, "and another");
    CHECK(g_wake_calls == 2, "waking the second — neither was lost from the list");
    CHECK(waiters_on(ep, both, 2) == 0, "the list drains completely");

    /* A third send must find the list genuinely empty, not a stale node. */
    CHECK(ksend(ep, 3u) == IPC_OK, "a third message arrives");
    CHECK(g_wake_calls == 2, "and wakes nobody — no duplicate entry survived");

    ipc_endpoints_release_owner(ctx);
}

static void test_two_sets_watching_one_endpoint_are_both_signalled(void) {
    uint32_t ctx = fresh_ctx();
    uint32_t ep = 0, s1 = 0, s2 = 0;
    (void)ipc_endpoint_create(ctx, &ep);
    (void)ipc_select_listen(ctx, &ep, 1, &s1);
    (void)ipc_select_listen(ctx, &ep, 1, &s2);
    reset_threads();

    CHECK(ksend(ep, 1u) == IPC_OK, "one message arrives");
    uint32_t r1 = 0, r2 = 0;
    CHECK(ipc_select_wait(s1, ctx, &r1, 0) == IPC_OK && r1 == ep, "the first set is signalled");
    CHECK(ipc_select_wait(s2, ctx, &r2, 0) == IPC_OK && r2 == ep, "and so is the second");
    CHECK(g_yield_calls == 0, "neither had to block");

    ipc_select_destroy(s1, ctx);
    ipc_select_destroy(s2, ctx);
    ipc_endpoints_release_owner(ctx);
}

/* Regression: 2026-12-04-cli-idle-stale-latch -- an endpoint watched by two
 * sets latches both on every send, and the message is drained through one of
 * them. The other set's latch then names an endpoint that holds nothing, and
 * its next wait reported that endpoint ready without blocking. The CLI watches
 * its vt endpoint from a reply set and an idle set: every READ_REQ reply re-armed
 * the idle latch, so the idle wait never parked and the shell traded READ_REQ /
 * RESP pairs with the vt at full dispatch rate (~8,500 per second under HVF),
 * starving everything else on a single CPU. */
static void test_a_latch_drained_through_another_set_does_not_report_ready(void) {
    uint32_t ctx = fresh_ctx();
    uint32_t ep = 0, reply_set = 0, idle_set = 0;
    (void)ipc_endpoint_create(ctx, &ep);
    (void)ipc_select_listen(ctx, &ep, 1, &reply_set);
    (void)ipc_select_listen(ctx, &ep, 1, &idle_set);
    reset_threads();

    CHECK(ksend(ep, 1u) == IPC_OK, "a reply arrives, signalling both sets");
    uint32_t ready = 0;
    CHECK(ipc_select_wait(reply_set, ctx, &ready, 0) == IPC_OK && ready == ep,
          "the reply set reports it");
    ipc_message_t got;
    CHECK(ipc_recv_for(ctx, ep, &got) == IPC_OK, "and the reply is taken");

    ready = 0xAAu;
    CHECK(ipc_select_wait(idle_set, ctx, &ready, 0) == IPC_EMPTY,
          "the idle set does not report the drained endpoint ready");
    CHECK(g_yield_calls == 1, "its wait blocks instead of returning at once");

    ipc_select_destroy(reply_set, ctx);
    ipc_select_destroy(idle_set, ctx);
    ipc_endpoints_release_owner(ctx);
}

static void test_a_full_set_reports_each_of_its_endpoints(void) {
    uint32_t ctx = fresh_ctx();
    uint32_t eps[IPC_SELECT_EPS_MAX];
    uint32_t sel = 0;
    for (uint32_t i = 0; i < IPC_SELECT_EPS_MAX; ++i) {
        eps[i] = 0;
        (void)ipc_endpoint_create(ctx, &eps[i]);
    }
    CHECK(ipc_select_listen(ctx, eps, IPC_SELECT_EPS_MAX, &sel) == IPC_OK,
          "a set watching the maximum number of endpoints");

    int ok = 1;
    for (uint32_t i = 0; i < IPC_SELECT_EPS_MAX; ++i) {
        uint32_t ready = 0;
        ipc_message_t got;
        if (ksend(eps[i], i) != IPC_OK) {
            ok = 0;
        }
        if (ipc_select_recv(sel, ctx, &ready, &got, 0) != IPC_OK || ready != eps[i] ||
            got.arg0 != i) {
            ok = 0;
        }
    }
    CHECK(ok, "each endpoint in turn is reported by id with its own message");

    ipc_select_destroy(sel, ctx);
    ipc_endpoints_release_owner(ctx);
}

/* ready_ep is a single latch, so two sends before a wait collapse to one
 * signal. Readiness is a property of the queues, not of that latch: a wait
 * reports every endpoint that still holds a message, one wait at a time, so the
 * collapsed signal costs a report but strands nothing.
 *
 * Regression: 2026-08-17-select-edge-triggered-wedge — the latch used to be the
 * only readiness source, so the collapsed send was invisible until an unrelated
 * later send re-armed the set. Boot wedged with fs-fat parked on a select whose
 * fs endpoint held fs-manager's queued request (CI run 32009665809). */
static void test_a_collapsed_latch_still_reports_every_ready_endpoint(void) {
    uint32_t ctx = fresh_ctx();
    uint32_t a = 0, b = 0, sel = 0;
    (void)ipc_endpoint_create(ctx, &a);
    (void)ipc_endpoint_create(ctx, &b);
    (void)ipc_select_listen(ctx, (uint32_t[]){a, b}, 2, &sel);
    reset_threads();

    CHECK(ksend(a, 1u) == IPC_OK, "the first endpoint gets a message");
    CHECK(ksend(b, 2u) == IPC_OK, "then the second");

    /* Drain the way a reactor does: wait, receive the endpoint named, repeat.
     * Both messages must come out without the loop ever re-polling by hand. */
    uint32_t seen_a = 0, seen_b = 0;
    for (int i = 0; i < 2; ++i) {
        uint32_t ready = IPC_ENDPOINT_NONE;
        ipc_message_t got;
        if (ipc_select_recv(sel, ctx, &ready, &got, 0) != IPC_OK) {
            break;
        }
        if (ready == a && got.arg0 == 1u) {
            seen_a++;
        }
        if (ready == b && got.arg0 == 2u) {
            seen_b++;
        }
    }
    CHECK(seen_a == 1, "the collapsed signal's message is still delivered");
    CHECK(seen_b == 1, "as is the one that overwrote the latch");

    /* A drained set can still hand back the stale latch once -- the "message
     * already taken by a racing waiter" case the contract names -- and the
     * receive behind it answers IPC_EMPTY rather than looping. */
    uint32_t ready = IPC_ENDPOINT_NONE;
    ipc_message_t none;
    CHECK(ipc_select_recv(sel, ctx, &ready, &none, 0) == IPC_EMPTY,
          "and a drained set yields nothing");

    ipc_select_destroy(sel, ctx);
    ipc_endpoints_release_owner(ctx);
}

/* A send that lands before ipc_select_add registers the watcher raises no
 * signal for the set, because the set does not exist as far as that endpoint is
 * concerned yet. The window is wide and routinely open: a service publishes its
 * endpoint, announces itself ready, and only then builds its reactor's set, so
 * a peer's first request can arrive in between.
 *
 * Regression: 2026-08-17-select-edge-triggered-wedge — such a message was
 * unreachable for the life of the set, which is how a boot wedged with a
 * message queued on a watched endpoint and its owner parked. */
static void test_select_reports_a_message_queued_before_the_watch(void) {
    uint32_t ctx = fresh_ctx();
    uint32_t ep = 0, sel = 0;
    CHECK(ipc_endpoint_create(ctx, &ep) == IPC_OK, "an endpoint is created");
    CHECK(ksend(ep, 42u) == IPC_OK, "a peer sends to it before anyone watches it");
    reset_threads();

    CHECK(ipc_select_create(ctx, &sel) == IPC_OK, "the owner then builds its set");
    CHECK(ipc_select_add(sel, ep, ctx) == IPC_OK, "and adds the endpoint");

    uint32_t ready = IPC_ENDPOINT_NONE;
    ipc_message_t got;
    CHECK(ipc_select_recv(sel, ctx, &ready, &got, 0) == IPC_OK,
          "the already-queued message is reachable, not stranded");
    CHECK(ready == ep, "and is reported against the endpoint holding it");
    CHECK(got.arg0 == 42u, "with its payload intact");

    ipc_select_destroy(sel, ctx);
    ipc_endpoints_release_owner(ctx);
}

/* A notification raised before the watch is registered is readiness too: the
 * counter is the endpoint's queue equivalent, and a set that ignored it would
 * park with notifications pending exactly as it would with messages. */
static void test_select_reports_a_notification_raised_before_the_watch(void) {
    uint32_t ctx = fresh_ctx();
    uint32_t note = 0, sel = 0;
    CHECK(ipc_notification_create(ctx, &note) == IPC_OK, "a notification endpoint is created");
    CHECK(ipc_notify_from(ctx, note) == IPC_OK, "and raised before anyone watches it");
    reset_threads();

    CHECK(ipc_select_listen(ctx, &note, 1, &sel) == IPC_OK, "the owner then watches it");
    uint32_t ready = IPC_ENDPOINT_NONE;
    CHECK(ipc_select_wait(sel, ctx, &ready, 0) == IPC_OK, "the pending notification is reported");
    CHECK(ready == note, "naming the endpoint it is pending on");
    CHECK(ipc_wait_for(ctx, note) == IPC_OK, "and the notification is still there to consume");
    CHECK(ipc_select_wait(sel, ctx, &ready, 0) == IPC_EMPTY,
          "once consumed the set reports nothing ready");

    ipc_select_destroy(sel, ctx);
    ipc_endpoints_release_owner(ctx);
}

/* Readiness rotates: an endpoint that stays readable must not monopolise every
 * report and starve the set's other endpoints. A reactor consuming one message
 * per wait would otherwise never reach its second endpoint while the first is
 * busy. */
static void test_select_rotates_between_ready_endpoints(void) {
    uint32_t ctx = fresh_ctx();
    uint32_t a = 0, b = 0, sel = 0;
    (void)ipc_endpoint_create(ctx, &a);
    (void)ipc_endpoint_create(ctx, &b);
    (void)ipc_select_listen(ctx, (uint32_t[]){a, b}, 2, &sel);
    reset_threads();

    /* `a` is kept permanently readable and is the last writer of the latch, so
     * only rotation can ever surface `b`. */
    CHECK(ksend(b, 2u) == IPC_OK, "the quiet endpoint has one message");
    CHECK(ksend(a, 1u) == IPC_OK, "the busy endpoint has a message");
    CHECK(ksend(a, 1u) == IPC_OK, "and another behind it");

    int saw_b = 0;
    for (int i = 0; i < 3; ++i) {
        uint32_t ready = IPC_ENDPOINT_NONE;
        ipc_message_t got;
        if (ipc_select_recv(sel, ctx, &ready, &got, 0) != IPC_OK) {
            break;
        }
        if (ready == b) {
            saw_b = 1;
        }
        (void)ksend(a, 1u); /* keep `a` readable throughout */
    }
    CHECK(saw_b, "the quiet endpoint is reported even while the busy one stays readable");

    ipc_select_destroy(sel, ctx);
    ipc_endpoints_release_owner(ctx);
}

/* The set owner, not the endpoint owner, is what select_recv runs as. A
 * kernel-owned set may therefore drain another context's endpoint. The
 * converse -- a set whose owner does NOT own the endpoint -- is the
 * "select_recv(endpoint not owned)" row of the error contract. */
static void test_a_kernel_owned_set_may_drain_another_contexts_endpoint(void) {
    uint32_t owner = fresh_ctx();
    uint32_t ep = 0, sel = 0;
    (void)ipc_endpoint_create(owner, &ep);
    /* A kernel-owned set may watch another context's endpoint, but the recv
     * that follows runs as that set's owner. */
    (void)ipc_select_listen(IPC_CONTEXT_KERNEL, &ep, 1, &sel);
    CHECK(ksend(ep, 1u) == IPC_OK, "a message arrives");

    uint32_t ready = 0;
    ipc_message_t got;
    CHECK(ipc_select_recv(sel, IPC_CONTEXT_KERNEL, &ready, &got, 0) == IPC_OK,
          "the kernel owner may drain it");
    CHECK(ready == ep, "from the right endpoint");

    ipc_select_destroy(sel, IPC_CONTEXT_KERNEL);
    ipc_endpoints_release_owner(owner);
}

/* Every endpoint the set watches belongs to a context that dies; the set's own
 * owner lives on, so the set does too. */
static void test_a_set_survives_its_owner_losing_every_endpoint(void) {
    uint32_t ctx = fresh_ctx();
    uint32_t dying = fresh_ctx();
    uint32_t ep = 0, sel = 0;
    (void)ipc_endpoint_create(dying, &ep);
    (void)ipc_select_listen(ctx, &ep, 1, &sel);
    reset_threads();

    ipc_endpoints_release_owner(dying);

    uint32_t ready = 0xAAu;
    CHECK(ipc_select_wait(sel, ctx, &ready, 0) == IPC_EMPTY,
          "a set whose endpoints are gone reports nothing ready rather than a stale id");
    ipc_message_t got;
    CHECK(ipc_select_recv(sel, ctx, &ready, &got, 0) == IPC_EMPTY, "and select_recv agrees");
    ipc_select_destroy(sel, ctx); /* must not fault on the dead endpoint ids */
    CHECK(1, "destroying a set holding dead endpoint ids is safe");
}

static void test_select_destroy_is_idempotent(void) {
    uint32_t ctx = fresh_ctx();
    uint32_t sel = 0, ep = 0;
    (void)ipc_endpoint_create(ctx, &ep);
    (void)ipc_select_listen(ctx, &ep, 1, &sel);
    ipc_select_destroy(sel, ctx);
    ipc_select_destroy(sel, ctx); /* second one must be a no-op, not a double free */
    CHECK(1, "a repeated destroy is a no-op");

    /* And the slot really is free, not double-released into some bad state. */
    uint32_t again = 0;
    CHECK(ipc_select_create(ctx, &again) == IPC_OK, "the table is still usable");
    CHECK(again != sel, "and hands out a fresh id, not the destroyed one");
    ipc_select_destroy(again, ctx);
    ipc_endpoints_release_owner(ctx);
}

static void test_listen_cleans_up_when_an_add_fails_midway(void) {
    uint32_t ctx = fresh_ctx();
    uint32_t eps[3] = {0, 0, 0};
    (void)ipc_endpoint_create(ctx, &eps[0]);
    (void)ipc_endpoint_create(ctx, &eps[2]);
    /* Slot 1 is a live endpoint whose watcher registration is made to fail. */
    (void)ipc_endpoint_create(ctx, &eps[1]);

    uint32_t sel = 0;
    g_malloc_fail = 1;
    int rc = ipc_select_listen(ctx, eps, 3, &sel);
    g_malloc_fail = 0;
    CHECK(rc != IPC_OK, "the partial listen fails");

    /* Ids are never reissued, so "did it leak?" is answered by the QUOTA rather
     * than by which id comes back next: a half-built set still holding a place
     * would leave the context one short of its allowance. */
    uint32_t held[IPC_SELECT_PER_CONTEXT_MAX];
    uint32_t n = 0;
    while (n < IPC_SELECT_PER_CONTEXT_MAX) {
        uint32_t id = 0;
        if (ipc_select_create(ctx, &id) != IPC_OK) {
            break;
        }
        held[n++] = id;
    }
    CHECK(n == IPC_SELECT_PER_CONTEXT_MAX, "the half-built set was destroyed, not leaked");
    for (uint32_t i = 0; i < n; ++i) {
        ipc_select_destroy(held[i], ctx);
    }
    ipc_endpoints_release_owner(ctx);
}

/* ------------------------------------------------------------- timeouts */

static uint64_t g_observed_deadline;

static void hook_record_deadline(void) {
    thread_t* self = thread_get(g_current_tid);
    g_observed_deadline = self ? self->sched_timeout_tick : 0;
}

static void test_endpoint_wait_hands_the_timeout_through_unchanged(void) {
    uint32_t ctx = fresh_ctx();
    uint32_t ep = 0;
    (void)ipc_endpoint_create(ctx, &ep);
    reset_threads();

    g_observed_deadline = 0;
    g_yield_hook = hook_record_deadline;
    CHECK(ipc_endpoint_wait_for(ctx, ep, 250u) == IPC_OK, "the timed wait runs");
    CHECK(g_observed_deadline == g_now + 250u,
          "the caller's timeout reaches the scheduler unscaled and uncoerced");

    /* Zero means "forever", and must arm nothing. */
    g_observed_deadline = 0xFFFFu;
    g_yield_hook = hook_record_deadline;
    CHECK(ipc_endpoint_wait_for(ctx, ep, 0u) == IPC_OK, "the untimed wait runs");
    CHECK(g_observed_deadline == 0, "a zero timeout arms no deadline");

    ipc_endpoints_release_owner(ctx);
}

static void test_a_timed_select_wait_expires_as_empty(void) {
    uint32_t ctx = fresh_ctx();
    uint32_t ep = 0, sel = 0;
    (void)ipc_endpoint_create(ctx, &ep);
    (void)ipc_select_listen(ctx, &ep, 1, &sel);
    reset_threads();
    thread_t* t = thread_get(1);

    /* Park in the timed wait, then let the deadline pass. */
    g_park = 1;
    uint32_t ready = 0xAAu;
    int rc = ipc_select_wait(sel, ctx, &ready, 100u);
    g_park = 0;
    t->state = THREAD_STATE_BLOCKED;
    /* sched_event_wait disarms the deadline on resume, and the host stub's
     * immediate return from process_yield counts as one (see the MODELLING NOTE
     * at the top). Re-arm it so sched_timeout_check below sees a live deadline,
     * which is the state a genuinely parked thread would be in. */
    t->sched_timeout_tick = g_now + 100u;
    CHECK(rc == IPC_EMPTY, "the wait that has not been signalled reports EMPTY");
    CHECK(ready == 0xAAu, "and leaves the caller's out-param alone");

    g_now += 200u;
    g_wake_calls = 0;
    sched_timeout_check();
    CHECK(g_wake_calls == 1, "the expired deadline wakes the waiter");
    CHECK(t->pend_state == SCHED_PEND_TIMEOUT, "as a timeout, not a delivery");

    ipc_select_destroy(sel, ctx);
    ipc_endpoints_release_owner(ctx);
}

/* ------------------------------------------------------- the error contract
 *
 * Every value each entry point can return, enumerated in one table against the
 * precondition that produces it. The tests above assert codes incidentally,
 * while checking behaviour; this asserts the code IS the contract, so a
 * refactor that swaps PERM for INVALID -- or quietly turns a distinguishable
 * failure into a generic one -- fails here with the case named, rather than
 * passing because no test happened to look.
 *
 * The kernel wrappers (ipc_send/recv/notify/wait) are covered by their own
 * equivalence case rather than repeating every row twice.
 */

/* Handles nothing resolves: BAD_EP wherever a row needs an endpoint id that does
 * not exist, BAD_SEL a select id outside the table's range. Each c_* below makes
 * exactly one call under the precondition its name states and returns the raw
 * result code; the code it is expected to produce lives in the
 * test_error_code_contract table, not next to the call. */
#define BAD_EP 0x7FFFFFFFu
#define BAD_SEL 0xFFFFu

static struct {
    uint32_t ctx;          /* the acting context */
    uint32_t other;        /* a foreign context */
    uint32_t msg_ep;       /* MESSAGE, owned by ctx, empty */
    uint32_t note_ep;      /* NOTIFICATION, owned by ctx, unsignalled */
    uint32_t ready_ep;     /* MESSAGE, owned by ctx, one message queued */
    uint32_t full_ep;      /* MESSAGE, owned by ctx, queue at capacity */
    uint32_t foreign_ep;   /* MESSAGE, owned by other */
    uint32_t foreign_note; /* NOTIFICATION, owned by other */
    uint32_t sel;          /* select set owned by ctx, watching msg_ep */
} g_env;

static ipc_message_t g_scratch;

/* Names come from the generated vocabulary (abi/errors.yaml ->
 * wasmos_status_str), not a second hand-written table: ipc.h static-asserts
 * that ipc_result_t's values are the transport axis, so a local mapping here
 * would be a copy that could drift from the IDL. IPC_EMPTY is the one code
 * with no counterpart -- the axis is negative-on-error and has no "nothing was
 * waiting" value -- so it is the only special case. */
static const char* code_name(int rc) {
    if (rc == IPC_EMPTY) {
        return "IPC_EMPTY";
    }
    return wasmos_status_str((wasmos_status_t)rc);
}

/* --- creation ---------------------------------------------------------- */
static int c_create_null_out(void) {
    return ipc_endpoint_create(g_env.ctx, 0);
}
static int c_note_create_null_out(void) {
    return ipc_notification_create(g_env.ctx, 0);
}
static int c_create_ok(void) {
    uint32_t id = 0;
    return ipc_endpoint_create(g_env.ctx, &id);
}
static int c_note_create_ok(void) {
    uint32_t id = 0;
    return ipc_notification_create(g_env.ctx, &id);
}
/* Exhaust the backing allocator rather than the table: list_alloc only fails
 * when it must grow, so keep creating until it does. */
static int c_create_alloc_fail(void) {
    uint32_t junk = fresh_ctx();
    int rc = IPC_OK;
    g_malloc_fail = 1;
    for (uint32_t i = 0; i < 4096u && rc == IPC_OK; ++i) {
        uint32_t id = 0;
        rc = ipc_endpoint_create(junk, &id);
    }
    g_malloc_fail = 0;
    ipc_endpoints_release_owner(junk);
    return rc;
}
static int c_note_create_alloc_fail(void) {
    uint32_t junk = fresh_ctx();
    int rc = IPC_OK;
    g_malloc_fail = 1;
    for (uint32_t i = 0; i < 4096u && rc == IPC_OK; ++i) {
        uint32_t id = 0;
        rc = ipc_notification_create(junk, &id);
    }
    g_malloc_fail = 0;
    ipc_endpoints_release_owner(junk);
    return rc;
}

/* --- queries ----------------------------------------------------------- */
static int c_owner_unknown(void) {
    uint32_t o = 0;
    return ipc_endpoint_owner(BAD_EP, &o);
}
static int c_owner_reserved_zero(void) {
    uint32_t o = 0;
    return ipc_endpoint_owner(0, &o);
}
static int c_owner_reserved_none(void) {
    uint32_t o = 0;
    return ipc_endpoint_owner(IPC_ENDPOINT_NONE, &o);
}
static int c_owner_null_out(void) {
    return ipc_endpoint_owner(g_env.msg_ep, 0);
}
static int c_owner_ok(void) {
    uint32_t o = 0;
    return ipc_endpoint_owner(g_env.msg_ep, &o);
}
static int c_count_unknown(void) {
    uint32_t n = 0;
    return ipc_endpoint_count(BAD_EP, &n);
}
static int c_count_null_out(void) {
    return ipc_endpoint_count(g_env.msg_ep, 0);
}
static int c_count_ok(void) {
    uint32_t n = 0;
    return ipc_endpoint_count(g_env.msg_ep, &n);
}

/* --- send -------------------------------------------------------------- */
static ipc_message_t owned_msg(void) {
    ipc_message_t m = msg_of(g_env.msg_ep, 1u, 1u); /* source owned by ctx */
    return m;
}
static int c_send_null_message(void) {
    return ipc_send_from(g_env.ctx, g_env.msg_ep, 0);
}
static int c_send_unknown_dest(void) {
    ipc_message_t m = owned_msg();
    return ipc_send_from(g_env.ctx, BAD_EP, &m);
}
static int c_send_notification_dest(void) {
    ipc_message_t m = owned_msg();
    return ipc_send_from(g_env.ctx, g_env.note_ep, &m);
}
static int c_send_no_source(void) {
    ipc_message_t m = msg_of(IPC_ENDPOINT_NONE, 1u, 1u);
    return ipc_send_from(g_env.ctx, g_env.msg_ep, &m);
}
static int c_send_foreign_source(void) {
    ipc_message_t m = msg_of(g_env.foreign_ep, 1u, 1u);
    return ipc_send_from(g_env.ctx, g_env.msg_ep, &m);
}
static int c_send_unknown_source(void) {
    ipc_message_t m = msg_of(BAD_EP, 1u, 1u);
    return ipc_send_from(g_env.ctx, g_env.msg_ep, &m);
}
static int c_send_full(void) {
    ipc_message_t m = owned_msg();
    return ipc_send_from(g_env.ctx, g_env.full_ep, &m);
}
static int c_send_ok(void) {
    ipc_message_t m = owned_msg();
    return ipc_send_from(g_env.ctx, g_env.msg_ep, &m);
}
/* The requests a reply-reserving test server answers: what client_ask and
 * owned_msg send. Any other type is a reply or notice to the server. */
static int test_answers_request(uint32_t type) {
    return type == 0x203u || type == 1u;
}

/* The source is owed IPC_REPLIES_OWED_MAX reserved replies by a destination that
 * reserves its replies (docs/architecture/09-process-and-ipc.md, "Reserved
 * Replies"). */
static int c_send_reply_bound(void) {
    uint32_t server = 0;
    ipc_owed_t* held[IPC_REPLIES_OWED_MAX];
    ipc_message_t m = owned_msg();
    (void)ipc_endpoint_create(g_env.other, &server);
    (void)ipc_endpoint_reserve_replies(g_env.other, server, test_answers_request);
    for (uint32_t i = 0; i < IPC_REPLIES_OWED_MAX; ++i) {
        (void)ipc_reply_reserve(m.source, server, i, &held[i]);
    }
    int rc = ipc_send_from(g_env.ctx, server, &m);
    for (uint32_t i = 0; i < IPC_REPLIES_OWED_MAX; ++i) {
        ipc_owed_cancel(held[i]);
    }
    return rc;
}

/* --- non-blocking receive ---------------------------------------------- */
static int c_recv_null_out(void) {
    return ipc_recv_for(g_env.ctx, g_env.ready_ep, 0);
}
static int c_recv_unknown(void) {
    return ipc_recv_for(g_env.ctx, BAD_EP, &g_scratch);
}
static int c_recv_notification(void) {
    return ipc_recv_for(g_env.ctx, g_env.note_ep, &g_scratch);
}
static int c_recv_non_owner(void) {
    return ipc_recv_for(g_env.other, g_env.ready_ep, &g_scratch);
}
static int c_recv_empty(void) {
    return ipc_recv_for(g_env.ctx, g_env.msg_ep, &g_scratch);
}
static int c_recv_ok(void) {
    return ipc_recv_for(g_env.ctx, g_env.ready_ep, &g_scratch);
}

/* --- blocking receive --------------------------------------------------- */
static int c_brecv_null_out(void) {
    return ipc_recv_blocking_for(g_env.ctx, g_env.ready_ep, 0);
}
static int c_brecv_unknown(void) {
    return ipc_recv_blocking_for(g_env.ctx, BAD_EP, &g_scratch);
}
static int c_brecv_notification(void) {
    return ipc_recv_blocking_for(g_env.ctx, g_env.note_ep, &g_scratch);
}
static int c_brecv_non_owner(void) {
    return ipc_recv_blocking_for(g_env.other, g_env.ready_ep, &g_scratch);
}
static int c_brecv_spurious(void) {
    return ipc_recv_blocking_for(g_env.ctx, g_env.msg_ep, &g_scratch);
}
static int c_brecv_ok(void) {
    return ipc_recv_blocking_for(g_env.ctx, g_env.ready_ep, &g_scratch);
}
/* The endpoint vanishing while its receiver is parked: the post-wake re-lookup
 * fails, and that must be IPC_ERR_PEER_GONE rather than IPC_EMPTY, or the caller
 * retries forever on a handle that no longer exists. PEER_GONE is also distinct
 * from IPC_ERR_NOENT: the handle WAS valid when the caller blocked. */
static uint32_t g_doomed_ctx;
static void hook_release_doomed(void) {
    ipc_endpoints_release_owner(g_doomed_ctx);
}
static int c_brecv_endpoint_destroyed(void) {
    uint32_t ep = 0;
    g_doomed_ctx = fresh_ctx();
    (void)ipc_endpoint_create(g_doomed_ctx, &ep);
    g_yield_hook = hook_release_doomed;
    return ipc_recv_blocking_for(g_doomed_ctx, ep, &g_scratch);
}

/* --- readable wait ------------------------------------------------------ */
static int c_epwait_unknown(void) {
    return ipc_endpoint_wait_for(g_env.ctx, BAD_EP, 0);
}
static int c_epwait_notification(void) {
    return ipc_endpoint_wait_for(g_env.ctx, g_env.note_ep, 0);
}
static int c_epwait_non_owner(void) {
    return ipc_endpoint_wait_for(g_env.other, g_env.ready_ep, 0);
}
static int c_epwait_ok(void) {
    return ipc_endpoint_wait_for(g_env.ctx, g_env.ready_ep, 0);
}

/* --- notify / wait ------------------------------------------------------ */
static int c_notify_unknown(void) {
    return ipc_notify_from(g_env.ctx, BAD_EP);
}
static int c_notify_message_ep(void) {
    return ipc_notify_from(g_env.ctx, g_env.msg_ep);
}
static int c_notify_foreign(void) {
    return ipc_notify_from(g_env.ctx, g_env.foreign_note);
}
static int c_notify_ok(void) {
    return ipc_notify_from(g_env.ctx, g_env.note_ep);
}
/* A context granted g_env.note_ep (owned by ctx) rings it. */
static int c_notify_granted(void) {
    (void)ipc_notify_grant(g_env.ctx, g_env.note_ep, g_env.foreign_ep);
    return ipc_notify_from(g_env.other, g_env.note_ep);
}

/* --- notify grants / take ----------------------------------------------- */
static int c_grant_unknown(void) {
    return ipc_notify_grant(g_env.ctx, BAD_EP, g_env.foreign_ep);
}
static int c_grant_message_ep(void) {
    return ipc_notify_grant(g_env.ctx, g_env.msg_ep, g_env.foreign_ep);
}
static int c_grant_foreign(void) {
    return ipc_notify_grant(g_env.ctx, g_env.foreign_note, g_env.foreign_ep);
}
static int c_grant_grantee_unknown(void) {
    return ipc_notify_grant(g_env.ctx, g_env.note_ep, BAD_EP);
}
static int c_grant_full(void) {
    uint32_t first = g_next_ctx;
    uint32_t ep = 0;
    int rc = IPC_OK;
    g_next_ctx += IPC_NOTIFY_GRANTS_PER_ENDPOINT_MAX + 1u;
    for (uint32_t i = 0; i <= IPC_NOTIFY_GRANTS_PER_ENDPOINT_MAX && rc == IPC_OK; ++i) {
        (void)ipc_endpoint_create(first + i, &ep);
        rc = ipc_notify_grant(g_env.ctx, g_env.note_ep, ep);
    }
    for (uint32_t i = 0; i <= IPC_NOTIFY_GRANTS_PER_ENDPOINT_MAX; ++i) {
        ipc_endpoints_release_owner(first + i);
    }
    return rc;
}
static int c_grant_ok(void) {
    return ipc_notify_grant(g_env.ctx, g_env.note_ep, g_env.foreign_ep);
}
static int c_revoke_unknown(void) {
    return ipc_notify_revoke(g_env.ctx, BAD_EP, g_env.other);
}
static int c_revoke_message_ep(void) {
    return ipc_notify_revoke(g_env.ctx, g_env.msg_ep, g_env.other);
}
static int c_revoke_foreign(void) {
    return ipc_notify_revoke(g_env.ctx, g_env.foreign_note, g_env.other);
}
static int c_revoke_ungranted(void) {
    return ipc_notify_revoke(g_env.ctx, g_env.note_ep, g_env.other);
}
static int c_take_null_out(void) {
    return ipc_notification_take(g_env.ctx, g_env.note_ep, 0);
}
static int c_take_unknown(void) {
    uint32_t n = 0;
    return ipc_notification_take(g_env.ctx, BAD_EP, &n);
}
static int c_take_message_ep(void) {
    uint32_t n = 0;
    return ipc_notification_take(g_env.ctx, g_env.msg_ep, &n);
}
static int c_take_foreign(void) {
    uint32_t n = 0;
    return ipc_notification_take(g_env.ctx, g_env.foreign_note, &n);
}
static int c_take_unsignalled(void) {
    uint32_t n = 0;
    return ipc_notification_take(g_env.ctx, g_env.note_ep, &n);
}
static int c_wait_unknown(void) {
    return ipc_wait_for(g_env.ctx, BAD_EP);
}
static int c_wait_message_ep(void) {
    return ipc_wait_for(g_env.ctx, g_env.msg_ep);
}
static int c_wait_foreign(void) {
    return ipc_wait_for(g_env.ctx, g_env.foreign_note);
}
static int c_wait_empty(void) {
    return ipc_wait_for(g_env.ctx, g_env.note_ep);
}
static int c_wait_ok(void) {
    (void)ipc_notify_from(g_env.ctx, g_env.note_ep);
    return ipc_wait_for(g_env.ctx, g_env.note_ep);
}

/* --- select ------------------------------------------------------------- */
static int c_sel_create_null_out(void) {
    return ipc_select_create(g_env.ctx, 0);
}
static int c_sel_create_ok(void) {
    uint32_t s = 0;
    int rc = ipc_select_create(g_env.ctx, &s);
    if (rc == IPC_OK) {
        ipc_select_destroy(s, g_env.ctx);
    }
    return rc;
}
static int c_sel_create_exhausted(void) {
    uint32_t ids[64];
    uint32_t n = 0;
    int rc;
    while (n < 64) {
        uint32_t s = 0;
        if (ipc_select_create(g_env.ctx, &s) != IPC_OK) {
            break;
        }
        ids[n++] = s;
    }
    uint32_t overflow = 0;
    rc = ipc_select_create(g_env.ctx, &overflow);
    for (uint32_t i = 0; i < n; ++i) {
        ipc_select_destroy(ids[i], g_env.ctx);
    }
    return rc;
}
static int c_sel_add_zero_id(void) {
    return ipc_select_add(0, g_env.msg_ep, g_env.ctx);
}
static int c_sel_add_out_of_range(void) {
    return ipc_select_add(BAD_SEL, g_env.msg_ep, g_env.ctx);
}
static int c_sel_add_foreign_owner(void) {
    return ipc_select_add(g_env.sel, g_env.msg_ep, g_env.other);
}
static int c_sel_add_duplicate(void) {
    return ipc_select_add(g_env.sel, g_env.msg_ep, g_env.ctx); /* already watched */
}
static int c_sel_add_unresolvable(void) {
    return ipc_select_add(g_env.sel, BAD_EP, g_env.ctx);
}
static int c_sel_add_capacity(void) {
    uint32_t ctx = fresh_ctx();
    uint32_t s = 0;
    int rc = IPC_OK;
    (void)ipc_select_create(ctx, &s);
    for (uint32_t i = 0; i < IPC_SELECT_EPS_MAX + 1u && rc == IPC_OK; ++i) {
        uint32_t ep = 0;
        (void)ipc_endpoint_create(ctx, &ep);
        rc = ipc_select_add(s, ep, ctx);
    }
    ipc_select_destroy(s, ctx);
    ipc_endpoints_release_owner(ctx);
    return rc;
}
static int c_sel_add_watcher_alloc_fail(void) {
    uint32_t ctx = fresh_ctx();
    uint32_t s = 0, ep = 0;
    (void)ipc_endpoint_create(ctx, &ep);
    (void)ipc_select_create(ctx, &s);
    g_malloc_fail = 1;
    int rc = ipc_select_add(s, ep, ctx);
    g_malloc_fail = 0;
    ipc_select_destroy(s, ctx);
    ipc_endpoints_release_owner(ctx);
    return rc;
}
static int c_sel_add_ok(void) {
    uint32_t ep = 0;
    (void)ipc_endpoint_create(g_env.ctx, &ep);
    return ipc_select_add(g_env.sel, ep, g_env.ctx);
}
static int c_sel_wait_null_out(void) {
    return ipc_select_wait(g_env.sel, g_env.ctx, 0, 0);
}
static int c_sel_wait_bad_id(void) {
    uint32_t r = 0;
    return ipc_select_wait(BAD_SEL, g_env.ctx, &r, 0);
}
static int c_sel_wait_foreign_owner(void) {
    uint32_t r = 0;
    return ipc_select_wait(g_env.sel, g_env.other, &r, 0);
}
static int c_sel_wait_unsignalled(void) {
    uint32_t r = 0;
    return ipc_select_wait(g_env.sel, g_env.ctx, &r, 0);
}
static int c_sel_wait_ok(void) {
    uint32_t r = 0;
    ipc_message_t m = owned_msg();
    (void)ipc_send_from(g_env.ctx, g_env.msg_ep, &m);
    int rc = ipc_select_wait(g_env.sel, g_env.ctx, &r, 0);
    (void)ipc_recv_for(g_env.ctx, g_env.msg_ep, &g_scratch);
    return rc;
}
static int c_listen_null_endpoints(void) {
    uint32_t s = 0;
    return ipc_select_listen(g_env.ctx, 0, 1, &s);
}
static int c_listen_null_out(void) {
    uint32_t eps[1] = {g_env.msg_ep};
    return ipc_select_listen(g_env.ctx, eps, 1, 0);
}
static int c_listen_zero_count(void) {
    uint32_t s = 0;
    uint32_t eps[1] = {g_env.msg_ep};
    return ipc_select_listen(g_env.ctx, eps, 0, &s);
}
/* listen propagates whatever the failing add returned, rather than flattening
 * it to one generic code. */
static int c_listen_propagates_full(void) {
    uint32_t ctx = fresh_ctx();
    uint32_t eps[IPC_SELECT_EPS_MAX + 1u];
    uint32_t s = 0;
    for (uint32_t i = 0; i < IPC_SELECT_EPS_MAX + 1u; ++i) {
        eps[i] = 0;
        (void)ipc_endpoint_create(ctx, &eps[i]);
    }
    int rc = ipc_select_listen(ctx, eps, IPC_SELECT_EPS_MAX + 1u, &s);
    ipc_endpoints_release_owner(ctx);
    return rc;
}
static int c_listen_ok(void) {
    uint32_t ctx = fresh_ctx();
    uint32_t ep = 0, s = 0;
    (void)ipc_endpoint_create(ctx, &ep);
    int rc = ipc_select_listen(ctx, &ep, 1, &s);
    if (rc == IPC_OK) {
        ipc_select_destroy(s, ctx);
    }
    ipc_endpoints_release_owner(ctx);
    return rc;
}
static int c_sel_recv_null_message(void) {
    uint32_t r = 0;
    return ipc_select_recv(g_env.sel, g_env.ctx, &r, 0, 0);
}
static int c_sel_recv_bad_id(void) {
    uint32_t r = 0;
    return ipc_select_recv(BAD_SEL, g_env.ctx, &r, &g_scratch, 0);
}
static int c_sel_recv_unsignalled(void) {
    uint32_t r = 0;
    return ipc_select_recv(g_env.sel, g_env.ctx, &r, &g_scratch, 0);
}
/* A set may watch an endpoint its owner does not own -- add checks the SET's
 * owner, not the endpoint's. The dequeue that follows then fails the receive
 * ownership check, and select_recv must propagate that PERM rather than
 * reporting EMPTY, which would send the caller into a retry loop. */
static int c_sel_recv_endpoint_not_owned(void) {
    uint32_t ctx = fresh_ctx();
    uint32_t s = 0, r = 0;
    (void)ipc_select_create(ctx, &s);
    (void)ipc_select_add(s, g_env.foreign_ep, ctx);
    (void)ksend(g_env.foreign_ep, 1u);
    int rc = ipc_select_recv(s, ctx, &r, &g_scratch, 0);
    ipc_select_destroy(s, ctx);
    (void)ipc_recv_for(IPC_CONTEXT_KERNEL, g_env.foreign_ep, &g_scratch);
    return rc;
}
static int c_sel_recv_ok(void) {
    uint32_t r = 0;
    ipc_message_t m = owned_msg();
    (void)ipc_send_from(g_env.ctx, g_env.msg_ep, &m);
    return ipc_select_recv(g_env.sel, g_env.ctx, &r, &g_scratch, 0);
}

/* Build g_env from scratch: two fresh contexts and one endpoint of every shape
 * the table's preconditions name, with ready_ep holding a single message and
 * full_ep filled to IPC_QUEUE_DEPTH. Run per case, so no row can observe an
 * endpoint another row left behind. It does not touch the thread pool; the case
 * loop calls reset_threads for that. */
static void contract_env_build(void) {
    memset(&g_env, 0, sizeof(g_env));
    g_env.ctx = fresh_ctx();
    g_env.other = fresh_ctx();
    (void)ipc_endpoint_create(g_env.ctx, &g_env.msg_ep);
    CHECK(ipc_notification_create(g_env.ctx, &g_env.note_ep) == IPC_OK,
          "the notification endpoint is created");
    (void)ipc_endpoint_create(g_env.ctx, &g_env.ready_ep);
    (void)ipc_endpoint_create(g_env.ctx, &g_env.full_ep);
    (void)ipc_endpoint_create(g_env.other, &g_env.foreign_ep);
    CHECK(ipc_notification_create(g_env.other, &g_env.foreign_note) == IPC_OK,
          "the notification endpoint is created");
    (void)ksend(g_env.ready_ep, 1u);
    for (uint32_t i = 0; i < IPC_QUEUE_DEPTH; ++i) {
        (void)ksend(g_env.full_ep, i);
    }
    (void)ipc_select_listen(g_env.ctx, &g_env.msg_ep, 1, &g_env.sel);
}

/* Undo contract_env_build: the select set first, then both contexts and with
 * them every endpoint g_env named. Endpoints a row created under a context of
 * its own are that row's to release. */
static void contract_env_teardown(void) {
    ipc_select_destroy(g_env.sel, g_env.ctx);
    ipc_endpoints_release_owner(g_env.ctx);
    ipc_endpoints_release_owner(g_env.other);
}

/* ---- WASMOS_IPC_HANGUP ---------------------------------------------------- *
 * Tearing an endpoint down tells the endpoints it had SENT to that it is gone,
 * so a service can release what it held for a client without being told who
 * died by some other means.
 *
 * Regression: 2026-09-03-exited-client-pins-a-mount
 * fs-manager kept a working directory per client and had no way to learn a
 * client had ended, so a directory recorded by a process that had since exited
 * refused an unmount forever. */

/* Drain `ep` and report how many hangups it received, and the last one's args. */
static uint32_t drain_hangups(uint32_t ep, uint32_t* out_dead_ep, uint32_t* out_owner) {
    ipc_message_t m;
    uint32_t seen = 0;
    while (ipc_recv(ep, &m) == IPC_OK) {
        if (m.type == WASMOS_IPC_HANGUP) {
            seen++;
            if (out_dead_ep) {
                *out_dead_ep = m.arg0;
            }
            if (out_owner) {
                *out_owner = m.arg1;
            }
        }
    }
    return seen;
}

static void test_teardown_hangs_up_on_endpoints_it_sent_to(void) {
    const uint32_t client_ctx = 71u;
    const uint32_t service_ctx = 72u;
    uint32_t client_ep = 0, service_ep = 0;
    uint32_t dead_ep = 0, owner = 0;
    ipc_message_t msg;

    CHECK(ipc_endpoint_create(client_ctx, &client_ep) == IPC_OK, "the client endpoint exists");
    CHECK(ipc_endpoint_create(service_ctx, &service_ep) == IPC_OK, "the service endpoint exists");

    memset(&msg, 0, sizeof(msg));
    msg.type = 0x400u;
    msg.source = client_ep;
    CHECK(ipc_send_from(client_ctx, service_ep, &msg) == IPC_OK, "the client's request lands");
    /* The service consumes the request, exactly as it would in service. */
    CHECK(ipc_recv(service_ep, &msg) == IPC_OK, "the service reads it");

    ipc_endpoints_release_owner(client_ctx);

    CHECK(drain_hangups(service_ep, &dead_ep, &owner) == 1u,
          "the service is told once that its client is gone");
    CHECK(dead_ep == client_ep, "the hangup names the endpoint that died");
    CHECK(owner == client_ctx, "and the context that owned it, which is what state is keyed by");
}

static void test_teardown_does_not_hang_up_on_strangers(void) {
    const uint32_t client_ctx = 73u;
    const uint32_t talked_ctx = 74u;
    const uint32_t stranger_ctx = 75u;
    uint32_t client_ep = 0, talked_ep = 0, stranger_ep = 0;
    ipc_message_t msg;

    CHECK(ipc_endpoint_create(client_ctx, &client_ep) == IPC_OK, "the client endpoint exists");
    CHECK(ipc_endpoint_create(talked_ctx, &talked_ep) == IPC_OK, "the contacted endpoint exists");
    CHECK(ipc_endpoint_create(stranger_ctx, &stranger_ep) == IPC_OK, "the stranger exists");

    memset(&msg, 0, sizeof(msg));
    msg.type = 0x400u;
    msg.source = client_ep;
    CHECK(ipc_send_from(client_ctx, talked_ep, &msg) == IPC_OK, "the client talks to one of them");
    CHECK(ipc_recv(talked_ep, &msg) == IPC_OK, "which consumes the request");

    ipc_endpoints_release_owner(client_ctx);

    CHECK(drain_hangups(talked_ep, 0, 0) == 1u, "the one it talked to is told");
    /* The scoping IS the design: a broadcast would wake every service on the
     * system for every process that ends, and each would filter. */
    CHECK(drain_hangups(stranger_ep, 0, 0) == 0u, "an endpoint it never sent to hears nothing");
}

static void test_a_hangup_fits_even_when_the_queue_is_full(void) {
    const uint32_t client_ctx = 76u;
    const uint32_t service_ctx = 77u;
    uint32_t client_ep = 0, service_ep = 0;
    ipc_message_t msg;
    uint32_t i;

    CHECK(ipc_endpoint_create(client_ctx, &client_ep) == IPC_OK, "the client endpoint exists");
    CHECK(ipc_endpoint_create(service_ctx, &service_ep) == IPC_OK, "the service endpoint exists");

    memset(&msg, 0, sizeof(msg));
    msg.type = 0x400u;
    msg.source = client_ep;
    CHECK(ipc_send_from(client_ctx, service_ep, &msg) == IPC_OK, "the client is a known peer");

    /* Fill the service's queue to the depth an ordinary sender may use. The one
     * already queued above counts, so this tops it up. */
    for (i = 1u; i < IPC_QUEUE_DEPTH; ++i) {
        CHECK(ipc_send_from(client_ctx, service_ep, &msg) == IPC_OK, "the queue fills");
    }
    CHECK(ipc_send_from(client_ctx, service_ep, &msg) == IPC_ERR_FULL,
          "and refuses an ordinary sender at IPC_QUEUE_DEPTH");

    /* The hangup must still arrive: a service that misses it holds that client's
     * state until it dies itself, so the last slot is reserved for exactly this.
     * A backed-up service is also the case where it is most likely to happen. */
    ipc_endpoints_release_owner(client_ctx);
    CHECK(drain_hangups(service_ep, 0, 0) == 1u,
          "the hangup is delivered past a queue that is otherwise full");
}

/* Regression: 2026-12-01-hangup-contacts-capped-at-eight
 * An endpoint remembered at most eight destinations it had sent to. A client
 * that talked to a ninth service ended without that service ever hearing of it,
 * so the service held the client's state -- a socket, a window, open files --
 * until the service itself died. */
static void test_teardown_hangs_up_on_every_endpoint_it_sent_to(void) {
    const uint32_t client_ctx = 90u;
    const uint32_t first_service_ctx = 91u;
    const uint32_t services = 20u;
    uint32_t client_ep = 0;
    uint32_t service_eps[20];
    ipc_message_t msg;
    uint32_t told = 0;
    uint32_t i;

    CHECK(ipc_endpoint_create(client_ctx, &client_ep) == IPC_OK, "the client endpoint exists");
    for (i = 0; i < services; ++i) {
        CHECK(ipc_endpoint_create(first_service_ctx + i, &service_eps[i]) == IPC_OK,
              "a service endpoint exists");
        memset(&msg, 0, sizeof(msg));
        msg.type = 0x400u;
        msg.source = client_ep;
        CHECK(ipc_send_from(client_ctx, service_eps[i], &msg) == IPC_OK, "the client sends to it");
        CHECK(ipc_recv(service_eps[i], &msg) == IPC_OK, "and the service consumes the request");
    }

    ipc_endpoints_release_owner(client_ctx);

    for (i = 0; i < services; ++i) {
        told += drain_hangups(service_eps[i], 0, 0);
    }
    CHECK(told == services, "every service the client sent to is told it is gone");
    for (i = 0; i < services; ++i) {
        ipc_endpoints_release_owner(first_service_ctx + i);
    }
}

/* Regression: 2026-12-01-hangup-contacts-capped-at-eight
 * A long-lived server replies to every client it serves, and each reply records
 * the client as a destination. Once eight clients had come and gone the
 * server's list was full of the dead, so the server's own end was never
 * reported to the client it was serving then. A record for a destination
 * that no longer exists is owed to no one; it must not occupy the list. */
static void test_a_server_tracks_its_live_clients_not_every_client_it_had(void) {
    const uint32_t server_ctx = 120u;
    const uint32_t first_client_ctx = 121u;
    const uint32_t past_clients = 100u;
    uint32_t server_ep = 0, client_ep = 0, current_ep = 0;
    uint32_t dead_ep = 0;
    ipc_message_t msg;
    uint32_t i;

    CHECK(ipc_endpoint_create(server_ctx, &server_ep) == IPC_OK, "the server endpoint exists");
    for (i = 0; i < past_clients; ++i) {
        CHECK(ipc_endpoint_create(first_client_ctx + i, &client_ep) == IPC_OK,
              "a client endpoint exists");
        memset(&msg, 0, sizeof(msg));
        msg.type = 0x401u;
        msg.source = server_ep;
        CHECK(ipc_send_from(server_ctx, client_ep, &msg) == IPC_OK, "the server replies to it");
        ipc_endpoints_release_owner(first_client_ctx + i);
    }
    CHECK(ipc_test_contact_count(server_ep) == 0u,
          "the server remembers none of the clients that have ended");

    CHECK(ipc_endpoint_create(first_client_ctx + past_clients, &current_ep) == IPC_OK,
          "the current client's endpoint exists");
    memset(&msg, 0, sizeof(msg));
    msg.type = 0x401u;
    msg.source = server_ep;
    CHECK(ipc_send_from(server_ctx, current_ep, &msg) == IPC_OK, "the server replies to it");
    CHECK(ipc_recv(current_ep, &msg) == IPC_OK, "which reads the reply");
    CHECK(ipc_test_contact_count(server_ep) == 1u, "and the server remembers exactly that client");

    ipc_endpoints_release_owner(server_ctx);
    CHECK(drain_hangups(current_ep, &dead_ep, 0) == 1u,
          "the current client is told when the server ends");
    CHECK(dead_ep == server_ep, "and the hangup names the server's endpoint");
    ipc_endpoints_release_owner(first_client_ctx + past_clients);
}

/* Regression: 2026-12-01-contact-record-address-reuse
 * ipc_endpoint_note_contact took a record back out by its ADDRESS after
 * finding its destination gone. In the window after the source's lock was
 * dropped, the destination's release could free that record and a send from
 * the same source to a live peer could get the same address for its own; the
 * live peer's record was then removed, and it never heard the source end. */
static uint32_t g_reuse_source_ctx;
static uint32_t g_reuse_dead_ctx;
static uint32_t g_reuse_live_ep;

static void reuse_hook(uint32_t source, uint32_t destination) {
    ipc_message_t msg;
    (void)destination;
    g_ipc_test_after_contact_insert = 0;
    ipc_endpoints_release_owner(g_reuse_dead_ctx);
    memset(&msg, 0, sizeof(msg));
    msg.type = 0x400u;
    msg.source = source;
    (void)ipc_send_from(g_reuse_source_ctx, g_reuse_live_ep, &msg);
}

static void test_a_recycled_record_address_keeps_the_live_peers_contact(void) {
    const uint32_t source_ctx = 250u;
    const uint32_t dead_ctx = 251u;
    const uint32_t live_ctx = 252u;
    uint32_t source_ep = 0, dead_ep = 0, live_ep = 0;
    ipc_message_t msg;

    CHECK(ipc_endpoint_create(source_ctx, &source_ep) == IPC_OK, "the source exists");
    CHECK(ipc_endpoint_create(dead_ctx, &dead_ep) == IPC_OK, "the peer that ends exists");
    CHECK(ipc_endpoint_create(live_ctx, &live_ep) == IPC_OK, "the live peer exists");
    g_reuse_source_ctx = source_ctx;
    g_reuse_dead_ctx = dead_ctx;
    g_reuse_live_ep = live_ep;
    g_ipc_test_after_contact_insert = reuse_hook;

    memset(&msg, 0, sizeof(msg));
    msg.type = 0x400u;
    msg.source = source_ep;
    CHECK(ipc_send_from(source_ctx, dead_ep, &msg) == IPC_OK, "the source sends to the first peer");
    g_ipc_test_after_contact_insert = 0;

    CHECK(ipc_test_contact_count(source_ep) == 1u,
          "the source still owes the live peer its hangup, and nothing else");
    (void)drain_hangups(live_ep, 0, 0);
    ipc_endpoints_release_owner(source_ctx);
    CHECK(drain_hangups(live_ep, 0, 0) == 1u, "the live peer is told the source ended");
    ipc_endpoints_release_owner(live_ctx);
}

/* ---- Notify grants: peer doorbells ---------------------------------------- *
 * A notification endpoint's owner admits another context to raise it
 * (docs/architecture/09-process-and-ipc.md, "Notify Grants: Peer Doorbells").
 * The ring is ipc_notify_from; the consumer takes the whole counter with
 * ipc_notification_take. */

/* The counter ipc_notification_take hands back, or 0xFFFFFFFF when the take
 * itself is refused: a sentinel, not a count. */
static uint32_t take_of(uint32_t ctx, uint32_t ep) {
    uint32_t n = 0xFFFFFFFFu;
    if (ipc_notification_take(ctx, ep, &n) != IPC_OK) {
        return 0xFFFFFFFFu;
    }
    return n;
}

static void test_a_granted_context_rings_until_revoked(void) {
    uint32_t owner = fresh_ctx(), peer = fresh_ctx();
    uint32_t bell = 0, peer_ep = 0;
    CHECK(ipc_notification_create(owner, &bell) == IPC_OK, "the doorbell exists");
    CHECK(ipc_endpoint_create(peer, &peer_ep) == IPC_OK, "the peer has an endpoint");

    CHECK(ipc_notify_from(peer, bell) == IPC_ERR_PERM, "a ring without a grant is refused");
    CHECK(ipc_notify_grant(owner, bell, peer_ep) == IPC_OK, "the owner grants the peer");
    CHECK(ipc_notify_from(peer, bell) == IPC_OK, "the granted peer rings");
    CHECK(ipc_notify_from(peer, bell) == IPC_OK, "and rings again");
    CHECK(take_of(owner, bell) == 2u, "the take returns both rings");
    CHECK(take_of(owner, bell) == 0u, "and cleared the counter");

    CHECK(ipc_notify_revoke(owner, bell, peer) == IPC_OK, "the owner revokes the grant");
    CHECK(ipc_notify_from(peer, bell) == IPC_ERR_PERM, "a revoked peer is refused");
    CHECK(take_of(owner, bell) == 0u, "and its refused ring raised nothing");
    CHECK(ipc_notify_revoke(owner, bell, peer) == IPC_OK, "revoking again changes nothing");
    CHECK(ipc_test_grant_count(bell) == 0u, "no grant is left");

    ipc_endpoints_release_owner(owner);
    ipc_endpoints_release_owner(peer);
}

/* Granting is idempotent, and the owner and the kernel need no grant. */
static void test_a_repeat_grant_holds_one_entry(void) {
    uint32_t owner = fresh_ctx(), peer = fresh_ctx();
    uint32_t bell = 0, peer_ep = 0, peer_ep2 = 0, owner_ep = 0;
    CHECK(ipc_notification_create(owner, &bell) == IPC_OK, "the doorbell exists");
    CHECK(ipc_endpoint_create(owner, &owner_ep) == IPC_OK, "the owner has a message endpoint");
    CHECK(ipc_endpoint_create(peer, &peer_ep) == IPC_OK, "the peer has an endpoint");
    CHECK(ipc_endpoint_create(peer, &peer_ep2) == IPC_OK, "and a second one");

    CHECK(ipc_notify_grant(owner, bell, peer_ep) == IPC_OK, "the first grant");
    CHECK(ipc_notify_grant(owner, bell, peer_ep) == IPC_OK, "the same grant again");
    CHECK(ipc_notify_grant(owner, bell, peer_ep2) == IPC_OK, "a grant through another endpoint");
    CHECK(ipc_test_grant_count(bell) == 1u, "one context holds one grant");
    CHECK(ipc_notify_grant(owner, bell, owner_ep) == IPC_OK, "granting the owner is accepted");
    CHECK(ipc_test_grant_count(bell) == 1u, "and adds nothing");
    CHECK(ipc_notify_revoke(owner, bell, peer) == IPC_OK, "one revoke");
    CHECK(ipc_notify_from(peer, bell) == IPC_ERR_PERM, "ends the context's grant");

    ipc_endpoints_release_owner(owner);
    ipc_endpoints_release_owner(peer);
}

static void test_grant_refuses_by_precondition(void) {
    uint32_t owner = fresh_ctx(), peer = fresh_ctx(), gone = fresh_ctx();
    uint32_t bell = 0, msg_ep = 0, peer_ep = 0, gone_ep = 0;
    CHECK(ipc_notification_create(owner, &bell) == IPC_OK, "the doorbell exists");
    CHECK(ipc_endpoint_create(owner, &msg_ep) == IPC_OK, "a message endpoint exists");
    CHECK(ipc_endpoint_create(peer, &peer_ep) == IPC_OK, "the peer has an endpoint");
    CHECK(ipc_endpoint_create(gone, &gone_ep) == IPC_OK, "a peer that will end");
    ipc_endpoints_release_owner(gone);

    CHECK(ipc_notify_grant(peer, bell, peer_ep) == IPC_ERR_PERM, "only the owner grants");
    CHECK(ipc_notify_grant(owner, msg_ep, peer_ep) == IPC_ERR_UNSUPPORTED,
          "a message endpoint takes no grant");
    CHECK(ipc_notify_grant(owner, 0x7FFFFFFFu, peer_ep) == IPC_ERR_NOENT,
          "an unknown endpoint is NOENT");
    CHECK(ipc_notify_grant(owner, bell, gone_ep) == IPC_ERR_NOENT,
          "a grantee endpoint that is gone is NOENT");
    CHECK(ipc_notify_grant(owner, bell, IPC_ENDPOINT_NONE) == IPC_ERR_NOENT,
          "so is the reserved NONE id");
    CHECK(ipc_test_grant_count(bell) == 0u, "no refusal left a grant");

    CHECK(ipc_notify_revoke(peer, bell, peer) == IPC_ERR_PERM, "only the owner revokes");
    CHECK(ipc_notify_revoke(owner, msg_ep, peer) == IPC_ERR_UNSUPPORTED,
          "a message endpoint has no grants to revoke");
    CHECK(ipc_notify_revoke(owner, 0x7FFFFFFFu, peer) == IPC_ERR_NOENT, "nor an unknown one");

    uint32_t n = 0;
    CHECK(ipc_notification_take(peer, bell, &n) == IPC_ERR_PERM, "a grantee cannot take");
    CHECK(ipc_notification_take(owner, msg_ep, &n) == IPC_ERR_UNSUPPORTED,
          "a message endpoint cannot be taken");
    CHECK(ipc_notification_take(owner, 0x7FFFFFFFu, &n) == IPC_ERR_NOENT, "nor an unknown one");
    CHECK(ipc_notification_take(owner, bell, 0) == IPC_ERR_INVALID, "a NULL out is INVALID");

    ipc_endpoints_release_owner(owner);
    ipc_endpoints_release_owner(peer);
}

/* IPC_NOTIFY_GRANTS_PER_ENDPOINT_MAX grantee contexts fit; the next is refused,
 * a repeat of a held grant is not, and a revoke makes room again. */
static void test_the_grant_quota_is_1024(void) {
    uint32_t owner = fresh_ctx();
    uint32_t bell = 0;
    const uint32_t first = g_next_ctx;
    uint32_t eps[IPC_NOTIFY_GRANTS_PER_ENDPOINT_MAX + 1u];
    int all_ok = 1;

    CHECK(IPC_NOTIFY_GRANTS_PER_ENDPOINT_MAX == 1024u, "the quota is 1024");
    CHECK(ipc_notification_create(owner, &bell) == IPC_OK, "the doorbell exists");
    g_next_ctx += IPC_NOTIFY_GRANTS_PER_ENDPOINT_MAX + 1u;
    for (uint32_t i = 0; i <= IPC_NOTIFY_GRANTS_PER_ENDPOINT_MAX; ++i) {
        if (ipc_endpoint_create(first + i, &eps[i]) != IPC_OK) {
            all_ok = 0;
        }
    }
    CHECK(all_ok, "every grantee has an endpoint");
    all_ok = 1;
    for (uint32_t i = 0; i < IPC_NOTIFY_GRANTS_PER_ENDPOINT_MAX; ++i) {
        if (ipc_notify_grant(owner, bell, eps[i]) != IPC_OK) {
            all_ok = 0;
        }
    }
    CHECK(all_ok, "1024 grants are accepted");
    CHECK(ipc_test_grant_count(bell) == IPC_NOTIFY_GRANTS_PER_ENDPOINT_MAX, "and held");
    CHECK(ipc_notify_grant(owner, bell, eps[IPC_NOTIFY_GRANTS_PER_ENDPOINT_MAX]) == IPC_ERR_FULL,
          "the 1025th grantee is refused");
    CHECK(ipc_notify_grant(owner, bell, eps[0]) == IPC_OK, "a held grant repeats at the quota");
    CHECK(ipc_notify_from(first + IPC_NOTIFY_GRANTS_PER_ENDPOINT_MAX - 1u, bell) == IPC_OK,
          "the last admitted grantee rings");
    CHECK(ipc_notify_revoke(owner, bell, first) == IPC_OK, "one grant is revoked");
    CHECK(ipc_notify_grant(owner, bell, eps[IPC_NOTIFY_GRANTS_PER_ENDPOINT_MAX]) == IPC_OK,
          "which makes room for the next grantee");

    ipc_endpoints_release_owner(owner);
    for (uint32_t i = 0; i <= IPC_NOTIFY_GRANTS_PER_ENDPOINT_MAX; ++i) {
        ipc_endpoints_release_owner(first + i);
    }
}

/* A grant ends when its grantee context is released, with no revoke. */
static void test_a_grantees_release_drops_its_grants(void) {
    uint32_t owner = fresh_ctx(), peer = fresh_ctx(), other = fresh_ctx();
    uint32_t bell = 0, bell2 = 0, peer_ep = 0, other_ep = 0;
    CHECK(ipc_notification_create(owner, &bell) == IPC_OK, "a doorbell exists");
    CHECK(ipc_notification_create(owner, &bell2) == IPC_OK, "and a second one");
    CHECK(ipc_endpoint_create(peer, &peer_ep) == IPC_OK, "the peer has an endpoint");
    CHECK(ipc_endpoint_create(other, &other_ep) == IPC_OK, "another peer has one");
    CHECK(ipc_notify_grant(owner, bell, peer_ep) == IPC_OK, "the peer is granted the first");
    CHECK(ipc_notify_grant(owner, bell2, peer_ep) == IPC_OK, "and the second");
    CHECK(ipc_notify_grant(owner, bell, other_ep) == IPC_OK, "the other peer the first");

    ipc_endpoints_release_owner(peer);
    CHECK(ipc_test_grant_count(bell) == 1u, "the released peer's grant is gone from the first");
    CHECK(ipc_test_grant_count(bell2) == 0u, "and from the second");
    CHECK(ipc_notify_from(peer, bell) == IPC_ERR_PERM, "its context can no longer ring");
    CHECK(ipc_notify_from(other, bell) == IPC_OK, "the other peer still rings");

    ipc_endpoints_release_owner(owner);
    CHECK(ipc_notify_from(other, bell) == IPC_ERR_NOENT, "a grant ends with its endpoint");
    ipc_endpoints_release_owner(other);
}

/* The grantee's release runs between the grant's insertion and its re-check:
 * the grant must not outlive the grantee, or a recycled context id would
 * inherit it. */
static uint32_t g_grant_race_ctx;
static void grant_race_release_hook(uint32_t endpoint, uint32_t grantee_endpoint) {
    (void)endpoint;
    (void)grantee_endpoint;
    g_ipc_test_after_grant_insert = 0;
    ipc_endpoints_release_owner(g_grant_race_ctx);
}

static int g_grant_window_seen;
static void grant_race_observe_hook(uint32_t endpoint, uint32_t grantee_endpoint) {
    (void)grantee_endpoint;
    g_ipc_test_after_grant_insert = 0;
    g_grant_window_seen = (int)ipc_test_grant_count(endpoint);
}

/* The grantee's release runs after its owner was resolved and before the grant
 * is inserted: the release finds no grant to prune, so the insertion records
 * one for a dead context, and only the re-check's drop takes it back out. */
static void grant_race_release_before_insert_hook(uint32_t endpoint, uint32_t grantee_endpoint) {
    (void)endpoint;
    (void)grantee_endpoint;
    g_ipc_test_before_grant_insert = 0;
    ipc_endpoints_release_owner(g_grant_race_ctx);
}

static void test_a_grantee_released_before_the_insert_leaves_nothing(void) {
    uint32_t owner = fresh_ctx(), peer = fresh_ctx();
    uint32_t bell = 0, peer_ep = 0;
    CHECK(ipc_notification_create(owner, &bell) == IPC_OK, "the doorbell exists");
    CHECK(ipc_endpoint_create(peer, &peer_ep) == IPC_OK, "the peer has an endpoint");

    g_grant_race_ctx = peer;
    g_ipc_test_before_grant_insert = grant_race_release_before_insert_hook;
    CHECK(ipc_notify_grant(owner, bell, peer_ep) == IPC_ERR_NOENT,
          "a grantee released before the insert is NOENT");
    g_ipc_test_before_grant_insert = 0;
    CHECK(ipc_test_grant_count(bell) == 0u, "and the re-check dropped the grant it inserted");
    CHECK(ipc_notify_from(peer, bell) == IPC_ERR_PERM, "its context cannot ring");

    ipc_endpoints_release_owner(owner);
}

static void test_a_grant_racing_the_grantees_release_leaves_nothing(void) {
    uint32_t owner = fresh_ctx(), peer = fresh_ctx(), live = fresh_ctx();
    uint32_t bell = 0, peer_ep = 0, live_ep = 0;
    CHECK(ipc_notification_create(owner, &bell) == IPC_OK, "the doorbell exists");
    CHECK(ipc_endpoint_create(peer, &peer_ep) == IPC_OK, "the peer has an endpoint");
    CHECK(ipc_endpoint_create(live, &live_ep) == IPC_OK, "a live peer has one");

    g_grant_race_ctx = peer;
    g_ipc_test_after_grant_insert = grant_race_release_hook;
    CHECK(ipc_notify_grant(owner, bell, peer_ep) == IPC_ERR_NOENT,
          "a grantee released during the grant is NOENT");
    g_ipc_test_after_grant_insert = 0;
    CHECK(ipc_test_grant_count(bell) == 0u, "and leaves no grant behind");
    CHECK(ipc_notify_from(peer, bell) == IPC_ERR_PERM, "its context cannot ring");

    g_grant_window_seen = -1;
    g_ipc_test_after_grant_insert = grant_race_observe_hook;
    CHECK(ipc_notify_grant(owner, bell, live_ep) == IPC_OK, "a grantee that lives through it");
    g_ipc_test_after_grant_insert = 0;
    CHECK(g_grant_window_seen == 1, "the seam ran with the grant inserted");
    CHECK(ipc_test_grant_count(bell) == 1u, "and the grant stays");

    ipc_endpoints_release_owner(owner);
    ipc_endpoints_release_owner(live);
}

/* Take is read-and-clear; a select set reports the doorbell ready until it is
 * taken, however often it waits, and a granted ring wakes it as the owner's
 * does. */
static void test_a_select_stays_ready_until_the_take(void) {
    uint32_t owner = fresh_ctx(), peer = fresh_ctx();
    uint32_t bell = 0, peer_ep = 0, sel = 0, ready = 0;
    CHECK(ipc_notification_create(owner, &bell) == IPC_OK, "the doorbell exists");
    CHECK(ipc_endpoint_create(peer, &peer_ep) == IPC_OK, "the peer has an endpoint");
    CHECK(ipc_notify_grant(owner, bell, peer_ep) == IPC_OK, "the peer is granted");
    CHECK(ipc_select_listen(owner, &bell, 1u, &sel) == IPC_OK, "a set watches the doorbell");

    CHECK(ipc_select_wait(sel, owner, &ready, 0) == IPC_EMPTY, "an unrung doorbell is not ready");
    reset_threads();
    CHECK(ipc_notify_from(peer, bell) == IPC_OK, "the peer rings");
    ready = 0;
    CHECK(ipc_select_wait(sel, owner, &ready, 0) == IPC_OK && ready == bell,
          "the granted ring makes the set ready");
    ready = 0;
    CHECK(ipc_select_wait(sel, owner, &ready, 0) == IPC_OK && ready == bell,
          "and it stays ready while the bit is untaken");
    CHECK(take_of(owner, bell) == 1u, "the take reads the ring");
    CHECK(ipc_select_wait(sel, owner, &ready, 0) == IPC_EMPTY, "and clears the readiness");
    CHECK(ipc_notify_from(peer, bell) == IPC_OK, "a ring after the take");
    CHECK(ipc_select_wait(sel, owner, &ready, 0) == IPC_OK && ready == bell, "raises it again");

    ipc_select_destroy(sel, owner);
    ipc_endpoints_release_owner(owner);
    ipc_endpoints_release_owner(peer);
}

/* A ring never allocates: it cannot be refused for room. */
static void test_a_ring_allocates_nothing(void) {
    uint32_t owner = fresh_ctx(), peer = fresh_ctx();
    uint32_t bell = 0, peer_ep = 0;
    CHECK(ipc_notification_create(owner, &bell) == IPC_OK, "the doorbell exists");
    CHECK(ipc_endpoint_create(peer, &peer_ep) == IPC_OK, "the peer has an endpoint");
    CHECK(ipc_notify_grant(owner, bell, peer_ep) == IPC_OK, "the peer is granted");
    int before = g_slab_requests;
    int ok = 1;
    for (int i = 0; i < 100; ++i) {
        if (ipc_notify_from(peer, bell) != IPC_OK) {
            ok = 0;
        }
    }
    CHECK(ok, "100 rings are accepted");
    CHECK(g_slab_requests == before, "and allocate nothing");
    CHECK(ipc_test_set_notify_count(bell, UINT32_MAX) == IPC_OK, "seed a saturated counter");
    CHECK(ipc_notify_from(peer, bell) == IPC_OK, "a ring at saturation is still accepted");
    CHECK(take_of(owner, bell) == UINT32_MAX, "the take reads the saturated counter");
    ipc_endpoints_release_owner(owner);
    ipc_endpoints_release_owner(peer);
}

/* ---- Endpoint introspection (lsipc) ------------------------------------- *
 * The snapshot reports what the endpoint holds right now, and the ordered walk
 * visits each live endpoint once, so a listing neither repeats nor skips one. */

static void test_info_reports_queue_and_contacts(void) {
    const uint32_t a_ctx = 240u;
    const uint32_t b_ctx = 241u;
    uint32_t a_ep = 0, b_ep = 0;
    ipc_endpoint_info_t info;
    ipc_message_t msg;

    CHECK(ipc_endpoint_create(a_ctx, &a_ep) == IPC_OK, "endpoint A exists");
    CHECK(ipc_endpoint_create(b_ctx, &b_ep) == IPC_OK, "endpoint B exists");
    memset(&msg, 0, sizeof(msg));
    msg.type = 0x400u;
    msg.source = a_ep;
    CHECK(ipc_send_from(a_ctx, b_ep, &msg) == IPC_OK, "A sends to B");
    CHECK(ipc_send_from(a_ctx, b_ep, &msg) == IPC_OK, "twice");

    CHECK(ipc_endpoint_info(b_ep, &info) == IPC_OK, "B can be described");
    CHECK(info.id == b_ep && info.owner_context_id == b_ctx, "B's id and owner");
    CHECK(info.type == IPC_ENDPOINT_TYPE_MESSAGE, "B is a message endpoint");
    CHECK(info.queued == 2u, "both messages wait in B's queue");
    CHECK(info.contact_count == 0u, "B has sent to no one");
    CHECK(ipc_endpoint_info(a_ep, &info) == IPC_OK, "A can be described");
    CHECK(info.queued == 0u, "A's queue is empty");
    CHECK(info.contact_count == 1u, "A has sent to one destination, however often");

    ipc_endpoints_release_owner(a_ctx);
    ipc_endpoints_release_owner(b_ctx);
    CHECK(ipc_endpoint_info(a_ep, &info) == IPC_ERR_NOENT, "a released endpoint is not described");
    CHECK(ipc_endpoint_info(b_ep, 0) == IPC_ERR_INVALID, "a NULL record is refused");
}

/* Regression: 2026-12-01-lsipc-watched-after-unwatch
 * `watched` was read from the existence of the endpoint's poll hub, which is
 * allocated with the first watcher and kept until the endpoint ends. Once the
 * last select set stopped watching, lsipc still reported SEL=yes. */
static void test_info_reports_a_watch_only_while_one_exists(void) {
    const uint32_t owner_ctx = 246u;
    const uint32_t watcher_ctx = 247u;
    uint32_t ep = 0, sel = 0;
    ipc_endpoint_info_t info;

    CHECK(ipc_endpoint_create(owner_ctx, &ep) == IPC_OK, "the endpoint exists");
    CHECK(ipc_endpoint_info(ep, &info) == IPC_OK && info.watched == 0u, "nobody watches it yet");
    CHECK(ipc_select_create(owner_ctx, &sel) == IPC_OK, "a select set exists");
    CHECK(ipc_select_add(sel, ep, owner_ctx) == IPC_OK, "and watches the endpoint");
    CHECK(ipc_endpoint_info(ep, &info) == IPC_OK && info.watched == 1u, "the watch is reported");

    /* Releasing a context drops its select sets before its endpoints, so a
     * second endpoint of a context that stays alive shows the hub kept with no
     * watcher in it. */
    uint32_t kept = 0, sel2 = 0;
    CHECK(ipc_endpoint_create(owner_ctx, &kept) == IPC_OK, "a second endpoint exists");
    CHECK(ipc_select_create(watcher_ctx, &sel2) == IPC_OK, "another context's select set");
    CHECK(ipc_select_add(sel2, kept, watcher_ctx) == IPC_OK, "watches the second endpoint");
    ipc_endpoints_release_owner(watcher_ctx);
    CHECK(ipc_endpoint_info(kept, &info) == IPC_OK && info.watched == 0u,
          "a watch that ended is not reported");
    ipc_endpoints_release_owner(owner_ctx);
}

static void test_info_next_walks_in_id_order_by_owner(void) {
    const uint32_t mine_ctx = 242u;
    const uint32_t other_ctx = 243u;
    uint32_t mine[3], other = 0;
    ipc_endpoint_info_t info;
    uint32_t after = 0, seen = 0, last = 0;
    uint32_t i;

    for (i = 0; i < 3u; ++i) {
        CHECK(ipc_endpoint_create(mine_ctx, &mine[i]) == IPC_OK, "an endpoint of mine exists");
        if (i == 1u) {
            CHECK(ipc_endpoint_create(other_ctx, &other) == IPC_OK, "another context's exists");
        }
    }
    while (ipc_endpoint_info_next(after, mine_ctx, 0, &info) == IPC_OK) {
        CHECK(info.owner_context_id == mine_ctx, "only my endpoints are visited");
        CHECK(info.id > last, "in increasing id order");
        CHECK(info.id == mine[seen < 3u ? seen : 2u], "each of mine, in creation order");
        last = info.id;
        after = info.id;
        seen++;
    }
    CHECK(seen == 3u, "every endpoint of mine is visited exactly once");

    after = 0;
    seen = 0;
    uint32_t found_other = 0;
    while (ipc_endpoint_info_next(after, 0, 1, &info) == IPC_OK) {
        if (info.id == other) {
            found_other = 1u;
        }
        after = info.id;
        seen++;
    }
    CHECK(found_other == 1u, "the any-owner walk includes other contexts' endpoints");
    CHECK(seen >= 4u, "and all of mine");

    ipc_endpoints_release_owner(mine_ctx);
    ipc_endpoints_release_owner(other_ctx);
    CHECK(ipc_endpoint_info_next(0, mine_ctx, 0, &info) == IPC_ERR_NOENT,
          "a released context has nothing left to walk");
}

static void test_contacts_pages_through_the_destinations(void) {
    const uint32_t client_ctx = 244u;
    const uint32_t first_ctx = 245u;
    uint32_t client_ep = 0;
    uint32_t dest[5];
    uint32_t got[5];
    uint32_t copied = 0, total = 0, page = 0;
    ipc_message_t msg;
    uint32_t i, j;

    CHECK(ipc_endpoint_create(client_ctx, &client_ep) == IPC_OK, "the client exists");
    for (i = 0; i < 5u; ++i) {
        CHECK(ipc_endpoint_create(first_ctx + i, &dest[i]) == IPC_OK, "a destination exists");
        memset(&msg, 0, sizeof(msg));
        msg.type = 0x400u;
        msg.source = client_ep;
        CHECK(ipc_send_from(client_ctx, dest[i], &msg) == IPC_OK, "the client sends to it");
    }

    CHECK(ipc_endpoint_contacts(client_ep, 0, got, 2u, &copied, &total) == IPC_OK,
          "the first page is read");
    CHECK(total == 5u && copied == 2u, "two of five copied");
    page = copied;
    CHECK(ipc_endpoint_contacts(client_ep, 2u, got + 2, 2u, &copied, &total) == IPC_OK,
          "the second page is read");
    page += copied;
    CHECK(ipc_endpoint_contacts(client_ep, 4u, got + 4, 2u, &copied, &total) == IPC_OK,
          "the last page is read");
    page += copied;
    CHECK(page == 5u, "the pages together hold every destination");
    for (i = 0; i < 5u; ++i) {
        uint32_t hits = 0;
        for (j = 0; j < 5u; ++j) {
            hits += got[j] == dest[i] ? 1u : 0u;
        }
        CHECK(hits == 1u, "each destination appears exactly once");
    }
    CHECK(ipc_endpoint_contacts(client_ep, 0, 0, 0, &copied, &total) == IPC_OK && total == 5u &&
              copied == 0u,
          "a zero-capacity read reports the total alone");

    ipc_endpoints_release_owner(client_ctx);
    for (i = 0; i < 5u; ++i) {
        ipc_endpoints_release_owner(first_ctx + i);
    }
    CHECK(ipc_endpoint_contacts(client_ep, 0, got, 5u, &copied, &total) == IPC_ERR_NOENT,
          "a released endpoint has no contacts to read");
}

/* Regression: 2026-10-28-forged-hangup
 * A guest could send WASMOS_IPC_HANGUP from its own endpoint naming ANOTHER
 * context in arg1, and fs-manager released that live client's working directory
 * and open files on the strength of it. The forgery also took the queue slot
 * reserved for a real hangup. Only the kernel knows a peer is gone. */
static void test_a_guest_cannot_send_a_hangup(void) {
    const uint32_t forger_ctx = 78u;
    const uint32_t victim_ctx = 79u;
    const uint32_t service_ctx = 80u;
    uint32_t forger_ep = 0, service_ep = 0;
    ipc_message_t msg;

    CHECK(ipc_endpoint_create(forger_ctx, &forger_ep) == IPC_OK, "the forger's endpoint exists");
    CHECK(ipc_endpoint_create(service_ctx, &service_ep) == IPC_OK, "the service endpoint exists");

    memset(&msg, 0, sizeof(msg));
    msg.type = WASMOS_IPC_HANGUP;
    msg.source = forger_ep;
    msg.arg0 = forger_ep;
    msg.arg1 = victim_ctx;
    CHECK(ipc_send_from(forger_ctx, service_ep, &msg) == IPC_ERR_PERM,
          "a hangup from a guest context is refused");
    CHECK(drain_hangups(service_ep, 0, 0) == 0u, "and the service never sees it");

    ipc_endpoints_release_owner(forger_ctx);
    ipc_endpoints_release_owner(service_ctx);
}

/* Regression: 2026-10-28-second-hangup-lost
 * One queue slot was reserved for hangups, so with a service's queue full of
 * live traffic the first client to exit took that slot and the second client's
 * hangup was refused with IPC_ERR_FULL and dropped. That client's working
 * directory then pinned its mount for as long as the service lived. */
static void test_every_hangup_survives_a_full_queue(void) {
    const uint32_t busy_ctx = 81u;
    const uint32_t first_ctx = 82u;
    const uint32_t second_ctx = 83u;
    const uint32_t service_ctx = 84u;
    uint32_t busy_ep = 0, first_ep = 0, second_ep = 0, service_ep = 0;
    ipc_message_t msg;
    uint32_t hangups = 0, ordinary = 0;
    uint32_t saw_first = 0, saw_second = 0;
    uint32_t i;

    CHECK(ipc_endpoint_create(busy_ctx, &busy_ep) == IPC_OK, "a busy peer exists");
    CHECK(ipc_endpoint_create(first_ctx, &first_ep) == IPC_OK, "the first client exists");
    CHECK(ipc_endpoint_create(second_ctx, &second_ep) == IPC_OK, "the second client exists");
    CHECK(ipc_endpoint_create(service_ctx, &service_ep) == IPC_OK, "the service endpoint exists");

    /* Both clients become known peers, and the service consumes their requests. */
    memset(&msg, 0, sizeof(msg));
    msg.type = 0x400u;
    msg.source = first_ep;
    CHECK(ipc_send_from(first_ctx, service_ep, &msg) == IPC_OK, "the first client talks");
    msg.source = second_ep;
    CHECK(ipc_send_from(second_ctx, service_ep, &msg) == IPC_OK, "the second client talks");
    CHECK(ipc_recv(service_ep, &msg) == IPC_OK && ipc_recv(service_ep, &msg) == IPC_OK,
          "the service reads both");

    /* A live peer fills the queue to the depth an ordinary sender may use. */
    msg.source = busy_ep;
    for (i = 0; i < IPC_QUEUE_DEPTH; ++i) {
        CHECK(ipc_send_from(busy_ctx, service_ep, &msg) == IPC_OK, "the queue fills");
    }

    ipc_endpoints_release_owner(first_ctx);
    ipc_endpoints_release_owner(second_ctx);

    while (ipc_recv(service_ep, &msg) == IPC_OK) {
        if (msg.type != WASMOS_IPC_HANGUP) {
            CHECK(hangups == 0u, "a hangup is never delivered ahead of traffic queued before it");
            ordinary++;
            continue;
        }
        hangups++;
        saw_first |= (msg.arg1 == first_ctx);
        saw_second |= (msg.arg1 == second_ctx);
    }
    CHECK(ordinary == IPC_QUEUE_DEPTH, "every ordinary message is delivered");
    CHECK(hangups == 2u, "both clients' hangups arrive, not only the first");
    CHECK(saw_first && saw_second, "one for each client that ended");

    ipc_endpoints_release_owner(busy_ctx);
    ipc_endpoints_release_owner(service_ctx);
}

/* Regression: 2026-10-28-clone-only-child-pins-a-mount
 * The process manager has fs-manager copy a child's working directory before the
 * child runs. A child that never used the filesystem never sent fs-manager
 * anything, so no endpoint of its owed fs-manager a hangup and the copied
 * directory pinned its mount after the child exited. A context with NO endpoints
 * at all is the extreme case, and must still be reported. */
static void test_a_watched_context_is_reported_without_any_endpoint(void) {
    const uint32_t child_ctx = 85u;
    const uint32_t service_ctx = 86u;
    const uint32_t bystander_ctx = 87u;
    uint32_t service_ep = 0, bystander_ep = 0;
    uint32_t dead_ep = 0, owner = 0;

    CHECK(ipc_endpoint_create(service_ctx, &service_ep) == IPC_OK, "the service endpoint exists");
    CHECK(ipc_endpoint_create(bystander_ctx, &bystander_ep) == IPC_OK, "a bystander exists");
    CHECK(ipc_context_watch(child_ctx, service_ep) == IPC_OK, "the service watches the child");
    CHECK(drain_hangups(service_ep, 0, 0) == 0u, "nothing is reported while the child lives");

    ipc_endpoints_release_owner(child_ctx);

    CHECK(drain_hangups(service_ep, &dead_ep, &owner) == 1u,
          "the child's end is reported once, though it owned no endpoint");
    CHECK(dead_ep == IPC_ENDPOINT_NONE, "naming no endpoint, since none is meant");
    CHECK(owner == child_ctx, "and naming the context, which is what state is keyed by");
    CHECK(drain_hangups(bystander_ep, 0, 0) == 0u, "an endpoint that did not watch hears nothing");

    /* The watch is spent: releasing the context again reports nothing more. */
    ipc_endpoints_release_owner(child_ctx);
    CHECK(drain_hangups(service_ep, 0, 0) == 0u, "a watch reports once");

    CHECK(ipc_context_watch(IPC_CONTEXT_KERNEL, service_ep) == IPC_ERR_INVALID,
          "the kernel context is never released, so it cannot be watched");
    CHECK(ipc_context_watch(child_ctx, IPC_ENDPOINT_NONE) == IPC_ERR_INVALID,
          "nor can a hangup be owed to no endpoint");

    ipc_endpoints_release_owner(service_ctx);
    ipc_endpoints_release_owner(bystander_ctx);
}

/* Regression: 2026-11-20-server-dies-before-first-reply -- a hangup went only
 * to endpoints the dead process had sent to, so a server that died before it
 * ever answered a client owed the client's reply endpoint nothing, and a
 * synchronous call waited on it forever. The caller's await is what is owed
 * instead. */
static void test_an_await_hears_of_a_server_that_never_answered(void) {
    const uint32_t client_ctx = 101u;
    const uint32_t server_ctx = 102u;
    uint32_t reply_ep = 0, server_ep = 0;
    uint32_t dead_ep = 0, owner = 0;
    ipc_message_t msg;

    CHECK(ipc_endpoint_create(client_ctx, &reply_ep) == IPC_OK, "the client's reply endpoint");
    CHECK(ipc_endpoint_create(server_ctx, &server_ep) == IPC_OK, "the server's endpoint");
    CHECK(ipc_peer_await(client_ctx, reply_ep, server_ep) == IPC_OK, "the client awaits");
    memset(&msg, 0, sizeof(msg));
    msg.type = 0x400u;
    msg.source = reply_ep;
    CHECK(ipc_send_from(client_ctx, server_ep, &msg) == IPC_OK, "the request is sent");

    ipc_endpoints_release_owner(server_ctx); /* dies before it answers */

    CHECK(drain_hangups(reply_ep, &dead_ep, &owner) == 1u, "the waiting client hears of it");
    CHECK(dead_ep == server_ep && owner == server_ctx, "naming the server it awaited");
    CHECK(ipc_peer_await(client_ctx, reply_ep, server_ep) == IPC_ERR_NOENT,
          "an endpoint with no owner is not awaited: its answer cannot come");
    ipc_endpoints_release_owner(client_ctx);
}

/* Regression: #798 -- an await was one record per waiter, replaced by the
 * next registration, so a reply endpoint with requests outstanding to two
 * servers awaited only the last one: the first server ending before it ever
 * answered owed the endpoint nothing, and the request addressed to it stayed
 * pending forever. Each (waiter, awaited endpoint) pair is its own record. */
static void test_one_waiter_awaits_several_servers(void) {
    const uint32_t client_ctx = 103u;
    const uint32_t first_ctx = 104u;
    const uint32_t second_ctx = 105u;
    uint32_t reply_ep = 0, first_ep = 0, second_ep = 0;
    uint32_t dead_ep = 0, owner = 0;

    CHECK(ipc_endpoint_create(client_ctx, &reply_ep) == IPC_OK, "the client");
    CHECK(ipc_endpoint_create(first_ctx, &first_ep) == IPC_OK, "a first server");
    CHECK(ipc_endpoint_create(second_ctx, &second_ep) == IPC_OK, "a second server");
    CHECK(ipc_peer_await(client_ctx, reply_ep, first_ep) == IPC_OK, "awaits the first");
    CHECK(ipc_peer_await(client_ctx, reply_ep, second_ep) == IPC_OK, "and the second");

    ipc_endpoints_release_owner(first_ctx);
    CHECK(drain_hangups(reply_ep, &dead_ep, &owner) == 1u,
          "the first server's end is reported though a second await followed it");
    CHECK(dead_ep == first_ep && owner == first_ctx, "naming the first server");

    ipc_endpoints_release_owner(second_ctx);
    CHECK(drain_hangups(reply_ep, &dead_ep, &owner) == 1u, "so is the second's");
    CHECK(dead_ep == second_ep && owner == second_ctx, "naming the second server");
    ipc_endpoints_release_owner(client_ctx);
}

/* Regression: #798 -- the second server of two awaited on one endpoint ends
 * first: its hangup arrives, and the first await is still held. */
static void test_the_later_of_two_awaits_ends_first(void) {
    const uint32_t client_ctx = 106u;
    const uint32_t first_ctx = 107u;
    const uint32_t second_ctx = 108u;
    uint32_t reply_ep = 0, first_ep = 0, second_ep = 0;
    uint32_t dead_ep = 0, owner = 0;

    CHECK(ipc_endpoint_create(client_ctx, &reply_ep) == IPC_OK, "the client");
    CHECK(ipc_endpoint_create(first_ctx, &first_ep) == IPC_OK, "a first server");
    CHECK(ipc_endpoint_create(second_ctx, &second_ep) == IPC_OK, "a second server");
    CHECK(ipc_peer_await(client_ctx, reply_ep, first_ep) == IPC_OK, "awaits the first");
    CHECK(ipc_peer_await(client_ctx, reply_ep, second_ep) == IPC_OK, "and the second");

    ipc_endpoints_release_owner(second_ctx);
    CHECK(drain_hangups(reply_ep, &dead_ep, &owner) == 1u, "the second's end is reported");
    CHECK(dead_ep == second_ep && owner == second_ctx, "naming the second server");
    ipc_endpoints_release_owner(first_ctx);
    CHECK(drain_hangups(reply_ep, &dead_ep, &owner) == 1u, "the first await is still held");
    CHECK(dead_ep == first_ep && owner == first_ctx, "naming the first server");
    ipc_endpoints_release_owner(client_ctx);
}

/* Registering the same (waiter, awaited) pair again holds one record, so a
 * caller that awaits before every request accumulates nothing and hears of
 * the server's end once. */
static void test_an_await_registered_twice_is_one_record(void) {
    const uint32_t client_ctx = 109u;
    const uint32_t server_ctx = 110u;
    uint32_t reply_ep = 0, server_ep = 0;

    CHECK(ipc_endpoint_create(client_ctx, &reply_ep) == IPC_OK, "the client");
    CHECK(ipc_endpoint_create(server_ctx, &server_ep) == IPC_OK, "the server");
    for (int i = 0; i < 8; ++i) {
        CHECK(ipc_peer_await(client_ctx, reply_ep, server_ep) == IPC_OK, "awaits again");
    }
    ipc_endpoints_release_owner(server_ctx);
    CHECK(drain_hangups(reply_ep, 0, 0) == 1u, "one hangup, not one per registration");
    ipc_endpoints_release_owner(client_ctx);
}

/* A pair already held is found without allocating: every IPC-future send
 * registers its destination again, so a repeat registration must cost no
 * kernel allocation, and the first registration's record still reports the
 * server's end. A refused registration allocates nothing either. */
static void test_a_repeat_await_allocates_nothing(void) {
    const uint32_t client_ctx = 114u;
    const uint32_t server_ctx = 115u;
    uint32_t reply_ep = 0, server_ep = 0;
    int before = 0;

    CHECK(ipc_endpoint_create(client_ctx, &reply_ep) == IPC_OK, "the client");
    CHECK(ipc_endpoint_create(server_ctx, &server_ep) == IPC_OK, "the server");
    before = g_slab_requests;
    CHECK(ipc_peer_await(client_ctx, reply_ep, server_ep) == IPC_OK, "the first await");
    CHECK(g_slab_requests == before + 1, "the first await allocates its record");
    before = g_slab_requests;
    for (int i = 0; i < 4; ++i) {
        CHECK(ipc_peer_await(client_ctx, reply_ep, server_ep) == IPC_OK, "a repeat await");
    }
    CHECK(g_slab_requests == before, "a repeat await allocates nothing");
    CHECK(ipc_peer_await(server_ctx, reply_ep, server_ep) == IPC_ERR_PERM, "a foreign waiter");
    CHECK(g_slab_requests == before, "a refused await allocates nothing");
    ipc_endpoints_release_owner(server_ctx);
    CHECK(drain_hangups(reply_ep, 0, 0) == 1u, "the held record reports the end");
    ipc_endpoints_release_owner(client_ctx);
}

/* An await goes with either side: a released waiter is owed nothing, and only
 * the waiter's owner may register on it. */
static void test_an_await_goes_with_either_side(void) {
    const uint32_t client_ctx = 111u;
    const uint32_t first_ctx = 112u;
    const uint32_t second_ctx = 113u;
    uint32_t reply_ep = 0, first_ep = 0, second_ep = 0, other_ep = 0;

    CHECK(ipc_endpoint_create(client_ctx, &reply_ep) == IPC_OK, "the client");
    CHECK(ipc_endpoint_create(first_ctx, &first_ep) == IPC_OK, "a first server");
    CHECK(ipc_endpoint_create(second_ctx, &second_ep) == IPC_OK, "a second server");
    CHECK(ipc_endpoint_create(second_ctx, &other_ep) == IPC_OK, "another endpoint");
    CHECK(ipc_peer_await(client_ctx, reply_ep, first_ep) == IPC_OK, "awaits the first");
    CHECK(ipc_peer_await(client_ctx, reply_ep, second_ep) == IPC_OK, "and the second");
    CHECK(ipc_peer_await(second_ctx, reply_ep, first_ep) == IPC_ERR_PERM,
          "only the waiter's owner may register on it");

    ipc_endpoints_release_owner(client_ctx); /* the waiter goes first */
    ipc_endpoints_release_owner(first_ctx);
    ipc_endpoints_release_owner(second_ctx);
    CHECK(drain_hangups(other_ep, 0, 0) == 0u, "nothing is owed to a released waiter");
}

/* A hangup is delivered on the reap path, which runs from the process manager,
 * from a waiting parent's syscall, or from the scheduler after a dispatch has
 * released its claim. Whichever it is, a service parked on its endpoint must be
 * woken by the hangup exactly as by any send, or it sleeps on a client that is
 * gone. */
static void test_a_hangup_wakes_a_parked_receiver(void) {
    const uint32_t client_ctx = 91u;
    const uint32_t service_ctx = 92u;
    uint32_t client_ep = 0, service_ep = 0;
    ipc_message_t msg;

    CHECK(ipc_endpoint_create(client_ctx, &client_ep) == IPC_OK, "the client exists");
    CHECK(ipc_endpoint_create(service_ctx, &service_ep) == IPC_OK, "the service exists");
    memset(&msg, 0, sizeof(msg));
    msg.type = 0x400u;
    msg.source = client_ep;
    CHECK(ipc_send_from(client_ctx, service_ep, &msg) == IPC_OK, "the client talks");
    CHECK(ipc_recv_for(service_ctx, service_ep, &msg) == IPC_OK, "the service reads it");

    reset_threads();
    thread_t* service = thread_get(2);
    park_recv(service_ctx, service_ep, service);
    CHECK(service->wait_event != 0, "the service is parked on its endpoint");

    g_wake_calls = 0;
    ipc_endpoints_release_owner(client_ctx);
    CHECK(g_wake_calls == 1 && g_last_woken == service, "the hangup wakes the parked service");
    CHECK(ipc_recv_for(service_ctx, service_ep, &msg) == IPC_OK && msg.type == WASMOS_IPC_HANGUP,
          "and is what it then receives");

    ipc_endpoints_release_owner(service_ctx);
}

/* A hangup owed to an endpoint that is itself torn down before it could be
 * delivered is dropped with that endpoint: nothing is left owed to an id that
 * may be reused, and the records do not outlive both peers. */
static void test_a_pending_hangup_dies_with_its_destination(void) {
    const uint32_t busy_ctx = 88u;
    const uint32_t client_ctx = 89u;
    const uint32_t service_ctx = 90u;
    uint32_t busy_ep = 0, client_ep = 0, service_ep = 0, fresh_ep = 0;
    ipc_message_t msg;
    uint32_t i;

    CHECK(ipc_endpoint_create(busy_ctx, &busy_ep) == IPC_OK, "a busy peer exists");
    CHECK(ipc_endpoint_create(client_ctx, &client_ep) == IPC_OK, "the client exists");
    CHECK(ipc_endpoint_create(service_ctx, &service_ep) == IPC_OK, "the service exists");

    memset(&msg, 0, sizeof(msg));
    msg.type = 0x400u;
    msg.source = client_ep;
    CHECK(ipc_send_from(client_ctx, service_ep, &msg) == IPC_OK, "the client talks");
    CHECK(ipc_recv(service_ep, &msg) == IPC_OK, "the service reads it");
    msg.source = busy_ep;
    for (i = 0; i < IPC_QUEUE_DEPTH; ++i) {
        CHECK(ipc_send_from(busy_ctx, service_ep, &msg) == IPC_OK, "the queue fills");
    }
    CHECK(ipc_context_watch(busy_ctx, service_ep) == IPC_OK, "one hangup takes the spare slot");
    ipc_endpoints_release_owner(busy_ctx);
    ipc_endpoints_release_owner(client_ctx); /* this one has to wait */

    ipc_endpoints_release_owner(service_ctx);
    CHECK(ipc_endpoint_create(service_ctx, &fresh_ep) == IPC_OK, "a new endpoint exists");
    CHECK(drain_hangups(fresh_ep, 0, 0) == 0u, "and inherits nothing owed to the old one");
    ipc_endpoints_release_owner(service_ctx);
}

/* ---- Owed kernel messages (ipc_owed_*) ------------------------------------ *
 * A watched spawn's CHILD_READY / CHILD_EXITED are reserved before the child
 * exists and posted later, with the hangup guarantee: a supervisor that misses
 * a child's exit never restarts it, and a supervisor is exactly the receiver
 * most likely to be backed up when units die together. */

static void test_an_owed_message_arrives_as_reserved_behind_earlier_traffic(void) {
    uint32_t ctx = fresh_ctx();
    uint32_t ep = 0;
    ipc_owed_t* owed = 0;
    ipc_message_t m;

    CHECK(ipc_endpoint_create(ctx, &ep) == IPC_OK, "the notify endpoint exists");
    CHECK(ipc_owed_reserve(ep, 0x1234u, PROC_IPC_CHILD_EXITED, &owed) == IPC_OK && owed,
          "a message is reserved");
    CHECK(count_of(ep) == 0, "reserving queues nothing");
    CHECK(ksend(ep, 1u) == IPC_OK, "ordinary traffic arrives first");
    ipc_owed_post(owed, 7u, 8u, 9u, 10u);

    CHECK(ipc_recv(ep, &m) == IPC_OK && m.type == 7u, "the earlier message comes first");
    CHECK(ipc_recv(ep, &m) == IPC_OK && m.type == PROC_IPC_CHILD_EXITED, "then the owed one");
    CHECK(m.source == 0x1234u && m.destination == ep && m.request_id == 0u,
          "from the reserved source, to the reserved destination");
    CHECK(m.arg0 == 7u && m.arg1 == 8u && m.arg2 == 9u && m.arg3 == 10u,
          "carrying the posted arguments");
    ipc_endpoints_release_owner(ctx);
}

static void test_every_owed_message_survives_a_full_queue(void) {
    uint32_t ctx = fresh_ctx();
    uint32_t ep = 0;
    ipc_owed_t* first = 0;
    ipc_owed_t* second = 0;
    ipc_message_t m;
    uint32_t ordinary = 0, owed = 0, i;

    CHECK(ipc_endpoint_create(ctx, &ep) == IPC_OK, "the notify endpoint exists");
    CHECK(ipc_owed_reserve(ep, IPC_ENDPOINT_NONE, PROC_IPC_CHILD_READY, &first) == IPC_OK,
          "the first message is reserved");
    CHECK(ipc_owed_reserve(ep, IPC_ENDPOINT_NONE, PROC_IPC_CHILD_EXITED, &second) == IPC_OK,
          "the second message is reserved");
    for (i = 0; i < IPC_QUEUE_DEPTH; ++i) {
        CHECK(ksend(ep, i) == IPC_OK, "the queue fills");
    }
    CHECK(ksend(ep, 99u) == IPC_ERR_FULL, "and refuses an ordinary sender");

    ipc_owed_post(first, 1u, 0u, 0u, 0u);
    ipc_owed_post(second, 2u, 0u, 0u, 0u);
    while (ipc_recv(ep, &m) == IPC_OK) {
        if (m.type == PROC_IPC_CHILD_READY || m.type == PROC_IPC_CHILD_EXITED) {
            CHECK(m.arg0 == owed + 1u, "owed messages keep the order they were posted in");
            owed++;
            continue;
        }
        CHECK(owed == 0u, "an owed message never overtakes traffic queued before it");
        ordinary++;
    }
    CHECK(ordinary == IPC_QUEUE_DEPTH, "every ordinary message is delivered");
    CHECK(owed == 2u, "both owed messages arrive past the full queue");
    ipc_endpoints_release_owner(ctx);
}

/* The spawner died before its child: the record is dropped, and nothing is owed
 * to a fresh endpoint of the same context. */
static void test_an_owed_message_to_a_dead_destination_is_dropped(void) {
    uint32_t ctx = fresh_ctx();
    uint32_t ep = 0, fresh = 0;
    ipc_owed_t* owed = 0;

    CHECK(ipc_endpoint_create(ctx, &ep) == IPC_OK, "the notify endpoint exists");
    CHECK(ipc_owed_reserve(ep, IPC_ENDPOINT_NONE, PROC_IPC_CHILD_EXITED, &owed) == IPC_OK,
          "a message is reserved");
    ipc_endpoints_release_owner(ctx);
    ipc_owed_post(owed, 1u, 0u, 0u, 0u);
    CHECK(ipc_endpoint_create(ctx, &fresh) == IPC_OK, "the context makes a new endpoint");
    CHECK(count_of(fresh) == 0, "which is owed nothing");
    ipc_endpoints_release_owner(ctx);
}

/* An endpoint id outlives its owner only as a number. If it is issued again to
 * another context, the message reserved for the first must not reach the second:
 * a stranger would read another supervisor's child dying. */
static void test_an_owed_message_never_reaches_a_recycled_id(void) {
    uint32_t spawner = fresh_ctx();
    uint32_t stranger = fresh_ctx();
    uint32_t ep = 0, again = 0;
    ipc_owed_t* owed = 0;

    CHECK(ipc_endpoint_create(spawner, &ep) == IPC_OK, "the notify endpoint exists");
    CHECK(ipc_owed_reserve(ep, IPC_ENDPOINT_NONE, PROC_IPC_CHILD_EXITED, &owed) == IPC_OK,
          "a message is reserved");
    ipc_endpoints_release_owner(spawner);
    ipc_test_set_next_endpoint_id(ep, 1);
    CHECK(ipc_endpoint_create(stranger, &again) == IPC_OK && again == ep,
          "another context is issued the same id");
    ipc_owed_post(owed, 1u, 0u, 0u, 0u);
    CHECK(count_of(again) == 0, "and receives nothing reserved for the first owner");
    ipc_endpoints_release_owner(stranger);
}

static void test_owed_reservation_validates_its_destination(void) {
    uint32_t ctx = fresh_ctx();
    uint32_t note = 0;
    ipc_owed_t* owed = (ipc_owed_t*)(uintptr_t)1u;

    CHECK(ipc_owed_reserve(IPC_ENDPOINT_NONE, 0u, PROC_IPC_CHILD_READY, &owed) == IPC_ERR_INVALID,
          "no endpoint is refused");
    CHECK(owed == 0, "and leaves no record");
    CHECK(ipc_owed_reserve(0x7FFFFF00u, 0u, PROC_IPC_CHILD_READY, &owed) == IPC_ERR_NOENT,
          "an unknown endpoint is refused");
    CHECK(ipc_notification_create(ctx, &note) == IPC_OK, "a notification endpoint exists");
    CHECK(ipc_owed_reserve(note, 0u, PROC_IPC_CHILD_READY, &owed) == IPC_ERR_UNSUPPORTED,
          "a notification endpoint cannot carry a message");
    CHECK(ipc_owed_reserve(note, 0u, PROC_IPC_CHILD_READY, 0) == IPC_ERR_INVALID,
          "a NULL out param is refused");
    ipc_owed_post(0, 1u, 2u, 3u, 4u);
    ipc_owed_cancel(0);
    ipc_endpoints_release_owner(ctx);
}

/* ---- Kernel owed sends (ipc_kernel_send_owed) ----------------------------- *
 * The process manager's requests to fs-manager are owed messages
 * (docs/architecture/33-completion-ports.md, "The Process Manager"): a full
 * fs-manager queue never refuses them, so a spawn by path never fails for want
 * of a queue slot at fs-manager.
 *
 * Regression: #1138 -- the process manager sent its path-read steps with
 * ipc_send_from, and fs-manager's full queue refused a step, which failed the
 * spawn by path (process_manager_spawn.c, pm_path_job_send). The path jobs are
 * not built on the host; these cases pin the transport contract they rely on. */

/* The full request a kernel owed send carries: every word distinct, the
 * request id included, so a case tells it from any ordinary message. */
static ipc_message_t owed_request_of(uint32_t source, uint32_t a0) {
    ipc_message_t m = msg_of(source, 0x7101u, a0);
    m.request_id = 0x51000000u | a0;
    return m;
}

/* A request sent to an endpoint whose ring is full lands on its pending list,
 * and arrives, with every word intact, after everything queued before it. */
static void test_a_kernel_owed_send_waits_behind_a_full_queue(void) {
    uint32_t ctx = fresh_ctx();
    uint32_t ep = 0;
    uint32_t i, ordinary = 0, owed = 0;
    ipc_message_t m;

    CHECK(ipc_endpoint_create(ctx, &ep) == IPC_OK, "the server endpoint exists");
    for (i = 0; i < IPC_QUEUE_DEPTH; ++i) {
        CHECK(ksend(ep, i) == IPC_OK, "the queue fills");
    }
    CHECK(ksend(ep, 99u) == IPC_ERR_FULL, "and refuses an ordinary send");
    m = owed_request_of(0x1234u, 1u);
    CHECK(ipc_kernel_send_owed(ep, &m) == IPC_OK, "the first owed request takes the spare slot");
    m = owed_request_of(0x1234u, 2u);
    CHECK(ipc_kernel_send_owed(ep, &m) == IPC_OK, "the second is not refused for a full queue");
    m = owed_request_of(0x1234u, 3u);
    CHECK(ipc_kernel_send_owed(ep, &m) == IPC_OK, "nor is the third");
    CHECK(count_of(ep) == IPC_QUEUE_SLOTS, "the ring holds one owed request past its depth");

    while (ipc_recv(ep, &m) == IPC_OK) {
        if (m.type == 0x7101u) {
            owed++;
            CHECK(m.arg0 == owed, "owed requests keep the order they were sent in");
            CHECK(m.request_id == (0x51000000u | owed), "carrying their request id");
            CHECK(m.source == 0x1234u && m.destination == ep, "from the source, to the endpoint");
            CHECK(m.arg1 == owed + 1u && m.arg2 == owed + 2u && m.arg3 == owed + 3u,
                  "with every argument word");
            continue;
        }
        CHECK(owed == 0u, "an owed request never overtakes traffic queued before it");
        ordinary++;
    }
    CHECK(ordinary == IPC_QUEUE_DEPTH, "every ordinary message is delivered");
    CHECK(owed == 3u, "and every owed request after them");
    ipc_endpoints_release_owner(ctx);
}

static uint32_t g_owed_recycle_ep;
static uint32_t g_owed_recycle_old;
static uint32_t g_owed_recycle_new;
static uint32_t g_owed_recycle_again;

/* Runs between the send's reading of the destination's owner and its
 * delivery: the destination's owner is released and its id issued to another
 * context. */
static void owed_recycle_hook(uint32_t destination) {
    g_ipc_test_before_owed_deliver = 0;
    CHECK(destination == g_owed_recycle_ep, "the hook sees the send's destination");
    ipc_endpoints_release_owner(g_owed_recycle_old);
    ipc_test_set_next_endpoint_id(g_owed_recycle_ep, 1);
    CHECK(ipc_endpoint_create(g_owed_recycle_new, &g_owed_recycle_again) == IPC_OK &&
              g_owed_recycle_again == g_owed_recycle_ep,
          "another context is issued the same id before delivery");
}

/* A destination whose owner changed between the send and its delivery drops
 * the request: a recycled id never receives a request meant for its previous
 * owner. Covers delivery into the ring and from the pending list. */
static void test_a_kernel_owed_send_to_a_changed_owner_is_dropped(void) {
    uint32_t i;
    ipc_message_t m;

    g_owed_recycle_old = fresh_ctx();
    g_owed_recycle_new = fresh_ctx();
    CHECK(ipc_endpoint_create(g_owed_recycle_old, &g_owed_recycle_ep) == IPC_OK,
          "the server endpoint exists");
    g_ipc_test_before_owed_deliver = owed_recycle_hook;
    m = owed_request_of(0x1234u, 1u);
    CHECK(ipc_kernel_send_owed(g_owed_recycle_ep, &m) == IPC_OK,
          "the send is accepted: its destination was live when it was sent");
    g_ipc_test_before_owed_deliver = 0;
    CHECK(count_of(g_owed_recycle_again) == 0u, "the new owner receives nothing");
    ipc_endpoints_release_owner(g_owed_recycle_new);

    /* On the pending list: the destination goes with its owner, and the id's
     * next owner inherits nothing. */
    g_owed_recycle_old = fresh_ctx();
    g_owed_recycle_new = fresh_ctx();
    CHECK(ipc_endpoint_create(g_owed_recycle_old, &g_owed_recycle_ep) == IPC_OK,
          "a second server endpoint exists");
    for (i = 0; i < IPC_QUEUE_SLOTS; ++i) {
        m = owed_request_of(0x1234u, i);
        CHECK(ipc_kernel_send_owed(g_owed_recycle_ep, &m) == IPC_OK, "the ring fills");
    }
    m = owed_request_of(0x1234u, 77u);
    CHECK(ipc_kernel_send_owed(g_owed_recycle_ep, &m) == IPC_OK, "one more waits pending");
    ipc_endpoints_release_owner(g_owed_recycle_old);
    ipc_test_set_next_endpoint_id(g_owed_recycle_ep, 1);
    CHECK(ipc_endpoint_create(g_owed_recycle_new, &g_owed_recycle_again) == IPC_OK &&
              g_owed_recycle_again == g_owed_recycle_ep,
          "another context is issued the same id");
    CHECK(count_of(g_owed_recycle_again) == 0u, "and inherits nothing owed to the old owner");
    ipc_endpoints_release_owner(g_owed_recycle_new);
}

/* A destination that is not a live message endpoint refuses the send before
 * anything is allocated. */
static void test_a_kernel_owed_send_to_a_gone_endpoint_creates_nothing(void) {
    uint32_t ctx = fresh_ctx();
    uint32_t ep = 0, note = 0;
    int before = 0;
    ipc_message_t m = owed_request_of(0x1234u, 1u);

    CHECK(ipc_endpoint_create(ctx, &ep) == IPC_OK, "an endpoint exists");
    CHECK(ipc_notification_create(ctx, &note) == IPC_OK, "a notification endpoint exists");
    ipc_endpoints_release_owner(ctx);

    before = g_slab_requests;
    CHECK(ipc_kernel_send_owed(ep, &m) == IPC_ERR_NOENT, "a released endpoint is refused NOENT");
    CHECK(ipc_kernel_send_owed(0x7FFFFF00u, &m) == IPC_ERR_NOENT, "an unknown endpoint too");
    CHECK(g_slab_requests == before, "and neither refusal allocated a record");

    ctx = fresh_ctx();
    CHECK(ipc_notification_create(ctx, &note) == IPC_OK, "a live notification endpoint exists");
    before = g_slab_requests;
    CHECK(ipc_kernel_send_owed(note, &m) == IPC_ERR_UNSUPPORTED,
          "a notification endpoint carries no message");
    CHECK(ipc_kernel_send_owed(IPC_ENDPOINT_NONE, &m) == IPC_ERR_INVALID,
          "no endpoint is refused INVALID");
    CHECK(ipc_kernel_send_owed(note, 0) == IPC_ERR_INVALID, "a NULL message is refused INVALID");
    CHECK(g_slab_requests == before, "and none of these allocated a record");
    ipc_endpoints_release_owner(ctx);
}

/* A record that cannot be allocated refuses the send with WASMOS_NOMEM, and
 * nothing reaches the destination. */
static void test_a_kernel_owed_send_without_memory_creates_nothing(void) {
    uint32_t ctx = fresh_ctx();
    uint32_t ep = 0;
    ipc_message_t m = owed_request_of(0x1234u, 1u);

    CHECK(ipc_endpoint_create(ctx, &ep) == IPC_OK, "the server endpoint exists");
    /* With the slab refusing, kmem falls back to its early arena, so the
     * arena is used up first: records reserved and given up until one cannot
     * be allocated. */
    ipc_owed_t* owed = 0;
    int rc = IPC_OK;
    g_malloc_fail = 1;
    for (uint32_t i = 0; i < 65536u && rc == IPC_OK; ++i) {
        rc = ipc_owed_reserve(ep, ep, WASMOS_IPC_HANGUP, &owed);
        ipc_owed_cancel(owed);
    }
    CHECK(rc == IPC_ERR_FULL, "kmem has nothing left");
    CHECK(ipc_kernel_send_owed(ep, &m) == WASMOS_NOMEM, "the send is refused NOMEM");
    g_malloc_fail = 0;
    CHECK(count_of(ep) == 0u, "nothing is queued");
    CHECK(ipc_recv(ep, &m) == IPC_EMPTY, "and nothing arrives later");
    ipc_endpoints_release_owner(ctx);
}

/* ipc_kernel_send_owed has no host call or system call, so a guest reaches the
 * transport only through ipc_send_from, which stops at IPC_QUEUE_DEPTH: a
 * guest's request to a full endpoint is refused and takes neither the spare
 * slot nor a place on the pending list, which stay the kernel's. */
static void test_a_guest_send_cannot_pass_a_full_queue(void) {
    uint32_t guest_ctx = fresh_ctx();
    uint32_t server_ctx = fresh_ctx();
    uint32_t guest_ep = 0, server_ep = 0;
    uint32_t i, from_guest = 0, owed = 0;
    ipc_message_t m;

    CHECK(ipc_endpoint_create(guest_ctx, &guest_ep) == IPC_OK, "the guest endpoint exists");
    CHECK(ipc_endpoint_create(server_ctx, &server_ep) == IPC_OK, "the server endpoint exists");
    for (i = 0; i < IPC_QUEUE_DEPTH; ++i) {
        m = msg_of(guest_ep, 0x7102u, i);
        CHECK(ipc_send_from(guest_ctx, server_ep, &m) == IPC_OK, "the guest fills the queue");
    }
    m = owed_request_of(guest_ep, 1u);
    CHECK(ipc_send_from(guest_ctx, server_ep, &m) == IPC_ERR_FULL,
          "the guest's next request is refused");
    CHECK(count_of(server_ep) == IPC_QUEUE_DEPTH, "and lands nowhere");
    m = owed_request_of(IPC_ENDPOINT_NONE, 2u);
    CHECK(ipc_kernel_send_owed(server_ep, &m) == IPC_OK, "the kernel's owed request still lands");
    while (ipc_recv(server_ep, &m) == IPC_OK) {
        if (m.type == 0x7101u) {
            CHECK(m.arg0 == 2u, "only the kernel's owed request arrives past the depth");
            owed++;
        } else {
            from_guest++;
        }
    }
    CHECK(from_guest == IPC_QUEUE_DEPTH && owed == 1u, "nothing of the guest's passed the depth");
    ipc_endpoints_release_owner(guest_ctx);
    ipc_endpoints_release_owner(server_ctx);
}

/* ---- Reserved replies (ipc_reply_*) -------------------------------------- *
 * A kernel-resident server (the process manager) reserves the reply to each
 * request it takes and answers through the reservation
 * (docs/architecture/09-process-and-ipc.md, "Reserved Replies"). */

/* Sends a request from `client` (owned by client_ctx) to `server`, as a guest:
 * the source-ownership and reply-bound checks apply. */
static int client_ask(uint32_t client_ctx, uint32_t client, uint32_t server, uint32_t request_id) {
    ipc_message_t m = msg_of(client, 0x203u, request_id);
    m.request_id = request_id;
    return ipc_send_from(client_ctx, server, &m);
}

/* Takes the next request off `server` and answers it with a reserved reply
 * whose arg0 echoes the request id. Returns the reservation status. */
static int serve_one(uint32_t server) {
    ipc_message_t req;
    ipc_owed_t* reply = 0;
    if (ipc_recv(server, &req) != IPC_OK) {
        return IPC_EMPTY;
    }
    int rc = ipc_reply_reserve(req.source, server, req.request_id, &reply);
    if (rc == IPC_OK) {
        ipc_reply_post(reply, 0x280u, req.request_id, 2u, 3u, 4u);
    }
    return rc;
}

/* Regression: #137 -- the process manager sent each reply once and gave up on
 * IPC_ERR_FULL, so a client whose endpoint was full when the answer was ready
 * never received it. A reserved reply is delivered past the full queue, behind
 * everything queued before it, with the request's id. */
static void test_a_reserved_reply_reaches_a_full_client(void) {
    uint32_t server_ctx = fresh_ctx();
    uint32_t client_ctx = fresh_ctx();
    uint32_t server = 0, client = 0, i;
    ipc_message_t m;

    CHECK(ipc_endpoint_create(server_ctx, &server) == IPC_OK, "the server endpoint exists");
    CHECK(ipc_endpoint_create(client_ctx, &client) == IPC_OK, "the client endpoint exists");
    CHECK(ipc_endpoint_reserve_replies(server_ctx, server, test_answers_request) == IPC_OK,
          "the server reserves replies");
    CHECK(client_ask(client_ctx, client, server, 0x137u) == IPC_OK, "the request is admitted");
    for (i = 0; i < IPC_QUEUE_DEPTH; ++i) {
        CHECK(ksend(client, i) == IPC_OK, "the client's queue fills");
    }
    CHECK(ksend(client, 99u) == IPC_ERR_FULL, "and refuses an ordinary reply");
    CHECK(serve_one(server) == IPC_OK, "the reply is reserved and posted");

    for (i = 0; i < IPC_QUEUE_DEPTH; ++i) {
        CHECK(ipc_recv(client, &m) == IPC_OK && m.type == 7u, "earlier traffic comes first");
    }
    CHECK(ipc_recv(client, &m) == IPC_OK, "then the reply");
    CHECK(m.type == 0x280u && m.request_id == 0x137u && m.arg0 == 0x137u,
          "with its type, the request's id and its arguments");
    CHECK(m.source == server && m.destination == client, "from the server, to the client");
    CHECK(ipc_recv(client, &m) == IPC_EMPTY, "and nothing else");
    ipc_endpoints_release_owner(client_ctx);
    ipc_endpoints_release_owner(server_ctx);
}

/* A client that floods a reply-reserving server and never drains is refused at
 * the bound, at its own send, and nothing it was admitted for is lost: once it
 * drains, every request has its reply and it may ask again. Another client is
 * admitted throughout, and the refusals are counted on the server. */
static void test_a_flooding_client_is_refused_at_the_bound(void) {
    uint32_t server_ctx = fresh_ctx();
    uint32_t client_ctx = fresh_ctx();
    uint32_t other_ctx = fresh_ctx();
    uint32_t server = 0, client = 0, other = 0, i;
    uint32_t admitted = 0, replies = 0, ordinary = 0;
    ipc_endpoint_info_t info;
    ipc_message_t m;

    CHECK(ipc_endpoint_create(server_ctx, &server) == IPC_OK, "the server endpoint exists");
    CHECK(ipc_endpoint_create(client_ctx, &client) == IPC_OK, "the client endpoint exists");
    CHECK(ipc_endpoint_create(other_ctx, &other) == IPC_OK, "another client exists");
    CHECK(ipc_endpoint_reserve_replies(server_ctx, server, test_answers_request) == IPC_OK,
          "the server reserves replies");
    for (i = 0; i < IPC_QUEUE_DEPTH; ++i) {
        CHECK(ksend(client, i) == IPC_OK, "the client's queue fills");
    }
    /* The server keeps up: every admitted request is answered at once. */
    for (i = 0; i < 4u * IPC_REPLIES_OWED_MAX; ++i) {
        if (client_ask(client_ctx, client, server, 0x1000u + admitted) != IPC_OK) {
            break;
        }
        admitted++;
        CHECK(serve_one(server) == IPC_OK, "each admitted request is answered");
    }
    /* The first reply took the slot past the queue; each further one waits on
     * the pending list, counted, until the bound refuses the next request. */
    CHECK(admitted == IPC_REPLIES_OWED_MAX + 1u, "admitted up to the bound, then refused");
    CHECK(client_ask(client_ctx, client, server, 0x2000u) == IPC_ERR_FULL,
          "the refusal is IPC_ERR_FULL and holds while nothing drains");
    CHECK(ipc_endpoint_info(server, &info) == IPC_OK && info.refused_count >= 2u,
          "the server counts the refused requests");
    CHECK(count_of(server) == 0, "and holds none of them");
    CHECK(client_ask(other_ctx, other, server, 0x3000u) == IPC_OK, "another client is admitted");
    CHECK(serve_one(server) == IPC_OK, "and answered");
    CHECK(ipc_recv_for(other_ctx, other, &m) == IPC_OK && m.request_id == 0x3000u,
          "with its own reply");

    while (ipc_recv_for(client_ctx, client, &m) == IPC_OK) {
        if (m.type == 7u) {
            CHECK(replies == 0u, "no reply overtakes earlier traffic");
            ordinary++;
            continue;
        }
        CHECK(m.request_id == 0x1000u + replies, "replies arrive in the order they were posted");
        replies++;
    }
    CHECK(ordinary == IPC_QUEUE_DEPTH, "every earlier message is delivered");
    CHECK(replies == admitted, "every admitted request is answered");
    CHECK(client_ask(client_ctx, client, server, 0x4000u) == IPC_OK,
          "a drained client is admitted again");
    ipc_endpoints_release_owner(other_ctx);
    ipc_endpoints_release_owner(client_ctx);
    ipc_endpoints_release_owner(server_ctx);
}

/* A reply the server still holds -- a deferred answer -- counts toward the
 * bound as much as one waiting in the client's pending list, and a cancelled
 * one gives its place back. */
static void test_held_reservations_count_until_cancelled(void) {
    uint32_t server_ctx = fresh_ctx();
    uint32_t client_ctx = fresh_ctx();
    uint32_t server = 0, client = 0, i;
    ipc_owed_t* held[IPC_REPLIES_OWED_MAX];

    CHECK(ipc_endpoint_create(server_ctx, &server) == IPC_OK, "the server endpoint exists");
    CHECK(ipc_endpoint_create(client_ctx, &client) == IPC_OK, "the client endpoint exists");
    CHECK(ipc_endpoint_reserve_replies(server_ctx, server, test_answers_request) == IPC_OK,
          "the server reserves replies");
    for (i = 0; i < IPC_REPLIES_OWED_MAX; ++i) {
        held[i] = 0;
        CHECK(ipc_reply_reserve(client, server, i, &held[i]) == IPC_OK && held[i],
              "a reply is reserved and held");
    }
    CHECK(client_ask(client_ctx, client, server, 1u) == IPC_ERR_FULL,
          "a client owed the bound in held replies is refused");
    ipc_owed_cancel(held[0]);
    CHECK(client_ask(client_ctx, client, server, 2u) == IPC_OK,
          "a cancelled reservation gives its place back");
    ipc_reply_post(held[1], 0x280u, 0u, 0u, 0u, 0u);
    CHECK(count_of(client) == 1u, "a posted reply enters the client's ring");
    CHECK(client_ask(client_ctx, client, server, 3u) == IPC_OK,
          "and no longer counts toward the bound");
    for (i = 2; i < IPC_REPLIES_OWED_MAX; ++i) {
        ipc_owed_cancel(held[i]);
    }
    ipc_endpoints_release_owner(client_ctx);
    ipc_endpoints_release_owner(server_ctx);
}

/* An endpoint not marked as reserving replies admits as it always did, and the
 * kernel is never bounded. */
static void test_only_a_reply_reserving_endpoint_bounds_its_senders(void) {
    uint32_t server_ctx = fresh_ctx();
    uint32_t client_ctx = fresh_ctx();
    uint32_t server = 0, plain = 0, client = 0, i;
    ipc_owed_t* held[IPC_REPLIES_OWED_MAX];
    ipc_message_t m = msg_of(IPC_ENDPOINT_NONE, 0x203u, 1u);

    CHECK(ipc_endpoint_create(server_ctx, &server) == IPC_OK, "the server endpoint exists");
    CHECK(ipc_endpoint_create(server_ctx, &plain) == IPC_OK, "an ordinary endpoint exists");
    CHECK(ipc_endpoint_create(client_ctx, &client) == IPC_OK, "the client endpoint exists");
    CHECK(ipc_endpoint_reserve_replies(client_ctx, server, test_answers_request) == IPC_ERR_PERM,
          "only the owner marks an endpoint");
    CHECK(ipc_endpoint_reserve_replies(server_ctx, server, test_answers_request) == IPC_OK,
          "the owner does");
    for (i = 0; i < IPC_REPLIES_OWED_MAX; ++i) {
        CHECK(ipc_reply_reserve(client, server, i, &held[i]) == IPC_OK, "a reply is held");
    }
    CHECK(client_ask(client_ctx, client, server, 1u) == IPC_ERR_FULL, "the marked one refuses");
    CHECK(client_ask(client_ctx, client, plain, 1u) == IPC_OK, "an ordinary endpoint admits");
    m.source = client;
    CHECK(ipc_send(server, &m) == IPC_OK, "the kernel is admitted");
    for (i = 0; i < IPC_REPLIES_OWED_MAX; ++i) {
        ipc_owed_cancel(held[i]);
    }
    ipc_endpoints_release_owner(client_ctx);
    ipc_endpoints_release_owner(server_ctx);
}

/* A source owed the bound is refused only for requests: its replies and
 * notices to the server -- a service answering a request of the server's own --
 * are admitted, so the server is never cut off from the answers it waits for. */
static void test_the_bound_refuses_only_requests(void) {
    uint32_t server_ctx = fresh_ctx();
    uint32_t client_ctx = fresh_ctx();
    uint32_t server = 0, client = 0, i;
    ipc_owed_t* held[IPC_REPLIES_OWED_MAX];
    ipc_message_t m;

    CHECK(ipc_endpoint_create(server_ctx, &server) == IPC_OK, "the server endpoint exists");
    CHECK(ipc_endpoint_create(client_ctx, &client) == IPC_OK, "the client endpoint exists");
    CHECK(ipc_endpoint_reserve_replies(server_ctx, server, 0) == IPC_ERR_INVALID,
          "a server must name its requests");
    CHECK(ipc_endpoint_reserve_replies(server_ctx, server, test_answers_request) == IPC_OK,
          "the server reserves replies");
    for (i = 0; i < IPC_REPLIES_OWED_MAX; ++i) {
        CHECK(ipc_reply_reserve(client, server, i, &held[i]) == IPC_OK, "a reply is held");
    }
    CHECK(client_ask(client_ctx, client, server, 1u) == IPC_ERR_FULL, "a request is refused");
    m = msg_of(client, 0x280u, 7u);
    m.request_id = 0x30000001u;
    CHECK(ipc_send_from(client_ctx, server, &m) == IPC_OK,
          "a reply to the server's own request is admitted");
    CHECK(ipc_recv_for(server_ctx, server, &m) == IPC_OK && m.type == 0x280u &&
              m.request_id == 0x30000001u,
          "and delivered");
    for (i = 0; i < IPC_REPLIES_OWED_MAX; ++i) {
        ipc_owed_cancel(held[i]);
    }
    ipc_endpoints_release_owner(client_ctx);
    ipc_endpoints_release_owner(server_ctx);
}

/* A reply whose client ended is dropped, and nothing reaches a fresh endpoint
 * that is issued the same id; a pending reply dies with its destination. */
static void test_a_reply_to_an_ended_client_is_dropped(void) {
    uint32_t server_ctx = fresh_ctx();
    uint32_t client_ctx = fresh_ctx();
    uint32_t stranger = fresh_ctx();
    uint32_t server = 0, client = 0, again = 0, i;
    ipc_owed_t* reply = 0;
    ipc_owed_t* slot = 0;
    ipc_owed_t* pending = 0;

    CHECK(ipc_endpoint_create(server_ctx, &server) == IPC_OK, "the server endpoint exists");
    CHECK(ipc_endpoint_create(client_ctx, &client) == IPC_OK, "the client endpoint exists");
    CHECK(ipc_reply_reserve(client, server, 1u, &reply) == IPC_OK, "a reply is held");
    for (i = 0; i < IPC_QUEUE_DEPTH; ++i) {
        CHECK(ksend(client, i) == IPC_OK, "the client's queue fills");
    }
    CHECK(ipc_reply_reserve(client, server, 2u, &slot) == IPC_OK, "another is reserved");
    CHECK(ipc_reply_reserve(client, server, 3u, &pending) == IPC_OK, "and a third");
    ipc_reply_post(slot, 0x280u, 0u, 0u, 0u, 0u);
    ipc_reply_post(pending, 0x280u, 0u, 0u, 0u, 0u);
    CHECK(count_of(client) == IPC_QUEUE_SLOTS, "one takes the last slot, one waits");
    ipc_endpoints_release_owner(client_ctx);
    ipc_test_set_next_endpoint_id(client, 1);
    CHECK(ipc_endpoint_create(stranger, &again) == IPC_OK && again == client,
          "another context is issued the same id");
    ipc_reply_post(reply, 0x280u, 0u, 0u, 0u, 0u);
    CHECK(count_of(again) == 0, "and receives nothing reserved for the ended client");
    ipc_endpoints_release_owner(stranger);
    ipc_endpoints_release_owner(server_ctx);
}

static void test_reply_reserve_validates_and_reports_exhaustion(void) {
    uint32_t ctx = fresh_ctx();
    uint32_t note = 0, ep = 0;
    ipc_owed_t* owed = (ipc_owed_t*)(uintptr_t)1u;

    CHECK(ipc_reply_reserve(IPC_ENDPOINT_NONE, 0u, 1u, &owed) == IPC_ERR_INVALID,
          "no endpoint is refused");
    CHECK(owed == 0, "and leaves no record");
    CHECK(ipc_reply_reserve(0x7FFFFF00u, 0u, 1u, &owed) == IPC_ERR_NOENT,
          "an unknown endpoint is refused");
    CHECK(ipc_notification_create(ctx, &note) == IPC_OK, "a notification endpoint exists");
    CHECK(ipc_reply_reserve(note, 0u, 1u, &owed) == IPC_ERR_UNSUPPORTED,
          "a notification endpoint cannot carry a reply");
    CHECK(ipc_reply_reserve(note, 0u, 1u, 0) == IPC_ERR_INVALID, "a NULL out param is refused");
    CHECK(ipc_endpoint_create(ctx, &ep) == IPC_OK, "a message endpoint exists");
    /* With the slab refusing, kmem falls back to its early arena; the
     * reservation fails once that is used up too. */
    int rc = IPC_OK;
    g_malloc_fail = 1;
    for (uint32_t i = 0; i < 65536u && rc == IPC_OK; ++i) {
        rc = ipc_reply_reserve(ep, 0u, 1u, &owed);
        ipc_owed_cancel(owed);
    }
    g_malloc_fail = 0;
    CHECK(rc == IPC_ERR_FULL, "a record that cannot be allocated is IPC_ERR_FULL");
    CHECK(owed == 0, "and leaves no record");
    CHECK(ipc_endpoint_reserve_replies(ctx, note, test_answers_request) == IPC_ERR_UNSUPPORTED,
          "a notification endpoint takes no requests");
    CHECK(ipc_endpoint_reserve_replies(ctx, 0x7FFFFF00u, test_answers_request) == IPC_ERR_NOENT,
          "an unknown endpoint cannot be marked");
    ipc_reply_post(0, 1u, 2u, 3u, 4u, 5u);
    ipc_endpoints_release_owner(ctx);
}

/* A supervisor restarts or gives up on a unit when it reads CHILD_EXITED, and
 * counts it up on CHILD_READY. Either from a guest would let any process stop
 * or restart a live service. */
static void test_a_guest_cannot_send_a_child_event(void) {
    uint32_t forger = fresh_ctx();
    uint32_t svc = fresh_ctx();
    uint32_t forger_ep = 0, svc_ep = 0;
    ipc_message_t msg;

    CHECK(ipc_endpoint_create(forger, &forger_ep) == IPC_OK, "the forger's endpoint exists");
    CHECK(ipc_endpoint_create(svc, &svc_ep) == IPC_OK, "the supervisor's endpoint exists");
    memset(&msg, 0, sizeof(msg));
    msg.source = forger_ep;
    msg.type = PROC_IPC_CHILD_EXITED;
    CHECK(ipc_send_from(forger, svc_ep, &msg) == IPC_ERR_PERM, "a forged CHILD_EXITED is refused");
    msg.type = PROC_IPC_CHILD_READY;
    CHECK(ipc_send_from(forger, svc_ep, &msg) == IPC_ERR_PERM, "a forged CHILD_READY is refused");
    CHECK(count_of(svc_ep) == 0, "and the supervisor sees neither");
    ipc_endpoints_release_owner(forger);
    ipc_endpoints_release_owner(svc);
}

/* A driver services its device when it reads an interrupt event, and acks a
 * line interrupt, so one a guest could send would drive another driver's
 * device with nothing pending.
 * Regression: #542 (review) -- the IRQ (0xFF00) and MSI (0xFF01) events,
 * which only the kernel sends, were accepted from any guest that could reach
 * a driver's endpoint. */
static void test_a_guest_cannot_send_an_interrupt_event(void) {
    uint32_t forger = fresh_ctx();
    uint32_t drv = fresh_ctx();
    uint32_t forger_ep = 0, drv_ep = 0;
    ipc_message_t msg;

    CHECK(ipc_endpoint_create(forger, &forger_ep) == IPC_OK, "the forger's endpoint exists");
    CHECK(ipc_endpoint_create(drv, &drv_ep) == IPC_OK, "the driver's endpoint exists");
    memset(&msg, 0, sizeof(msg));
    msg.source = forger_ep;
    msg.type = WASMOS_IPC_IRQ_EVENT_TYPE;
    CHECK(ipc_send_from(forger, drv_ep, &msg) == IPC_ERR_PERM, "a forged IRQ event is refused");
    msg.type = WASMOS_IPC_MSI_EVENT_TYPE;
    CHECK(ipc_send_from(forger, drv_ep, &msg) == IPC_ERR_PERM, "a forged MSI event is refused");
    CHECK(count_of(drv_ep) == 0, "and the driver sees neither");
    msg.source = IPC_ENDPOINT_NONE;
    msg.type = WASMOS_IPC_IRQ_EVENT_TYPE;
    CHECK(ipc_send_from(IPC_CONTEXT_KERNEL, drv_ep, &msg) == IPC_OK, "the kernel's is delivered");
    CHECK(count_of(drv_ep) == 1, "and the driver sees it");
    ipc_endpoints_release_owner(forger);
    ipc_endpoints_release_owner(drv);
}

static void test_error_code_contract(void) {
    struct {
        const char* what;
        int expect;
        int (*run)(void);
    } cases[] = {
        {"endpoint_create(NULL out)", IPC_ERR_INVALID, c_create_null_out},
        {"notification_create(NULL out)", IPC_ERR_INVALID, c_note_create_null_out},
        {"endpoint_create(valid)", IPC_OK, c_create_ok},
        {"notification_create(valid)", IPC_OK, c_note_create_ok},
        {"endpoint_create(allocation fails)", IPC_ERR_FULL, c_create_alloc_fail},
        {"notification_create(allocation fails)", IPC_ERR_FULL, c_note_create_alloc_fail},

        {"endpoint_owner(unknown)", IPC_ERR_NOENT, c_owner_unknown},
        {"endpoint_owner(id 0)", IPC_ERR_NOENT, c_owner_reserved_zero},
        {"endpoint_owner(NONE)", IPC_ERR_NOENT, c_owner_reserved_none},
        {"endpoint_owner(NULL out)", IPC_ERR_INVALID, c_owner_null_out},
        {"endpoint_owner(valid)", IPC_OK, c_owner_ok},
        {"endpoint_count(unknown)", IPC_ERR_NOENT, c_count_unknown},
        {"endpoint_count(NULL out)", IPC_ERR_INVALID, c_count_null_out},
        {"endpoint_count(valid)", IPC_OK, c_count_ok},

        {"send_from(NULL message)", IPC_ERR_INVALID, c_send_null_message},
        {"send_from(unknown destination)", IPC_ERR_NOENT, c_send_unknown_dest},
        {"send_from(notification destination)", IPC_ERR_UNSUPPORTED, c_send_notification_dest},
        {"send_from(no source)", IPC_ERR_PERM, c_send_no_source},
        {"send_from(foreign source)", IPC_ERR_PERM, c_send_foreign_source},
        {"send_from(unknown source)", IPC_ERR_PERM, c_send_unknown_source},
        {"send_from(queue full)", IPC_ERR_FULL, c_send_full},
        {"send_from(source owed the reply bound)", IPC_ERR_FULL, c_send_reply_bound},
        {"send_from(valid)", IPC_OK, c_send_ok},

        {"recv_for(NULL out)", IPC_ERR_INVALID, c_recv_null_out},
        {"recv_for(unknown)", IPC_ERR_NOENT, c_recv_unknown},
        {"recv_for(notification endpoint)", IPC_ERR_UNSUPPORTED, c_recv_notification},
        {"recv_for(non-owner)", IPC_ERR_PERM, c_recv_non_owner},
        {"recv_for(empty)", IPC_EMPTY, c_recv_empty},
        {"recv_for(valid)", IPC_OK, c_recv_ok},

        {"recv_blocking_for(NULL out)", IPC_ERR_INVALID, c_brecv_null_out},
        {"recv_blocking_for(unknown)", IPC_ERR_NOENT, c_brecv_unknown},
        {"recv_blocking_for(notification endpoint)", IPC_ERR_UNSUPPORTED, c_brecv_notification},
        {"recv_blocking_for(non-owner)", IPC_ERR_PERM, c_brecv_non_owner},
        {"recv_blocking_for(spurious wake)", IPC_EMPTY, c_brecv_spurious},
        {"recv_blocking_for(endpoint destroyed while parked)",
         IPC_ERR_PEER_GONE,
         c_brecv_endpoint_destroyed},
        {"recv_blocking_for(valid)", IPC_OK, c_brecv_ok},

        {"endpoint_wait_for(unknown)", IPC_ERR_NOENT, c_epwait_unknown},
        {"endpoint_wait_for(notification endpoint)", IPC_ERR_UNSUPPORTED, c_epwait_notification},
        {"endpoint_wait_for(non-owner)", IPC_ERR_PERM, c_epwait_non_owner},
        {"endpoint_wait_for(readable)", IPC_OK, c_epwait_ok},

        {"notify_from(unknown)", IPC_ERR_NOENT, c_notify_unknown},
        {"notify_from(message endpoint)", IPC_ERR_UNSUPPORTED, c_notify_message_ep},
        {"notify_from(foreign endpoint)", IPC_ERR_PERM, c_notify_foreign},
        {"notify_from(valid)", IPC_OK, c_notify_ok},
        {"notify_from(granted context)", IPC_OK, c_notify_granted},
        {"notify_grant(unknown)", IPC_ERR_NOENT, c_grant_unknown},
        {"notify_grant(message endpoint)", IPC_ERR_UNSUPPORTED, c_grant_message_ep},
        {"notify_grant(foreign endpoint)", IPC_ERR_PERM, c_grant_foreign},
        {"notify_grant(grantee endpoint unknown)", IPC_ERR_NOENT, c_grant_grantee_unknown},
        {"notify_grant(quota reached)", IPC_ERR_FULL, c_grant_full},
        {"notify_grant(valid)", IPC_OK, c_grant_ok},
        {"notify_revoke(unknown)", IPC_ERR_NOENT, c_revoke_unknown},
        {"notify_revoke(message endpoint)", IPC_ERR_UNSUPPORTED, c_revoke_message_ep},
        {"notify_revoke(foreign endpoint)", IPC_ERR_PERM, c_revoke_foreign},
        {"notify_revoke(no grant held)", IPC_OK, c_revoke_ungranted},
        {"notification_take(NULL out)", IPC_ERR_INVALID, c_take_null_out},
        {"notification_take(unknown)", IPC_ERR_NOENT, c_take_unknown},
        {"notification_take(message endpoint)", IPC_ERR_UNSUPPORTED, c_take_message_ep},
        {"notification_take(foreign endpoint)", IPC_ERR_PERM, c_take_foreign},
        {"notification_take(unsignalled)", IPC_OK, c_take_unsignalled},
        {"wait_for(unknown)", IPC_ERR_NOENT, c_wait_unknown},
        {"wait_for(message endpoint)", IPC_ERR_UNSUPPORTED, c_wait_message_ep},
        {"wait_for(foreign endpoint)", IPC_ERR_PERM, c_wait_foreign},
        {"wait_for(unsignalled)", IPC_EMPTY, c_wait_empty},
        {"wait_for(signalled)", IPC_OK, c_wait_ok},

        {"select_create(NULL out)", IPC_ERR_INVALID, c_sel_create_null_out},
        {"select_create(valid)", IPC_OK, c_sel_create_ok},
        {"select_create(table exhausted)", IPC_ERR_FULL, c_sel_create_exhausted},
        {"select_add(id 0)", IPC_ERR_NOENT, c_sel_add_zero_id},
        {"select_add(out of range id)", IPC_ERR_NOENT, c_sel_add_out_of_range},
        {"select_add(foreign owner)", IPC_ERR_PERM, c_sel_add_foreign_owner},
        {"select_add(already watched)", IPC_OK, c_sel_add_duplicate},
        {"select_add(endpoint does not resolve)", IPC_ERR_NOENT, c_sel_add_unresolvable},
        {"select_add(watch slots full)", IPC_ERR_FULL, c_sel_add_capacity},
        {"select_add(watcher allocation fails)", IPC_ERR_FULL, c_sel_add_watcher_alloc_fail},
        {"select_add(valid)", IPC_OK, c_sel_add_ok},

        {"select_wait(NULL out)", IPC_ERR_INVALID, c_sel_wait_null_out},
        {"select_wait(bad id)", IPC_ERR_NOENT, c_sel_wait_bad_id},
        {"select_wait(foreign owner)", IPC_ERR_PERM, c_sel_wait_foreign_owner},
        {"select_wait(nothing signalled)", IPC_EMPTY, c_sel_wait_unsignalled},
        {"select_wait(signalled)", IPC_OK, c_sel_wait_ok},

        {"select_listen(NULL endpoints)", IPC_ERR_INVALID, c_listen_null_endpoints},
        {"select_listen(NULL out)", IPC_ERR_INVALID, c_listen_null_out},
        {"select_listen(zero count)", IPC_ERR_INVALID, c_listen_zero_count},
        {"select_listen(propagates FULL)", IPC_ERR_FULL, c_listen_propagates_full},
        {"select_listen(valid)", IPC_OK, c_listen_ok},

        {"select_recv(NULL message)", IPC_ERR_INVALID, c_sel_recv_null_message},
        {"select_recv(bad id)", IPC_ERR_NOENT, c_sel_recv_bad_id},
        {"select_recv(nothing signalled)", IPC_EMPTY, c_sel_recv_unsignalled},
        {"select_recv(endpoint not owned)", IPC_ERR_PERM, c_sel_recv_endpoint_not_owned},
        {"select_recv(valid)", IPC_OK, c_sel_recv_ok},
    };

    for (unsigned i = 0; i < sizeof(cases) / sizeof(cases[0]); ++i) {
        reset_threads();
        contract_env_build();
        int rc = cases[i].run();
        g_checks++;
        if (rc != cases[i].expect) {
            g_failures++;
            printf("  [FAIL] %s: expected %s, got %s (%s:%d)\n",
                   cases[i].what,
                   code_name(cases[i].expect),
                   code_name(rc),
                   __FILE__,
                   __LINE__);
        }
        contract_env_teardown();
    }
}

/* The kernel wrappers are documented as their _from counterparts with
 * IPC_CONTEXT_KERNEL. If one ever grew a check of its own, callers would see
 * two different contracts for the same operation. */
static void test_the_kernel_wrappers_match_their_from_variants(void) {
    uint32_t ctx = fresh_ctx();
    uint32_t msg_ep = 0, note_ep = 0;
    (void)ipc_endpoint_create(ctx, &msg_ep);
    CHECK(ipc_notification_create(ctx, &note_ep) == IPC_OK, "the notification endpoint is created");
    ipc_message_t m = msg_of(IPC_ENDPOINT_NONE, 1u, 1u);
    ipc_message_t got;

    CHECK(ipc_send(BAD_EP, &m) == ipc_send_from(IPC_CONTEXT_KERNEL, BAD_EP, &m),
          "send matches send_from on an unknown endpoint");
    CHECK(ipc_send(note_ep, &m) == ipc_send_from(IPC_CONTEXT_KERNEL, note_ep, &m),
          "send matches send_from on a type mismatch");
    CHECK(ipc_send(msg_ep, &m) == ipc_send_from(IPC_CONTEXT_KERNEL, msg_ep, &m),
          "send matches send_from on the happy path");

    CHECK(ipc_recv(BAD_EP, &got) == ipc_recv_for(IPC_CONTEXT_KERNEL, BAD_EP, &got),
          "recv matches recv_for on an unknown endpoint");
    CHECK(ipc_recv(msg_ep, &got) == ipc_recv_for(IPC_CONTEXT_KERNEL, msg_ep, &got),
          "recv matches recv_for while messages remain");
    CHECK(ipc_recv(msg_ep, &got) == ipc_recv_for(IPC_CONTEXT_KERNEL, msg_ep, &got),
          "recv matches recv_for once drained");

    CHECK(ipc_notify(BAD_EP) == ipc_notify_from(IPC_CONTEXT_KERNEL, BAD_EP),
          "notify matches notify_from on an unknown endpoint");
    CHECK(ipc_notify(msg_ep) == ipc_notify_from(IPC_CONTEXT_KERNEL, msg_ep),
          "notify matches notify_from on a type mismatch");
    CHECK(ipc_notify(note_ep) == ipc_notify_from(IPC_CONTEXT_KERNEL, note_ep),
          "notify matches notify_from on the happy path");

    CHECK(ipc_wait(BAD_EP) == ipc_wait_for(IPC_CONTEXT_KERNEL, BAD_EP),
          "wait matches wait_for on an unknown endpoint");
    CHECK(ipc_wait(note_ep) == ipc_wait_for(IPC_CONTEXT_KERNEL, note_ep),
          "wait matches wait_for while signals remain");
    CHECK(ipc_wait(note_ep) == ipc_wait_for(IPC_CONTEXT_KERNEL, note_ep),
          "wait matches wait_for once drained");

    ipc_endpoints_release_owner(ctx);
}

/* ------------------------------------------------------------ borrow offers
 *
 * docs/architecture/33-completion-ports.md, "Opening a channel" and "What
 * bounds offers": the WASMOS_IPC_BORROW_OFFER notice a BUFFER_BORROW_OFFER
 * borrow owes its grantee endpoint, bounded per (lender, endpoint). */

/* One lender and one grantee, each with a message endpoint. */
typedef struct {
    uint32_t lender_ctx, grantee_ctx;
    uint32_t lender_ep, grantee_ep;
} offer_pair_t;

static void offer_pair(offer_pair_t* p) {
    p->lender_ctx = fresh_ctx();
    p->grantee_ctx = fresh_ctx();
    CHECK(ipc_endpoint_create(p->lender_ctx, &p->lender_ep) == IPC_OK, "the lender exists");
    CHECK(ipc_endpoint_create(p->grantee_ctx, &p->grantee_ep) == IPC_OK, "the grantee exists");
}

static void offer_pair_release(const offer_pair_t* p) {
    ipc_endpoints_release_owner(p->lender_ctx);
    ipc_endpoints_release_owner(p->grantee_ctx);
}

/* An open must reach a service that is busy: the notice is owed, so a full
 * queue neither refuses nor loses it, and it arrives behind earlier traffic
 * with the buffer, the borrow, the lender and the rights. The count falls as
 * each notice enters the ring -- into the spare slot at once, from the pending
 * list as the receiver drains. */
static void test_an_offer_arrives_on_a_full_queue(void) {
    offer_pair_t p;
    ipc_owed_t* offers[3];
    uint32_t grantee = 0;
    ipc_message_t m;
    uint32_t i;

    offer_pair(&p);
    for (i = 0; i < IPC_QUEUE_DEPTH; ++i) {
        CHECK(ksend(p.grantee_ep, i) == IPC_OK, "the grantee's queue fills");
    }
    CHECK(ksend(p.grantee_ep, 99u) == IPC_ERR_FULL, "and refuses an ordinary message");
    for (i = 0; i < 3u; ++i) {
        CHECK(ipc_offer_reserve(p.grantee_ep, p.lender_ctx, &grantee, &offers[i]) == IPC_OK,
              "an offer is reserved toward the full endpoint");
        CHECK(grantee == p.grantee_ctx, "naming the endpoint's owner as the grantee");
    }
    CHECK(ipc_test_offers_in_flight(p.grantee_ep, p.lender_ctx) == 3u, "three count");
    for (i = 0; i < 3u; ++i) {
        ipc_owed_post(offers[i], 0x40u + i, 0x80u + i, p.lender_ctx, 0x3u);
    }
    CHECK(ipc_test_offers_in_flight(p.grantee_ep, p.lender_ctx) == 2u,
          "the first enters the spare slot and stops counting; two wait pending");
    for (i = 0; i < IPC_QUEUE_DEPTH; ++i) {
        CHECK(ipc_recv(p.grantee_ep, &m) == IPC_OK && m.type == 7u, "earlier traffic first");
    }
    CHECK(ipc_test_offers_in_flight(p.grantee_ep, p.lender_ctx) == 0u,
          "each pending offer stops counting as it moves into the ring");
    CHECK(ipc_test_offer_lenders(p.grantee_ep) == 0u, "and the lender's entry goes");
    for (i = 0; i < 3u; ++i) {
        CHECK(ipc_recv(p.grantee_ep, &m) == IPC_OK, "then each offer, in order");
        CHECK(m.type == WASMOS_IPC_BORROW_OFFER, "as a BORROW_OFFER");
        CHECK(m.arg0 == 0x40u + i && m.arg1 == 0x80u + i, "with the buffer and the borrow");
        CHECK(m.arg2 == p.lender_ctx && m.arg3 == 0x3u, "the lender's context and the rights");
        CHECK(m.source == IPC_ENDPOINT_NONE && m.destination == p.grantee_ep,
              "from the kernel, to the grantee");
    }
    CHECK(ipc_recv(p.grantee_ep, &m) == IPC_EMPTY, "and nothing else");
    offer_pair_release(&p);
}

/* An offer can only be delivered to a live message endpoint; any other target
 * is refused before anything exists, so the borrow is not created either. */
static void test_an_offer_refuses_a_target_that_cannot_receive_it(void) {
    offer_pair_t p;
    uint32_t note = 0, grantee = 7u;
    ipc_owed_t* offer = (ipc_owed_t*)(uintptr_t)1u;

    offer_pair(&p);
    CHECK(ipc_notification_create(p.grantee_ctx, &note) == IPC_OK, "a notification endpoint");
    CHECK(ipc_offer_reserve(note, p.lender_ctx, &grantee, &offer) == IPC_ERR_UNSUPPORTED,
          "a notification endpoint is refused");
    CHECK(offer == 0 && grantee == 0u, "and leaves no record");
    CHECK(ipc_offer_reserve(0x7FFFFF00u, p.lender_ctx, &grantee, &offer) == IPC_ERR_NOENT,
          "an unknown endpoint is refused");
    CHECK(offer == 0, "and leaves no record");
    CHECK(ipc_offer_reserve(IPC_ENDPOINT_NONE, p.lender_ctx, &grantee, &offer) == IPC_ERR_INVALID,
          "no endpoint is invalid");
    CHECK(ipc_offer_reserve(p.grantee_ep, 0u, &grantee, &offer) == IPC_ERR_INVALID,
          "the kernel cannot lend");
    CHECK(ipc_offer_reserve(p.grantee_ep, p.lender_ctx, &grantee, 0) == IPC_ERR_INVALID,
          "a NULL out param is refused");
    CHECK(ipc_test_context_watch_count(p.lender_ctx, note) == 0u &&
              ipc_test_context_watch_count(p.lender_ctx, 0x7FFFFF00u) == 0u,
          "and no refusal leaves a watch");
    offer_pair_release(&p);
}

/* An offer that cannot be allocated refuses the borrow and leaves the count as
 * it was: a failed open does not take one of the lender's places. */
static void test_an_offer_that_cannot_be_allocated_is_refused_cleanly(void) {
    offer_pair_t p;
    uint32_t grantee = 0;
    ipc_owed_t* held = 0;
    ipc_owed_t* offer = 0;
    int rc = IPC_OK;

    offer_pair(&p);
    CHECK(ipc_offer_reserve(p.grantee_ep, p.lender_ctx, &grantee, &held) == IPC_OK,
          "one offer is held");
    /* With the slab refusing, kmem falls back to its early arena; the
     * reservation fails once that is used up too. */
    g_malloc_fail = 1;
    for (uint32_t i = 0; i < 65536u && rc == IPC_OK; ++i) {
        rc = ipc_offer_reserve(p.grantee_ep, p.lender_ctx, &grantee, &offer);
        ipc_offer_cancel(offer);
    }
    g_malloc_fail = 0;
    CHECK(rc == WASMOS_NOMEM, "an offer that cannot be allocated is WASMOS_NOMEM");
    CHECK(offer == 0, "and leaves no record");
    CHECK(ipc_test_offers_in_flight(p.grantee_ep, p.lender_ctx) == 1u,
          "the count is the held offer's alone");
    ipc_offer_cancel(held);
    CHECK(ipc_test_offer_lenders(p.grantee_ep) == 0u, "which its cancel settles");
    offer_pair_release(&p);
}

/* The bound is per (lender, endpoint): the 33rd unreceived offer of one lender
 * is refused while another lender's goes through, and a cancel gives back a
 * place. */
static void test_the_offer_bound_is_per_lender(void) {
    offer_pair_t p;
    uint32_t other_ctx = fresh_ctx(), other_ep = 0, grantee = 0;
    ipc_owed_t* offers[IPC_OFFERS_OWED_MAX];
    ipc_owed_t* extra = (ipc_owed_t*)(uintptr_t)1u;
    uint32_t i;

    offer_pair(&p);
    CHECK(ipc_endpoint_create(other_ctx, &other_ep) == IPC_OK, "another lender exists");
    for (i = 0; i < IPC_OFFERS_OWED_MAX; ++i) {
        CHECK(ipc_offer_reserve(p.grantee_ep, p.lender_ctx, &grantee, &offers[i]) == IPC_OK,
              "an offer within the bound is reserved");
    }
    CHECK(ipc_offer_reserve(p.grantee_ep, p.lender_ctx, &grantee, &extra) == WASMOS_FULL,
          "the 33rd is WASMOS_FULL");
    CHECK(extra == 0, "and leaves no record");
    CHECK(ipc_test_offers_in_flight(p.grantee_ep, p.lender_ctx) == IPC_OFFERS_OWED_MAX,
          "the count stays at the bound");
    CHECK(ipc_offer_reserve(p.grantee_ep, other_ctx, &grantee, &extra) == IPC_OK,
          "another lender's offer to the same endpoint goes through");
    ipc_offer_cancel(extra);
    ipc_offer_cancel(offers[0]);
    CHECK(ipc_test_offers_in_flight(p.grantee_ep, p.lender_ctx) == IPC_OFFERS_OWED_MAX - 1u,
          "a cancel gives a place back");
    CHECK(ipc_offer_reserve(p.grantee_ep, p.lender_ctx, &grantee, &offers[0]) == IPC_OK,
          "which the next offer takes");
    for (i = 0; i < IPC_OFFERS_OWED_MAX; ++i) {
        ipc_offer_cancel(offers[i]);
    }
    CHECK(ipc_test_offer_lenders(p.grantee_ep) == 0u, "every place is given back");
    ipc_endpoints_release_owner(other_ctx);
    offer_pair_release(&p);
}

/* A lender opening and closing in a loop never exceeds the bound, however many
 * offers it makes over time: each delivered and received one gives its place
 * back. */
static void test_an_offer_loop_stays_within_the_bound(void) {
    offer_pair_t p;
    uint32_t grantee = 0;
    ipc_owed_t* offer = 0;
    ipc_message_t m;
    int refused = 0;

    offer_pair(&p);
    for (uint32_t i = 0; i < 4u * IPC_OFFERS_OWED_MAX; ++i) {
        if (ipc_offer_reserve(p.grantee_ep, p.lender_ctx, &grantee, &offer) != IPC_OK) {
            refused++;
            continue;
        }
        ipc_owed_post(offer, i, i, p.lender_ctx, 0x1u);
        refused += ipc_recv(p.grantee_ep, &m) != IPC_OK || m.type != WASMOS_IPC_BORROW_OFFER;
    }
    CHECK(refused == 0, "every offer is reserved and received");
    CHECK(ipc_test_offer_lenders(p.grantee_ep) == 0u, "and none still counts");
    CHECK(ipc_test_context_watch_count(p.lender_ctx, p.grantee_ep) == 1u,
          "all of them share one watch");
    offer_pair_release(&p);
}

/* The grantee learns of the lender's end exactly once, however many offers the
 * lender made: the watch is deduplicated per (lender, endpoint), and a repeat
 * allocates nothing. */
static void test_the_lenders_end_is_reported_once(void) {
    offer_pair_t p;
    uint32_t grantee = 0, dead_ep = 7u, owner = 0;
    ipc_owed_t* a = 0;
    ipc_owed_t* b = 0;

    offer_pair(&p);
    CHECK(ipc_offer_reserve(p.grantee_ep, p.lender_ctx, &grantee, &a) == IPC_OK, "one offer");
    CHECK(ipc_offer_reserve(p.grantee_ep, p.lender_ctx, &grantee, &b) == IPC_OK, "another");
    CHECK(ipc_test_context_watch_count(p.lender_ctx, p.grantee_ep) == 1u,
          "the pair holds one watch");
    int before = g_slab_requests;
    CHECK(ipc_context_watch_once(p.lender_ctx, p.grantee_ep, p.grantee_ctx) == IPC_OK,
          "a repeat watch is accepted");
    CHECK(g_slab_requests == before, "and allocates nothing");
    ipc_owed_post(a, 1u, 2u, p.lender_ctx, 0x1u);
    ipc_owed_post(b, 3u, 4u, p.lender_ctx, 0x1u);

    ipc_endpoints_release_owner(p.lender_ctx);
    CHECK(drain_hangups(p.grantee_ep, &dead_ep, &owner) == 1u, "the lender's end arrives once");
    CHECK(dead_ep == IPC_ENDPOINT_NONE && owner == p.lender_ctx, "naming the lender's context");
    CHECK(ipc_test_context_watch_count(p.lender_ctx, p.grantee_ep) == 0u, "the watch is spent");
    ipc_endpoints_release_owner(p.grantee_ctx);
}

/* The grantee's end discards the pair's watch: nothing is owed to an endpoint
 * that is gone, not even to a later endpoint that is issued its id. */
static void test_the_grantees_end_discards_the_watch(void) {
    offer_pair_t p;
    uint32_t stranger = fresh_ctx(), again = 0, grantee = 0;
    ipc_owed_t* offer = 0;

    offer_pair(&p);
    CHECK(ipc_offer_reserve(p.grantee_ep, p.lender_ctx, &grantee, &offer) == IPC_OK, "an offer");
    ipc_owed_post(offer, 1u, 2u, p.lender_ctx, 0x1u);
    ipc_endpoints_release_owner(p.grantee_ctx);
    CHECK(ipc_test_context_watch_count(p.lender_ctx, p.grantee_ep) == 0u,
          "the grantee's release discards the watch");
    ipc_test_set_next_endpoint_id(p.grantee_ep, 1);
    CHECK(ipc_endpoint_create(stranger, &again) == IPC_OK && again == p.grantee_ep,
          "another context is issued the grantee's id");
    ipc_endpoints_release_owner(p.lender_ctx);
    CHECK(drain_hangups(again, 0, 0) == 0u, "and hears nothing of the lender's end");
    ipc_endpoints_release_owner(stranger);
}

static uint32_t g_watch_race_ctx;
static int g_watch_race_runs;

static void watch_race_release_hook(uint32_t context_id, uint32_t destination) {
    (void)context_id;
    (void)destination;
    g_watch_race_runs++;
    ipc_endpoints_release_owner(g_watch_race_ctx);
}

/* Either side's release may run between watch_once's allocation and its
 * insertion. A grantee released there is NOENT, so the offer is refused as a
 * dead target; a lender released there (its release already took its watches)
 * is PEER_GONE, so no watch is left that nothing would ever deliver. Neither
 * leaves a watch or a count. */
static void test_a_watch_racing_either_release_leaves_nothing(void) {
    offer_pair_t p;
    uint32_t grantee = 0;
    ipc_owed_t* offer = (ipc_owed_t*)(uintptr_t)1u;

    offer_pair(&p);
    g_watch_race_ctx = p.grantee_ctx;
    g_watch_race_runs = 0;
    g_ipc_test_before_watch_insert = watch_race_release_hook;
    CHECK(ipc_offer_reserve(p.grantee_ep, p.lender_ctx, &grantee, &offer) == IPC_ERR_NOENT,
          "a grantee released during the watch is NOENT");
    g_ipc_test_before_watch_insert = 0;
    CHECK(g_watch_race_runs == 1, "the seam ran once");
    CHECK(offer == 0, "and leaves no offer");
    CHECK(ipc_test_context_watch_count(p.lender_ctx, p.grantee_ep) == 0u, "nor a watch");
    ipc_endpoints_release_owner(p.lender_ctx);

    offer_pair(&p);
    g_watch_race_ctx = p.lender_ctx;
    g_watch_race_runs = 0;
    offer = (ipc_owed_t*)(uintptr_t)1u;
    g_ipc_test_before_watch_insert = watch_race_release_hook;
    CHECK(ipc_offer_reserve(p.grantee_ep, p.lender_ctx, &grantee, &offer) == IPC_ERR_PEER_GONE,
          "a lender released during the watch is PEER_GONE");
    g_ipc_test_before_watch_insert = 0;
    CHECK(g_watch_race_runs == 1, "the seam ran once");
    CHECK(offer == 0, "and leaves no offer");
    CHECK(ipc_test_context_watch_count(p.lender_ctx, p.grantee_ep) == 0u, "nor a watch");
    CHECK(ipc_test_offers_in_flight(p.grantee_ep, p.lender_ctx) == 0u, "nor a count");
    CHECK(drain_hangups(p.grantee_ep, 0, 0) == 0u, "and the grantee hears nothing");
    ipc_endpoints_release_owner(p.grantee_ctx);
}

/* An endpoint's teardown takes its offer counts. An offer reserved before it is
 * dropped when posted -- also when another context holds the id by then --
 * and its cancel changes no other endpoint's count. */
static void test_an_offer_outlives_its_endpoint_harmlessly(void) {
    offer_pair_t p;
    uint32_t stranger = fresh_ctx(), again = 0, grantee = 0;
    ipc_owed_t* posted = 0;
    ipc_owed_t* cancelled = 0;
    ipc_owed_t* fresh = 0;
    ipc_message_t m;

    offer_pair(&p);
    CHECK(ipc_offer_reserve(p.grantee_ep, p.lender_ctx, &grantee, &posted) == IPC_OK, "one");
    CHECK(ipc_offer_reserve(p.grantee_ep, p.lender_ctx, &grantee, &cancelled) == IPC_OK, "two");
    ipc_endpoints_release_owner(p.grantee_ctx);
    ipc_test_set_next_endpoint_id(p.grantee_ep, 1);
    CHECK(ipc_endpoint_create(stranger, &again) == IPC_OK && again == p.grantee_ep,
          "another context is issued the endpoint's id");
    CHECK(ipc_test_offer_lenders(again) == 0u, "with no offer count of the old endpoint");
    CHECK(ipc_offer_reserve(again, p.lender_ctx, &grantee, &fresh) == IPC_OK && grantee == stranger,
          "the lender offers to the new owner");
    ipc_offer_cancel(cancelled);
    CHECK(ipc_test_offers_in_flight(again, p.lender_ctx) == 1u,
          "a cancel of an offer to the old owner leaves the new count alone");
    ipc_owed_post(posted, 1u, 2u, p.lender_ctx, 0x1u);
    CHECK(ipc_recv(again, &m) == IPC_EMPTY, "an offer to the old owner is dropped");
    CHECK(ipc_test_offers_in_flight(again, p.lender_ctx) == 1u, "and settles nothing here");
    ipc_owed_post(fresh, 3u, 4u, p.lender_ctx, 0x1u);
    CHECK(ipc_recv(again, &m) == IPC_OK && m.type == WASMOS_IPC_BORROW_OFFER && m.arg0 == 3u,
          "the new owner's offer arrives");
    CHECK(ipc_test_offer_lenders(again) == 0u, "and settles its own count");
    ipc_endpoints_release_owner(stranger);
    ipc_endpoints_release_owner(p.lender_ctx);
}

/* A service acts on a BORROW_OFFER as on the kernel's word that a borrow is
 * meant for it; a forged one would make it open a channel nobody asked for. */
static void test_a_guest_cannot_send_a_borrow_offer(void) {
    offer_pair_t p;
    ipc_message_t msg;

    offer_pair(&p);
    memset(&msg, 0, sizeof(msg));
    msg.source = p.lender_ep;
    msg.type = WASMOS_IPC_BORROW_OFFER;
    CHECK(ipc_send_from(p.lender_ctx, p.grantee_ep, &msg) == IPC_ERR_PERM,
          "a forged BORROW_OFFER is refused");
    CHECK(count_of(p.grantee_ep) == 0, "and the grantee sees nothing");
    offer_pair_release(&p);
}

/* -------------------------------------------------------------------- main */

/* Run every case once, in a shuffled order, each behind a fresh reset_threads
 * and against a single process-wide ipc_init. Returns 0 only when every CHECK
 * passed and 1 otherwise; on failure the shuffle seed is printed so the exact
 * order can be replayed through WASMOS_TEST_SEED. */
int main(void) {
    struct {
        const char* name;
        void (*fn)(void);
    } tests[] = {
        {"N6 a notification wakes a watching select", test_a_notification_wakes_a_watching_select},
        {"Q9 teardown releases the poll hub", test_teardown_releases_the_poll_hub},
        {"Q10 select sets are capped per context", test_select_sets_are_capped_per_context},
        {"Q11 endpoints are capped per context", test_endpoints_are_capped_per_context},
        {"E1 create assigns distinct ids", test_create_assigns_distinct_ids},
        {"E2 create rejects a NULL out param", test_create_rejects_a_null_out_param},
        {"E3 reserved and unknown ids are invalid", test_reserved_and_unknown_ids_are_invalid},
        {"E4 queries reject NULL out params", test_query_rejects_null_out_params},
        {"Q1 queue is FIFO across ring wrap", test_queue_is_fifo_across_ring_wrap},
        {"Q2 queue full is reported and recovers", test_queue_full_is_reported_and_recovers},
        {"Q3 send stamps the destination", test_send_stamps_the_destination},
        {"Q4 send/recv reject NULL payloads", test_send_and_recv_reject_null_payloads},
        {"P1 send requires an owned source", test_send_requires_a_source_the_sender_owns},
        {"P2 recv requires ownership", test_recv_requires_ownership},
        {"T1 message and notification endpoints do not mix",
         test_message_and_notification_endpoints_do_not_mix},
        {"N1 notifications count up and down", test_notifications_count_up_and_down},
        {"W1 non-blocking polls do not arm a waiter", test_non_blocking_polls_do_not_arm_a_waiter},
        {"B1 blocking recv takes a ready message",
         test_blocking_recv_takes_a_ready_message_without_blocking},
        {"B2 blocking recv is served while parked",
         test_blocking_recv_receives_a_message_sent_while_parked},
        {"B3 spurious wake reports EMPTY", test_blocking_recv_reports_a_spurious_wake_as_empty},
        {"B4 blocking recv enforces ownership",
         test_blocking_recv_enforces_ownership_and_arguments},
        {"B5 endpoint_wait does not consume", test_endpoint_wait_does_not_consume_the_message},
        {"B6 endpoint_wait enforces ownership", test_endpoint_wait_enforces_ownership},
        {"R1 release frees only that owner", test_release_owner_frees_only_that_owners_endpoints},
        {"R2 release ignores the kernel context", test_release_owner_ignores_the_kernel_context},
        {"R3 release aborts a blocked receiver", test_release_owner_aborts_a_blocked_receiver},
        {"S1 select create/add/destroy", test_select_create_add_and_destroy},
        {"S2 select rejects bad ids and foreign owners",
         test_select_rejects_bad_ids_and_foreign_owners},
        {"S3 select watch capacity is enforced", test_select_watch_capacity_is_enforced},
        {"S4 select table exhausts and recovers", test_select_table_exhausts_and_recovers},
        {"S5 select listen validates and builds", test_select_listen_validates_and_builds},
        {"S6 select listen does not leak on failure", test_select_listen_does_not_leak_on_failure},
        {"S7 select is signalled by a send",
         test_select_is_signalled_by_a_send_to_a_watched_endpoint},
        {"S8 select wakes a parked waiter", test_select_wakes_a_parked_waiter},
        {"S9 select_recv delivers and reports a lost race",
         test_select_recv_delivers_and_reports_a_lost_race},
        {"S10 select destroy aborts a parked waiter", test_select_destroy_aborts_a_parked_waiter},
        {"S11 a destroyed set stops receiving signals", test_destroyed_set_stops_receiving_signals},
        {"S12 releasing a watched endpoint leaves the set usable",
         test_releasing_a_watched_endpoint_leaves_the_set_usable},
        {"S13 signal tolerates a NULL set", test_select_signal_tolerates_a_null_set},
        {"M1 one send wakes exactly one waiter, FIFO",
         test_one_send_wakes_exactly_one_waiter_in_fifo_order},
        {"M2 a send with no waiter wakes nobody", test_a_send_with_no_waiter_wakes_nobody},
        {"M3 release aborts every waiter", test_release_owner_aborts_every_waiter},
        {"M4 a receiver moving endpoints is in one list",
         test_a_receiver_moving_between_endpoints_is_in_one_list},
        {"Q5 a full queue neither blocks nor wakes", test_a_full_queue_neither_blocks_nor_wakes},
        {"Q6 a burst wakes the parked receiver once",
         test_a_burst_wakes_the_parked_receiver_once_and_fills_the_queue},
        {"Q7 every message bit survives the queue", test_every_message_bit_survives_the_queue},
        {"E5 the table grows past one chunk", test_the_table_grows_past_one_chunk},
        {"E6 freed slots are reused cleanly",
         test_freed_slots_are_reused_without_disturbing_neighbours},
        {"E7 a wrapped id never collides", test_a_wrapped_id_never_collides_with_a_live_endpoint},
        {"E8 creation reports allocation failure",
         test_endpoint_creation_reports_allocation_failure},
        {"N2 the notification counter saturates", test_the_notification_counter_saturates},
        {"N3 interleaved notify/wait keep an exact count",
         test_interleaved_notify_and_wait_keep_an_exact_count},
        {"N4 release invalidates a signalled notification",
         test_release_invalidates_a_signalled_notification},
        {"S14 add reports a failed watcher registration",
         test_select_add_reports_a_failed_watcher_registration},
        {"S15 a duplicate add is a no-op", test_adding_the_same_endpoint_twice_is_a_no_op},
        {"S24 listen tolerates a repeated endpoint", test_listen_tolerates_a_repeated_endpoint},
        {"M5 re-blocking on the same endpoint keeps the list intact",
         test_re_blocking_on_the_same_endpoint_keeps_the_wait_list_intact},
        {"S16 two sets on one endpoint both signal",
         test_two_sets_watching_one_endpoint_are_both_signalled},
        {"S29 a latch drained through another set does not report ready",
         test_a_latch_drained_through_another_set_does_not_report_ready},
        {"S17 a full set reports each endpoint", test_a_full_set_reports_each_of_its_endpoints},
        {"S18 a collapsed latch still reports every ready endpoint",
         test_a_collapsed_latch_still_reports_every_ready_endpoint},
        {"S25 select reports a message queued before the watch",
         test_select_reports_a_message_queued_before_the_watch},
        {"S26 select reports a notification raised before the watch",
         test_select_reports_a_notification_raised_before_the_watch},
        {"S27 select rotates between ready endpoints", test_select_rotates_between_ready_endpoints},
        {"S28 an owner's death releases its select sets",
         test_an_owners_death_releases_its_select_sets},
        {"S19 a kernel-owned set may drain a foreign endpoint",
         test_a_kernel_owned_set_may_drain_another_contexts_endpoint},
        {"S20 a set survives losing every endpoint",
         test_a_set_survives_its_owner_losing_every_endpoint},
        {"S21 destroy is idempotent", test_select_destroy_is_idempotent},
        {"S22 listen cleans up a midway failure", test_listen_cleans_up_when_an_add_fails_midway},
        {"B7 endpoint_wait hands the timeout through",
         test_endpoint_wait_hands_the_timeout_through_unchanged},
        {"B8 a timed select wait expires as EMPTY", test_a_timed_select_wait_expires_as_empty},
        {"X1 every documented error code, by precondition", test_error_code_contract},
        {"X2 the kernel wrappers match their _from variants",
         test_the_kernel_wrappers_match_their_from_variants},
        {"H1 teardown hangs up on endpoints it sent to",
         test_teardown_hangs_up_on_endpoints_it_sent_to},
        {"H2 teardown does not hang up on strangers", test_teardown_does_not_hang_up_on_strangers},
        {"H3 a hangup fits even when the queue is full",
         test_a_hangup_fits_even_when_the_queue_is_full},
        {"H4 a guest cannot send a hangup", test_a_guest_cannot_send_a_hangup},
        {"H12 a recycled record address keeps the live peer's contact",
         test_a_recycled_record_address_keeps_the_live_peers_contact},
        {"L1 info reports queue and contacts", test_info_reports_queue_and_contacts},
        {"L2 info_next walks in id order by owner", test_info_next_walks_in_id_order_by_owner},
        {"L4 info reports a watch only while one exists",
         test_info_reports_a_watch_only_while_one_exists},
        {"L3 contacts pages through the destinations",
         test_contacts_pages_through_the_destinations},
        {"H9 teardown hangs up on every endpoint it sent to",
         test_teardown_hangs_up_on_every_endpoint_it_sent_to},
        {"H10 a server tracks its live clients, not every client it had",
         test_a_server_tracks_its_live_clients_not_every_client_it_had},
        {"H5 every hangup survives a full queue", test_every_hangup_survives_a_full_queue},
        {"H6 a watched context is reported without any endpoint",
         test_a_watched_context_is_reported_without_any_endpoint},
        {"H7 a pending hangup dies with its destination",
         test_a_pending_hangup_dies_with_its_destination},
        {"H8 a hangup wakes a parked receiver", test_a_hangup_wakes_a_parked_receiver},
        {"H11 an await hears of a server that never answered",
         test_an_await_hears_of_a_server_that_never_answered},
        {"H13 one waiter awaits several servers", test_one_waiter_awaits_several_servers},
        {"H14 the later of two awaits ends first", test_the_later_of_two_awaits_ends_first},
        {"H15 an await registered twice is one record",
         test_an_await_registered_twice_is_one_record},
        {"H16 an await goes with either side", test_an_await_goes_with_either_side},
        {"H17 a repeat await allocates nothing", test_a_repeat_await_allocates_nothing},
        {"O1 an owed message arrives as reserved, behind earlier traffic",
         test_an_owed_message_arrives_as_reserved_behind_earlier_traffic},
        {"O2 every owed message survives a full queue",
         test_every_owed_message_survives_a_full_queue},
        {"O3 an owed message to a dead destination is dropped",
         test_an_owed_message_to_a_dead_destination_is_dropped},
        {"O4 an owed message never reaches a recycled id",
         test_an_owed_message_never_reaches_a_recycled_id},
        {"O5 owed reservation validates its destination",
         test_owed_reservation_validates_its_destination},
        {"KO1 a kernel owed send waits behind a full queue",
         test_a_kernel_owed_send_waits_behind_a_full_queue},
        {"KO2 a kernel owed send to a changed owner is dropped",
         test_a_kernel_owed_send_to_a_changed_owner_is_dropped},
        {"KO3 a kernel owed send to a gone endpoint creates nothing",
         test_a_kernel_owed_send_to_a_gone_endpoint_creates_nothing},
        {"KO4 a kernel owed send without memory creates nothing",
         test_a_kernel_owed_send_without_memory_creates_nothing},
        {"KO5 a guest send cannot pass a full queue", test_a_guest_send_cannot_pass_a_full_queue},
        {"O6 a guest cannot send a child event", test_a_guest_cannot_send_a_child_event},
        {"O6 a guest cannot send an interrupt event", test_a_guest_cannot_send_an_interrupt_event},
        {"RR1 a reserved reply reaches a full client", test_a_reserved_reply_reaches_a_full_client},
        {"RR2 a flooding client is refused at the bound",
         test_a_flooding_client_is_refused_at_the_bound},
        {"RR3 held reservations count until cancelled",
         test_held_reservations_count_until_cancelled},
        {"RR4 only a reply-reserving endpoint bounds its senders",
         test_only_a_reply_reserving_endpoint_bounds_its_senders},
        {"RR5 a reply to an ended client is dropped", test_a_reply_to_an_ended_client_is_dropped},
        {"RR6 reply reserve validates and reports exhaustion",
         test_reply_reserve_validates_and_reports_exhaustion},
        {"RR7 the bound refuses only requests", test_the_bound_refuses_only_requests},
        {"G1 a granted context rings until revoked", test_a_granted_context_rings_until_revoked},
        {"G2 a repeat grant holds one entry", test_a_repeat_grant_holds_one_entry},
        {"G3 grant refuses by precondition", test_grant_refuses_by_precondition},
        {"G4 the grant quota is 1024", test_the_grant_quota_is_1024},
        {"G5 a grantee's release drops its grants", test_a_grantees_release_drops_its_grants},
        {"G6 a grant racing the grantee's release leaves nothing",
         test_a_grant_racing_the_grantees_release_leaves_nothing},
        {"G7 a select stays ready until the take", test_a_select_stays_ready_until_the_take},
        {"G8 a ring allocates nothing", test_a_ring_allocates_nothing},
        {"G9 a grantee released before the insert leaves nothing",
         test_a_grantee_released_before_the_insert_leaves_nothing},
        {"BO1 an offer arrives on a full queue", test_an_offer_arrives_on_a_full_queue},
        {"BO2 an offer refuses a target that cannot receive it",
         test_an_offer_refuses_a_target_that_cannot_receive_it},
        {"BO3 an offer that cannot be allocated is refused cleanly",
         test_an_offer_that_cannot_be_allocated_is_refused_cleanly},
        {"BO4 the offer bound is per lender", test_the_offer_bound_is_per_lender},
        {"BO5 an offer loop stays within the bound", test_an_offer_loop_stays_within_the_bound},
        {"BO6 the lender's end is reported once", test_the_lenders_end_is_reported_once},
        {"BO7 the grantee's end discards the watch", test_the_grantees_end_discards_the_watch},
        {"BO8 a watch racing either release leaves nothing",
         test_a_watch_racing_either_release_leaves_nothing},
        {"BO9 an offer outlives its endpoint harmlessly",
         test_an_offer_outlives_its_endpoint_harmlessly},
        {"BO10 a guest cannot send a borrow offer", test_a_guest_cannot_send_a_borrow_offer},
    };

    ipc_init();
    reset_threads();

    /* Randomized order: a case that leaks state must not be able to make its
     * neighbour pass. Replay a failure with WASMOS_TEST_SEED. */
    const int test_count = (int)(sizeof(tests) / sizeof(tests[0]));
    int order[WASMOS_TEST_MAX_CASES];
    const uint64_t seed = wasmos_test_shuffle(order, test_count);

    for (int i = 0; i < test_count; ++i) {
        int before = g_failures;
        printf("  ... %s\n", tests[order[i]].name);
        fflush(stdout);
        reset_threads();
        wasmos_test_case_begin(tests[order[i]].name);
        tests[order[i]].fn();
        wasmos_test_case_end();
        if (g_failures != before) {
            printf("[fail] %s\n", tests[order[i]].name);
        }
    }
    printf("test_ipc: %d checks, %d failures\n", g_checks, g_failures);
    if (g_failures != 0) {
        wasmos_test_report_seed(seed);
    }
    return g_failures == 0 ? 0 : 1;
}