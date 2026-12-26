/* test_hostcall_ipc.cpp — the WARP IPC host-call shims (warp/link_ipc.cpp).
 *
 * These are the last layer before a guest: they validate the guest's arguments,
 * translate handles, and call ipc.c. Every scenario pins the value a guest
 * observes for one call, success and each distinct refusal alike, so a change
 * in what a guest can tell apart fails here.
 *
 * The shims take an unused per-call context pointer and need no live engine,
 * module or instance, so the test calls them directly.
 *
 * The kernel side is real: the tests link the actual ipc.c, poll.c,
 * sched_event.c and capability.c, so a shim's return value is produced by the transport it
 * really talks to. Only the process/thread environment is stubbed.
 */

#include <cstdint>
#include <cstdio>
#include <cstring>

#include "test_shuffle.h"

extern "C" {
#include "capability.h"
#include "ipc.h"
#include "process.h"
#include "sched.h"
#include "sched_event.h"
#include "thread.h"
}

#include "ipc_guest_message.h"
#include "warp/link_ipc.h"

static int g_failures;
static int g_checks;

/* Counts the assertion and continues on failure; it never aborts and never
 * returns early. The verdict is g_failures, which main turns into the exit
 * status. No scenario uses it: the table below is compared inside main, which
 * bumps g_checks/g_failures directly. */
#define CHECK(cond, msg)                                                                           \
    do {                                                                                           \
        g_checks++;                                                                                \
        if (!(cond)) {                                                                             \
            g_failures++;                                                                          \
            printf("  [FAIL] %s (%s:%d)\n", (msg), __FILE__, __LINE__);                            \
        }                                                                                          \
    } while (0)

/* ------------------------------------------------------------------ stubs */

#define POOL_MAX 4
#define CALLER_PID 1u
#define CALLER_CTX 77u
#define OTHER_CTX 88u

static thread_t g_threads[POOL_MAX];
static process_t g_proc;
static uint32_t g_current_tid = 1;
static int g_have_process = 1;
static int g_yield_calls;

extern "C" {

/* A frozen clock: 1 ms is 1 tick and now is always 0. sched_event_wait still
 * arms a real deadline from it, but nothing calls sched_timeout_check here --
 * that runs from the scheduler, which this binary does not link -- so an armed
 * deadline never fires. The timed-select rows therefore observe the spurious
 * wake modelled by process_yield below, not an elapsed window; both reach the
 * shim as IPC_EMPTY, which is what the expectation pins. */
uint64_t timer_ticks(void) {
    return 0;
}
uint64_t timer_ms_to_ticks(uint32_t ms) {
    return (uint64_t)ms;
}
/* A fixed pool in place of the kernel thread table, tid == index + 1 and no
 * allocation. Only the caller (g_current_tid, reset to 1) ever runs; the others
 * exist so a wait list has somewhere to link. */
thread_t* thread_table_at(uint32_t i) {
    return (i < POOL_MAX) ? &g_threads[i] : nullptr;
}
thread_t* thread_get(uint32_t tid) {
    return (tid == 0 || tid > POOL_MAX) ? nullptr : &g_threads[tid - 1u];
}
uint32_t thread_current_tid(void) {
    return g_current_tid;
}
void thread_set_state(uint32_t tid, thread_state_t state, thread_block_reason_t reason) {
    thread_t* t = thread_get(tid);
    if (t) {
        t->state = state;
        t->block_reason = reason;
    }
}
/* Marks the thread runnable and stops there. There is no run queue and no
 * dispatch, so a woken thread never actually resumes: the single host thread is
 * the one making the host call. Every scenario is therefore driven from the
 * caller's side alone. */
void sched_wake_thread(thread_t* t) {
    if (t) {
        t->state = THREAD_STATE_READY;
    }
}

/* A blocking shim would spin forever on an endpoint nobody feeds, so the stub
 * models the spurious wake the API documents: unlink from the wait list under
 * the event lock, then resume. That turns a block into the IPC_EMPTY the shim
 * must already handle, which is what lets the timed-select scenarios reach their
 * deadline instead of hanging. */
void process_yield(process_run_result_t result) {
    (void)result;
    g_yield_calls++;
    thread_t* self = thread_get(g_current_tid);
    if (self && self->wait_event) {
        sched_event_t* ev = self->wait_event;
        ksync_spinlock_lock(&ev->lock);
        if (self->wait_event == ev) {
            list_head_del(&self->event_node);
            self->wait_event = nullptr;
        }
        ksync_spinlock_unlock(&ev->lock);
    }
    if (self) {
        self->state = THREAD_STATE_RUNNING;
    }
}

/* One process, owning CALLER_CTX. Clearing g_have_process makes both report
 * "no current process", which is how the no-process rows reach the shims'
 * caller-resolution failure without unwinding the rest of the fixture. */
uint32_t process_current_pid(void) {
    return g_have_process ? CALLER_PID : 0u;
}
process_t* process_get(uint32_t pid) {
    return (g_have_process && pid == CALLER_PID) ? &g_proc : nullptr;
}
/* The implicit READY a first blocking receive latches. Only the flag is
 * modelled: no case here is a watched child, so there is no event to post. */
void process_notify_ready(process_t* process) {
    if (process) {
        process->ready = 1;
    }
}
/* Link-time no-ops: neither preemption nor the serial log is part of what a
 * shim's return value depends on. */
void preempt_safepoint(void) {}
void klog_write(const char* s) {
    (void)s;
}
void klog_printf(const char* fmt, ...) {
    (void)fmt;
}

/* The per-pid side tables. In the kernel these live in warp/link.cpp; a
 * single-process test needs one slot each. */
static WarpIpcLastSlot g_warp_slot;
static WarpFsPeerSlot g_warp_peer;

WarpIpcLastSlot* warp_ipc_slot_for_pid(uint32_t pid) {
    return pid ? &g_warp_slot : nullptr;
}
WarpFsPeerSlot* warp_fs_peer_slot_for_pid(uint32_t pid) {
    return pid ? &g_warp_peer : nullptr;
}
/* Tracing off, so the WARP shims take their quiet path and no scenario's result
 * depends on log output. */
uint8_t warp_dbg_ipc_trace_process(process_t* proc) {
    (void)proc;
    return 0;
}

/* Caller-context resolution, as warp/link.cpp answers it: 0 on success with
 * *out set to the process's context id, -1 with no current process or no out
 * pointer. */
int warp_current_context_id(uint32_t* out) {
    if (!g_have_process || !out) {
        return -1;
    }
    *out = g_proc.context_id;
    return 0;
}

/* capability.c matches manifest capability names with this; the kernel's own
 * definition lives in libc.c, which cannot be linked into a host binary. The
 * contract is kernel/include/string.h's: 1 only when the lengths match. */
int str_eq_bytes(const uint8_t* bytes, size_t bytes_len, const char* lit) {
    size_t i = 0;
    if (!bytes || !lit) {
        return 0;
    }
    while (lit[i]) {
        if (i >= bytes_len || bytes[i] != (uint8_t)lit[i]) {
            return 0;
        }
        i++;
    }
    return i == bytes_len;
}

} /* extern "C" */

/* --------------------------------------------------------------- fixture */

/* The endpoints a scenario is handed: a message endpoint and a notification
 * endpoint owned by CALLER_CTX, plus one message endpoint owned by OTHER_CTX
 * for the cross-context refusals. `ctx` doubles as the "a fixture exists" flag
 * reset() tests before releasing the previous run's endpoints. Handles change
 * on every reset, so nothing may cache them across one. */
struct Env {
    uint32_t msg_ep;
    uint32_t note_ep;
    uint32_t foreign_ep;
    uint32_t ctx;
};
static Env g_env;

/* Rebuilds the whole fixture: thread pool, process, the per-pid slots, and a
 * fresh set of endpoints. Called before each scenario, so every scenario starts
 * from the same state and none inherits another's queued messages or
 * last-message slot.
 *
 * The endpoint tables are process-global and real, so the previous run's
 * endpoints are released by owner first -- including OTHER_CTX, which
 * s_notify_foreign adds to without recording the handle. */
static void reset(void) {
    memset(g_threads, 0, sizeof(g_threads));
    for (uint32_t i = 0; i < POOL_MAX; ++i) {
        g_threads[i].tid = i + 1u;
        g_threads[i].state = THREAD_STATE_RUNNING;
        list_head_init(&g_threads[i].event_node);
        list_head_init(&g_threads[i].sched_node);
    }
    memset(&g_proc, 0, sizeof(g_proc));
    g_proc.pid = CALLER_PID;
    g_proc.context_id = CALLER_CTX;
    g_proc.name = "hostcall-test";
    g_current_tid = 1;
    g_have_process = 1;
    g_yield_calls = 0;
    memset(&g_warp_slot, 0, sizeof(g_warp_slot));
    memset(&g_warp_peer, 0, sizeof(g_warp_peer));

    if (g_env.ctx) {
        ipc_endpoints_release_owner(g_env.ctx);
        ipc_endpoints_release_owner(OTHER_CTX);
    }
    g_env.ctx = CALLER_CTX;
    g_env.msg_ep = g_env.note_ep = g_env.foreign_ep = 0;
    (void)ipc_endpoint_create(CALLER_CTX, &g_env.msg_ep);
    (void)ipc_notification_create(CALLER_CTX, &g_env.note_ep);
    (void)ipc_endpoint_create(OTHER_CTX, &g_env.foreign_ep);
}

/* Queues a message on `ep` the way a peer would, straight through the real
 * ipc_send rather than through a shim, so a scenario can set up "there is
 * something to receive" without depending on the shim under test. ipc_send
 * sends as IPC_CONTEXT_KERNEL, so no source-ownership check applies; the
 * message names no reply endpoint and its type/request_id are fixed markers.
 * Returns ipc_send's status: 0 on success, negative otherwise. */
static int ksend(uint32_t ep, uint32_t arg0) {
    ipc_message_t m;
    memset(&m, 0, sizeof(m));
    m.type = 0x1234u;
    m.source = IPC_ENDPOINT_NONE;
    m.request_id = 0x99u;
    m.arg0 = arg0;
    return ipc_send(ep, &m);
}

/* Queues a message whose every field differs, so a scenario can tell which field
 * landed in which guest word: type 0x10+n, request_id 0x20+n, arg0..arg3
 * 0x30+n..0x60+n, source 0x70+n (a kernel send names any source). The
 * destination is `ep`, which ipc_send stamps. Returns ipc_send's status. */
static int ksend_n(uint32_t ep, uint32_t n) {
    ipc_message_t m;
    memset(&m, 0, sizeof(m));
    m.type = 0x10u + n;
    m.request_id = 0x20u + n;
    m.arg0 = 0x30u + n;
    m.arg1 = 0x40u + n;
    m.arg2 = 0x50u + n;
    m.arg3 = 0x60u + n;
    m.source = 0x70u + n;
    return ipc_send(ep, &m);
}

/* Word `w` of message `i` in a guest message array, as the guest reads it. */
static int32_t guest_word(const uint8_t* out, uint32_t i, uint32_t w) {
    int32_t v = 0;
    memcpy(&v, out + i * IPC_GUEST_MESSAGE_BYTES + w * 4u, sizeof(v));
    return v;
}

/* ------------------------------------------------------------- adapters */

/* Each adapter calls one WARP shim with the guest's i32 arguments widened the
 * way the engine widens them, and returns the shim's result read back as the
 * guest's i32. */
static int32_t wp_create_endpoint(void) {
    return (int32_t)warp_ipc_create_endpoint(nullptr);
}
static int32_t wp_endpoint_owner(int32_t ep) {
    return (int32_t)warp_ipc_endpoint_owner((uint32_t)ep, nullptr);
}
static int32_t wp_endpoint_has_cap(int32_t ep, int32_t cap) {
    return (int32_t)warp_ipc_endpoint_has_cap((uint32_t)ep, (uint32_t)cap, nullptr);
}
static int32_t wp_peer_await(int32_t waiter, int32_t awaited) {
    return (int32_t)warp_ipc_peer_await((uint32_t)waiter, (uint32_t)awaited, nullptr);
}
static int32_t wp_send(int32_t d, int32_t s, int32_t t, int32_t r, int32_t a0) {
    return (int32_t)warp_ipc_send(
        (uint32_t)d, (uint32_t)s, (uint32_t)t, (uint32_t)r, (uint32_t)a0, 0, 0, 0, nullptr);
}
static int32_t wp_drain(int32_t ep) {
    return (int32_t)warp_ipc_drain((uint32_t)ep, nullptr);
}
static int32_t wp_notify(int32_t ep) {
    return (int32_t)warp_ipc_notify((uint32_t)ep, nullptr);
}
static int32_t wp_last_field(int32_t f) {
    return (int32_t)warp_ipc_last_field((uint32_t)f, nullptr);
}
static int32_t wp_recv_into(int32_t ep, uint8_t* out, int32_t len, int block) {
    return (int32_t)warp_ipc_recv_into((uint32_t)ep, out, len, block);
}
static int32_t wp_last_message_into(uint8_t* out) {
    return (int32_t)warp_ipc_last_message_into(out);
}
static int32_t wp_select_create(void) {
    return (int32_t)warp_ipc_select_create(nullptr);
}
static int32_t wp_select_add(int32_t sel, int32_t ep) {
    return (int32_t)warp_ipc_select_add((uint32_t)sel, (uint32_t)ep, nullptr);
}
static int32_t wp_select_wait_timeout(int32_t sel, int32_t ms) {
    return (int32_t)warp_ipc_select_wait_timeout((uint32_t)sel, (uint32_t)ms, nullptr);
}
static int32_t wp_select_destroy(int32_t sel) {
    return (int32_t)warp_ipc_select_destroy((uint32_t)sel, nullptr);
}

/* ------------------------------------------------------- scenario table */

/* A scenario returns one guest-observable value, asserted against `expect`.
 *
 * `note` records why a row's expectation is what it is. It is data only -- main
 * never prints it. */
struct Scenario {
    const char* what;
    int32_t expect;
    int32_t (*run)(void);
    const char* note;
};

static int32_t s_create_ok(void) {
    return wp_create_endpoint() > 0 ? 1 : 0;
}
static int32_t s_create_no_process(void) {
    g_have_process = 0;
    int32_t rc = wp_create_endpoint();
    g_have_process = 1;
    return rc;
}
static int32_t s_owner_ok(void) {
    return wp_endpoint_owner((int32_t)g_env.msg_ep);
}
static int32_t s_owner_negative(void) {
    return wp_endpoint_owner(-1);
}
static int32_t s_owner_unknown(void) {
    return wp_endpoint_owner(0x7FFFFFFF);
}
/* OTHER_CTX holds svc.control (granted once in main) and nothing else;
 * CALLER_CTX holds nothing. */
static int32_t s_has_cap_held(void) {
    return wp_endpoint_has_cap((int32_t)g_env.foreign_ep, WASMOS_CAP_SVC_CONTROL);
}
static int32_t s_has_cap_other_kind(void) {
    return wp_endpoint_has_cap((int32_t)g_env.foreign_ep, WASMOS_CAP_SPAWN_GRANT);
}
static int32_t s_has_cap_not_held(void) {
    return wp_endpoint_has_cap((int32_t)g_env.msg_ep, WASMOS_CAP_SVC_CONTROL);
}
static int32_t s_has_cap_negative(void) {
    return wp_endpoint_has_cap(-1, WASMOS_CAP_SVC_CONTROL);
}
static int32_t s_has_cap_unknown_cap(void) {
    return wp_endpoint_has_cap((int32_t)g_env.foreign_ep, (int32_t)CAPABILITY_KIND_COUNT);
}
static int32_t s_has_cap_unknown_endpoint(void) {
    return wp_endpoint_has_cap(0x7FFFFFFF, WASMOS_CAP_SVC_CONTROL);
}
static int32_t s_peer_await_ok(void) {
    return wp_peer_await((int32_t)g_env.msg_ep, (int32_t)g_env.foreign_ep);
}
static int32_t s_peer_await_negative(void) {
    return wp_peer_await(-1, (int32_t)g_env.foreign_ep);
}
static int32_t s_peer_await_gone(void) {
    return wp_peer_await((int32_t)g_env.msg_ep, 0x7FFFFFFF);
}
static int32_t s_peer_await_foreign_waiter(void) {
    return wp_peer_await((int32_t)g_env.foreign_ep, (int32_t)g_env.msg_ep);
}
static int32_t s_send_ok(void) {
    return wp_send((int32_t)g_env.msg_ep, (int32_t)g_env.msg_ep, 7, 1, 42);
}
static int32_t s_send_negative_dst(void) {
    return wp_send(-1, (int32_t)g_env.msg_ep, 7, 1, 42);
}
static int32_t s_send_negative_src(void) {
    return wp_send((int32_t)g_env.msg_ep, -1, 7, 1, 42);
}
static int32_t s_send_unknown_dst(void) {
    return wp_send(0x7FFFFFFF, (int32_t)g_env.msg_ep, 7, 1, 42);
}
static int32_t s_send_foreign_src(void) {
    return wp_send((int32_t)g_env.msg_ep, (int32_t)g_env.foreign_ep, 7, 1, 42);
}
static int32_t s_send_to_notification(void) {
    return wp_send((int32_t)g_env.note_ep, (int32_t)g_env.msg_ep, 7, 1, 42);
}
/* The documented drain contract: an empty endpoint is 0, not an error code. A
 * malformed handle is still IPC_ERR_INVALID -- see drain(negative handle). */
static int32_t s_drain_empty(void) {
    return wp_drain((int32_t)g_env.msg_ep);
}
static int32_t s_drain_has_message(void) {
    (void)ksend(g_env.msg_ep, 5u);
    return wp_drain((int32_t)g_env.msg_ep);
}
static int32_t s_drain_negative(void) {
    return wp_drain(-1);
}
static int32_t s_drain_unknown(void) {
    return wp_drain(0x7FFFFFFF);
}
static int32_t s_drain_notification(void) {
    return wp_drain((int32_t)g_env.note_ep);
}
static int32_t s_last_field_before_receive(void) {
    return wp_last_field(0);
}
static int32_t s_last_field_after_receive(void) {
    (void)ksend(g_env.msg_ep, 0xABu);
    (void)wp_drain((int32_t)g_env.msg_ep);
    return wp_last_field(2); /* WASMOS_IPC_FIELD_ARG0 */
}
static int32_t s_last_field_out_of_range(void) {
    (void)ksend(g_env.msg_ep, 1u);
    (void)wp_drain((int32_t)g_env.msg_ep);
    return wp_last_field(99);
}
/* ipc_try_recv_messages / ipc_recv_messages (abi/hostcalls.yaml), on the guest's
 * array. #671: one host call per batch instead of one per message field. */
static int32_t s_recv_empty(void) {
    uint8_t out[IPC_GUEST_MESSAGE_BYTES];
    return wp_recv_into((int32_t)g_env.msg_ep, out, sizeof(out), 0);
}
/* Every word lands where the guest's wasmos_ipc_message_t has it. 1 when all eight
 * match, else the index of the first wrong word + 100. */
static int32_t s_recv_layout(void) {
    uint8_t out[IPC_GUEST_MESSAGE_BYTES];
    memset(out, 0xEE, sizeof(out));
    (void)ksend_n(g_env.msg_ep, 1u);
    if (wp_recv_into((int32_t)g_env.msg_ep, out, sizeof(out), 0) != 1) {
        return -100;
    }
    const int32_t want[8] = {0x11, 0x21, 0x31, 0x41, 0x51, 0x61, 0x71, (int32_t)g_env.msg_ep};
    for (uint32_t w = 0; w < 8u; ++w) {
        if (guest_word(out, 0, w) != want[w]) {
            return 100 + (int32_t)w;
        }
    }
    return 1;
}
/* A batch takes what is queued, in queue order, up to its capacity, and leaves the
 * rest queued: three queued, room for two -> 2 written (n=1, n=2), then one more
 * drain finds n=3. Encoded count*100 + first_arg0_low + second*10, then the
 * follow-up drain's arg0. */
static int32_t s_recv_batch_capacity(void) {
    uint8_t out[2 * IPC_GUEST_MESSAGE_BYTES];
    for (uint32_t n = 1; n <= 3u; ++n) {
        (void)ksend_n(g_env.msg_ep, n);
    }
    int32_t count = wp_recv_into((int32_t)g_env.msg_ep, out, sizeof(out), 0);
    if (count != 2 || guest_word(out, 0, 2) != 0x31 || guest_word(out, 1, 2) != 0x32) {
        return -1000 - count;
    }
    if (wp_drain((int32_t)g_env.msg_ep) != 1) {
        return -2000;
    }
    return wp_last_field(2); /* WASMOS_IPC_FIELD_ARG0 of the third message */
}
/* A batch stops at an empty queue: room for four, two queued -> 2. */
static int32_t s_recv_batch_short(void) {
    uint8_t out[4 * IPC_GUEST_MESSAGE_BYTES];
    (void)ksend_n(g_env.msg_ep, 1u);
    (void)ksend_n(g_env.msg_ep, 2u);
    return wp_recv_into((int32_t)g_env.msg_ep, out, sizeof(out), 0);
}
/* The blocking form returns at once when a message is already queued and does not
 * wait for a second one. */
static int32_t s_recv_blocking_queued(void) {
    uint8_t out[4 * IPC_GUEST_MESSAGE_BYTES];
    (void)ksend_n(g_env.msg_ep, 1u);
    int32_t count = wp_recv_into((int32_t)g_env.msg_ep, out, sizeof(out), 1);
    return count * 1000 + g_yield_calls;
}
/* The last message of a batch is the last-received message: ipc_last_field and
 * ipc_last_message both report it. */
static int32_t s_recv_sets_last_field(void) {
    uint8_t out[2 * IPC_GUEST_MESSAGE_BYTES];
    (void)ksend_n(g_env.msg_ep, 1u);
    (void)ksend_n(g_env.msg_ep, 2u);
    (void)wp_recv_into((int32_t)g_env.msg_ep, out, sizeof(out), 0);
    return wp_last_field(2);
}
static int32_t s_recv_len_zero(void) {
    uint8_t out[IPC_GUEST_MESSAGE_BYTES];
    (void)ksend_n(g_env.msg_ep, 1u);
    return wp_recv_into((int32_t)g_env.msg_ep, out, 0, 0);
}
/* A partial message is refused, not truncated, and nothing is dequeued: the queued
 * message is still there for a correct call. Encoded refusal*10 + later count. */
static int32_t s_recv_len_partial(void) {
    uint8_t out[2 * IPC_GUEST_MESSAGE_BYTES];
    (void)ksend_n(g_env.msg_ep, 1u);
    int32_t refused = wp_recv_into((int32_t)g_env.msg_ep, out, IPC_GUEST_MESSAGE_BYTES + 4, 0);
    int32_t later = wp_recv_into((int32_t)g_env.msg_ep, out, IPC_GUEST_MESSAGE_BYTES, 0);
    return refused * 10 + later;
}
static int32_t s_recv_len_negative(void) {
    uint8_t out[IPC_GUEST_MESSAGE_BYTES];
    return wp_recv_into((int32_t)g_env.msg_ep, out, -(int32_t)IPC_GUEST_MESSAGE_BYTES, 0);
}
static int32_t s_recv_null_out(void) {
    (void)ksend_n(g_env.msg_ep, 1u);
    return wp_recv_into((int32_t)g_env.msg_ep, nullptr, IPC_GUEST_MESSAGE_BYTES, 0);
}
static int32_t s_recv_negative(void) {
    uint8_t out[IPC_GUEST_MESSAGE_BYTES];
    return wp_recv_into(-1, out, sizeof(out), 0);
}
static int32_t s_recv_unknown(void) {
    uint8_t out[IPC_GUEST_MESSAGE_BYTES];
    return wp_recv_into(0x7FFFFFFF, out, sizeof(out), 0);
}
static int32_t s_recv_notification(void) {
    uint8_t out[IPC_GUEST_MESSAGE_BYTES];
    return wp_recv_into((int32_t)g_env.note_ep, out, sizeof(out), 0);
}
static int32_t s_recv_foreign(void) {
    uint8_t out[IPC_GUEST_MESSAGE_BYTES];
    (void)ksend_n(g_env.foreign_ep, 1u);
    return wp_recv_into((int32_t)g_env.foreign_ep, out, sizeof(out), 0);
}

/* ipc_last_message (abi/hostcalls.yaml). */
static int32_t s_last_message_before_receive(void) {
    uint8_t out[IPC_GUEST_MESSAGE_BYTES];
    return wp_last_message_into(out);
}
/* After a single-message drain -- the select-set path -- the whole message reads
 * back in the guest layout. 1 when every word matches. */
static int32_t s_last_message_after_drain(void) {
    uint8_t out[IPC_GUEST_MESSAGE_BYTES];
    (void)ksend_n(g_env.msg_ep, 4u);
    (void)wp_drain((int32_t)g_env.msg_ep);
    if (wp_last_message_into(out) != 0) {
        return -100;
    }
    const int32_t want[8] = {0x14, 0x24, 0x34, 0x44, 0x54, 0x64, 0x74, (int32_t)g_env.msg_ep};
    for (uint32_t w = 0; w < 8u; ++w) {
        if (guest_word(out, 0, w) != want[w]) {
            return 100 + (int32_t)w;
        }
    }
    return 1;
}
static int32_t s_last_message_after_batch(void) {
    uint8_t out[3 * IPC_GUEST_MESSAGE_BYTES];
    uint8_t last[IPC_GUEST_MESSAGE_BYTES];
    for (uint32_t n = 1; n <= 3u; ++n) {
        (void)ksend_n(g_env.msg_ep, n);
    }
    (void)wp_recv_into((int32_t)g_env.msg_ep, out, sizeof(out), 0);
    if (wp_last_message_into(last) != 0) {
        return -100;
    }
    return memcmp(last, out + 2u * IPC_GUEST_MESSAGE_BYTES, IPC_GUEST_MESSAGE_BYTES) == 0 ? 1 : 0;
}
static int32_t s_last_message_null_out(void) {
    (void)ksend_n(g_env.msg_ep, 1u);
    (void)wp_drain((int32_t)g_env.msg_ep);
    return wp_last_message_into(nullptr);
}

static int32_t s_notify_ok(void) {
    return wp_notify((int32_t)g_env.note_ep);
}
static int32_t s_notify_negative(void) {
    return wp_notify(-1);
}
static int32_t s_notify_message_ep(void) {
    return wp_notify((int32_t)g_env.msg_ep);
}
static int32_t s_notify_foreign(void) {
    uint32_t foreign_note = 0;
    (void)ipc_notification_create(OTHER_CTX, &foreign_note);
    return wp_notify((int32_t)foreign_note);
}
/* The notification endpoint ipc_notification_create wrote, recognised by what
 * only a notification endpoint accepts: the caller can raise and take it. 1 when
 * the call returned 0 and wrote such an endpoint. */
static int32_t s_notification_create_ok(void) {
    uint32_t out = 0xFFFFFFFFu;
    if (warp_ipc_notification_create_into(reinterpret_cast<uint8_t*>(&out)) != 0) {
        return 0;
    }
    return (wp_notify((int32_t)out) == 0 && (int32_t)warp_ipc_notification_take(out, nullptr) == 1)
               ? 1
               : 0;
}
static int32_t s_notification_create_null_out(void) {
    return (int32_t)warp_ipc_notification_create_into(nullptr);
}
static int32_t s_notification_create_no_process(void) {
    uint32_t out = 0;
    g_have_process = 0;
    return (int32_t)warp_ipc_notification_create_into(reinterpret_cast<uint8_t*>(&out));
}
static int32_t s_grant_ok(void) {
    return (int32_t)warp_ipc_notify_grant(g_env.note_ep, g_env.foreign_ep, nullptr);
}
static int32_t s_grant_negative_endpoint(void) {
    return (int32_t)warp_ipc_notify_grant((uint32_t)-1, g_env.foreign_ep, nullptr);
}
static int32_t s_grant_negative_grantee(void) {
    return (int32_t)warp_ipc_notify_grant(g_env.note_ep, (uint32_t)-1, nullptr);
}
static int32_t s_grant_message_ep(void) {
    return (int32_t)warp_ipc_notify_grant(g_env.msg_ep, g_env.foreign_ep, nullptr);
}
/* The context that owns foreign_ep rings the caller's doorbell once granted. */
static int32_t s_granted_context_rings(void) {
    (void)warp_ipc_notify_grant(g_env.note_ep, g_env.foreign_ep, nullptr);
    g_proc.context_id = OTHER_CTX;
    int32_t rc = wp_notify((int32_t)g_env.note_ep);
    g_proc.context_id = CALLER_CTX;
    return rc;
}
static int32_t s_revoked_context_is_refused(void) {
    (void)warp_ipc_notify_grant(g_env.note_ep, g_env.foreign_ep, nullptr);
    (void)warp_ipc_notify_revoke(g_env.note_ep, OTHER_CTX, nullptr);
    g_proc.context_id = OTHER_CTX;
    int32_t rc = wp_notify((int32_t)g_env.note_ep);
    g_proc.context_id = CALLER_CTX;
    return rc;
}
static int32_t s_revoke_negative(void) {
    return (int32_t)warp_ipc_notify_revoke((uint32_t)-1, OTHER_CTX, nullptr);
}
static int32_t s_take_counts_and_clears(void) {
    (void)wp_notify((int32_t)g_env.note_ep);
    (void)wp_notify((int32_t)g_env.note_ep);
    int32_t first = (int32_t)warp_ipc_notification_take(g_env.note_ep, nullptr);
    int32_t second = (int32_t)warp_ipc_notification_take(g_env.note_ep, nullptr);
    return first * 10 + second;
}
static int32_t s_take_negative(void) {
    return (int32_t)warp_ipc_notification_take((uint32_t)-1, nullptr);
}
static int32_t s_take_message_ep(void) {
    return (int32_t)warp_ipc_notification_take(g_env.msg_ep, nullptr);
}
static int32_t s_select_create_ok(void) {
    int32_t sel = wp_select_create();
    if (sel > 0) {
        (void)wp_select_destroy(sel);
    }
    return sel > 0 ? 1 : 0;
}
static int32_t s_select_add_ok(void) {
    int32_t sel = wp_select_create();
    int32_t rc = wp_select_add(sel, (int32_t)g_env.msg_ep);
    (void)wp_select_destroy(sel);
    return rc;
}
static int32_t s_select_add_bad_set(void) {
    return wp_select_add(0x7FFF, (int32_t)g_env.msg_ep);
}
static int32_t s_select_add_negative_set(void) {
    return wp_select_add(-1, (int32_t)g_env.msg_ep);
}
static int32_t s_select_add_negative_ep(void) {
    int32_t sel = wp_select_create();
    int32_t rc = wp_select_add(sel, -1);
    (void)wp_select_destroy(sel);
    return rc;
}
/* The timed wait separates "nothing was ready" from "the call failed", which
 * the untimed one cannot. */
static int32_t s_select_wait_timeout_expires(void) {
    int32_t sel = wp_select_create();
    (void)wp_select_add(sel, (int32_t)g_env.msg_ep);
    int32_t rc = wp_select_wait_timeout(sel, 1);
    (void)wp_select_destroy(sel);
    return rc;
}
static int32_t s_select_wait_timeout_ready(void) {
    int32_t sel = wp_select_create();
    (void)wp_select_add(sel, (int32_t)g_env.msg_ep);
    (void)ksend(g_env.msg_ep, 1u);
    int32_t rc = wp_select_wait_timeout(sel, 1);
    (void)wp_select_destroy(sel);
    return rc == (int32_t)g_env.msg_ep ? 1 : rc;
}
static int32_t s_select_wait_timeout_bad_set(void) {
    return wp_select_wait_timeout(0x7FFF, 1);
}
static int32_t s_select_destroy_bad_set(void) {
    return wp_select_destroy(0x7FFF);
}

static const Scenario k_scenarios[] = {
    {"create_endpoint(valid) returns a handle", 1, s_create_ok, nullptr},
    {"create_endpoint(no current process)", -4, s_create_no_process, nullptr},
    {"endpoint_owner(owned)", (int32_t)CALLER_CTX, s_owner_ok, nullptr},
    {"endpoint_owner(negative handle)", -1, s_owner_negative, nullptr},
    {"endpoint_owner(unknown)", -4, s_owner_unknown, nullptr},
    {"peer_await(own waiter, live awaited)", 0, s_peer_await_ok, nullptr},
    {"peer_await(negative handle)", -1, s_peer_await_negative, nullptr},
    {"peer_await(awaited has no owner)", -4, s_peer_await_gone, nullptr},
    {"peer_await(waiter not the caller's)", -2, s_peer_await_foreign_waiter, nullptr},
    {"endpoint_has_cap(owner holds it)", 1, s_has_cap_held, nullptr},
    {"endpoint_has_cap(owner holds another)", 0, s_has_cap_other_kind, nullptr},
    {"endpoint_has_cap(owner holds nothing)", 0, s_has_cap_not_held, nullptr},
    {"endpoint_has_cap(negative handle)", -1, s_has_cap_negative, nullptr},
    {"endpoint_has_cap(unknown capability)", -1, s_has_cap_unknown_cap, nullptr},
    {"endpoint_has_cap(unknown endpoint)", -4, s_has_cap_unknown_endpoint, nullptr},

    {"send(valid)", 0, s_send_ok, nullptr},
    {"send(negative destination)",
     -1,
     s_send_negative_dst,
     "a malformed handle is INVALID: the shim checks the sign before the word is "
     "an endpoint id, so the transport never answers for a wrapped value"},
    {"send(negative source)",
     -1,
     s_send_negative_src,
     "the same sign check: a wrapped -1 would name a source the caller does not "
     "own and read as DENIED rather than a rejected argument"},
    {"send(unknown destination)",
     -4,
     s_send_unknown_dst,
     "the transport code reaches the guest: NOENT is distinguishable from a "
     "malformed argument"},
    {"send(source owned by another context)", -2, s_send_foreign_src, nullptr},
    {"send(destination is a notification endpoint)", -7, s_send_to_notification, nullptr},

    {"drain(empty) is 0, not an error", 0, s_drain_empty, nullptr},
    {"drain(has message)", 1, s_drain_has_message, nullptr},
    {"drain(negative handle)", -1, s_drain_negative, nullptr},
    {"drain(unknown endpoint)", -4, s_drain_unknown, nullptr},
    {"drain(notification endpoint)", -7, s_drain_notification, nullptr},

    {"last_field before any receive", -4, s_last_field_before_receive, nullptr},
    {"last_field(arg0) after receive", 0xAB, s_last_field_after_receive, nullptr},
    {"last_field(out of range)", -1, s_last_field_out_of_range, nullptr},

    {"try_recv_messages(empty) is 0", 0, s_recv_empty, nullptr},
    {"try_recv_messages writes the guest layout", 1, s_recv_layout, nullptr},
    {"try_recv_messages stops at capacity, leaves the rest",
     0x33,
     s_recv_batch_capacity,
     "the third message is still queued for the next receive"},
    {"try_recv_messages stops at an empty queue", 2, s_recv_batch_short, nullptr},
    {"recv_messages(queued) returns without waiting",
     1000,
     s_recv_blocking_queued,
     "one message, no yield: a batch waits only for its first message"},
    {"recv batch sets the last-received message", 0x32, s_recv_sets_last_field, nullptr},
    {"recv_messages(len 0)", -1, s_recv_len_zero, nullptr},
    {"recv_messages(len not a multiple of 32) dequeues nothing",
     -9,
     s_recv_len_partial,
     "WASMOS_INVAL (-1) * 10 + the 1 message a correct call then receives"},
    {"recv_messages(negative len)", -1, s_recv_len_negative, nullptr},
    {"recv_messages(NULL out)", WASMOS_ERR_KERNEL_BAD_POINTER, s_recv_null_out, nullptr},
    {"recv_messages(negative handle)", -1, s_recv_negative, nullptr},
    {"recv_messages(unknown endpoint)", -4, s_recv_unknown, nullptr},
    {"recv_messages(notification endpoint)", -7, s_recv_notification, nullptr},
    {"recv_messages(another context's endpoint)", -2, s_recv_foreign, nullptr},
    {"last_message before any receive", -4, s_last_message_before_receive, nullptr},
    {"last_message after drain is the whole message", 1, s_last_message_after_drain, nullptr},
    {"last_message after a batch is its last message", 1, s_last_message_after_batch, nullptr},
    {"last_message(NULL out)", WASMOS_ERR_KERNEL_BAD_POINTER, s_last_message_null_out, nullptr},

    {"notify(valid)", 0, s_notify_ok, nullptr},
    {"notify(negative handle)",
     -1,
     s_notify_negative,
     "a malformed handle, not a transport failure"},
    {"notify(message endpoint)",
     -7,
     s_notify_message_ep,
     "UNSUPPORTED says WHY, so a guest can tell a type mismatch from a bad handle"},
    {"notify(another context's endpoint)",
     -2,
     s_notify_foreign,
     "DENIED, distinct from both of the above"},

    {"notification_create writes a notification endpoint", 1, s_notification_create_ok, nullptr},
    {"notification_create(NULL out)",
     WASMOS_ERR_KERNEL_BAD_POINTER,
     s_notification_create_null_out,
     nullptr},
    {"notification_create(no process)", -4, s_notification_create_no_process, nullptr},
    {"notify_grant(valid)", 0, s_grant_ok, nullptr},
    {"notify_grant(negative endpoint)", -1, s_grant_negative_endpoint, nullptr},
    {"notify_grant(negative grantee)", -1, s_grant_negative_grantee, nullptr},
    {"notify_grant(message endpoint)", -7, s_grant_message_ep, nullptr},
    {"notify from a granted context", 0, s_granted_context_rings, nullptr},
    {"notify from a revoked context", -2, s_revoked_context_is_refused, nullptr},
    {"notify_revoke(negative endpoint)", -1, s_revoke_negative, nullptr},
    {"notification_take counts, then clears",
     20,
     s_take_counts_and_clears,
     "two rings read as 2, and the second take reads 0"},
    {"notification_take(negative handle)", -1, s_take_negative, nullptr},
    {"notification_take(message endpoint)", -7, s_take_message_ep, nullptr},

    {"select_create(valid) returns a handle", 1, s_select_create_ok, nullptr},
    {"select_add(valid)", 0, s_select_add_ok, nullptr},
    {"select_add(unknown set)", -4, s_select_add_bad_set, nullptr},
    {"select_add(negative set)", -1, s_select_add_negative_set, nullptr},
    {"select_add(negative endpoint)",
     -1,
     s_select_add_negative_ep,
     "a rejection, not a silent no-op: ipc_select_add refuses an endpoint it cannot "
     "resolve, so a guest is never told a slot is watched that can never signal"},

    {"select_wait_timeout(expires)",
     -5,
     s_select_wait_timeout_expires,
     "WASMOS_TIMEOUT from the generated axis: a guest can tell 'the window "
     "elapsed' from 'you passed a bad argument'"},
    {"select_wait_timeout(ready) names the endpoint", 1, s_select_wait_timeout_ready, nullptr},
    {"select_wait_timeout(unknown set)",
     -4,
     s_select_wait_timeout_bad_set,
     "the transport code, like every other call"},
    {"select_destroy(unknown set)",
     0,
     s_select_destroy_bad_set,
     "destroy returns void from the transport, so nothing can be reported"},
};

/* -------------------------------------------------------------------- main */

/* Brings the real endpoint and capability tables up once, then runs every
 * scenario after its own reset() and asserts its value against the row's
 * expectation. Returns 0 when g_failures is zero, 1 otherwise. */
int main(void) {
    ipc_init();
    capability_init();
    (void)capability_grant_name(OTHER_CTX, (const uint8_t*)"svc.control", 11, 0);
    reset();

    /* Randomized order: these scenarios share the fake IPC fabric through
     * reset(), so one leaving state behind must not be able to make the next
     * pass. Replay a failure with WASMOS_TEST_SEED. */
    const int scenario_count = (int)(sizeof(k_scenarios) / sizeof(k_scenarios[0]));
    int order[WASMOS_TEST_MAX_CASES];
    const uint64_t seed = wasmos_test_shuffle(order, scenario_count);

    for (int i = 0; i < scenario_count; ++i) {
        const Scenario& sc = k_scenarios[order[i]];
        wasmos_test_case_begin(sc.what);
        reset();
        int32_t got = sc.run();
        wasmos_test_case_end();

        g_checks++;
        if (got != sc.expect) {
            g_failures++;
            printf("  [FAIL] %s: expected %d, got %d\n", sc.what, sc.expect, got);
        }
    }

    printf("test_hostcall_ipc: %d checks, %d failures\n", g_checks, g_failures);
    if (g_failures != 0) {
        wasmos_test_report_seed(seed);
    }
    return g_failures == 0 ? 0 : 1;
}
