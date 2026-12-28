/* Runtime-behaviour tests for the WASM stackless coroutine/future core.
 *
 * The core under test is real: this binary links src/shared/coroutines/
 * coroutines_core.c and coroutines_wasm.c and ipc_future_wasm.c and runs them on the build host,
 * not inside WARP. What is replaced is the layer beneath them, the WASM host-call imports:
 * WASMOS_WASM_IMPORT expands to nothing off wasm, so the definitions below link
 * in place of the kernel's shims and turn the transport into a scripted
 * single-message queue.
 *
 * MODELLING NOTE (blocking). The real event loop parks on a select set when its
 * endpoint is empty (wasmos_ipc_select_wait). A host thread cannot be suspended
 * here and nothing would wake it, so wasmos_ipc_select_create fails on purpose:
 * the loop keeps select_id < 0 and wasmos_sys_event_loop_poll degrades to a
 * plain non-blocking drain. Every reply a case expects is therefore armed BEFORE
 * the poll that must observe it. The stackless coroutine model needs no such
 * simulation -- a task suspends by returning WASMOS_WASM_TASK_YIELDED, which is
 * how it suspends on target too.
 */
#include <stdint.h>

#include "test_shuffle.h"

#include "wasmos/libsys.h"
#include "stubs_ipc_message.h"

/* The scripted transport. sent_message keeps only the LAST message handed to
 * wasmos_ipc_send; queued_message plus queued_reply are one pending reply that
 * the next wasmos_ipc_drain delivers; send_status is what wasmos_ipc_send
 * reports. Nothing resets these between cases and the cases run in randomized
 * order, so every case that depends on them arms send_status and queued_reply
 * itself before its first send. */
static wasmos_ipc_message_t sent_message;
static wasmos_ipc_message_t queued_message;
static int queued_reply;
static int send_status;
/* Sends and yields since a case last zeroed them. */
static int send_count;
static int yield_count;

int32_t wasmos_sched_yield(void) {
    ++yield_count;
    return 0;
}

/* Typed filesystem operations use transfer buffers.  This coroutine unit
 * fixture only validates IPC/future behaviour, so minimal hostcall stubs keep
 * that ABI linkable; transfer-copy semantics are covered by FS tests. */
int32_t wasmos_xfer_buffer_acquire(int32_t size) {
    return size > 0 ? 1 : -1;
}
int32_t wasmos_xfer_buffer_borrow(int32_t endpoint, int32_t buffer, int32_t flags) {
    (void)endpoint;
    (void)buffer;
    (void)flags;
    return 1;
}
int32_t wasmos_xfer_buffer_release(int32_t buffer) {
    (void)buffer;
    return 0;
}
int32_t wasmos_xfer_buffer_write(int32_t buffer, const void* ptr, int32_t len, int32_t offset) {
    (void)buffer;
    (void)ptr;
    (void)len;
    (void)offset;
    return 0;
}
int32_t wasmos_xfer_buffer_read(int32_t buffer, void* ptr, int32_t len, int32_t offset) {
    (void)buffer;
    (void)ptr;
    (void)len;
    (void)offset;
    return 0;
}

/* Records the outgoing message and reports send_status; no endpoint exists and
 * nothing is queued, so a reply has to be scripted into queued_message. The
 * kernel shim returns 0 on success and a negative transport code otherwise,
 * while send_status is returned verbatim: the failure cases use +1, a value the
 * real ABI never produces, and it still reaches the failure path because
 * wasmos_sys_intent_send only tests for non-zero. */
int32_t wasmos_ipc_send(int32_t destination, int32_t source, int32_t type, int32_t request_id,
                        int32_t arg0, int32_t arg1, int32_t arg2, int32_t arg3) {
    sent_message = (wasmos_ipc_message_t){.type = type,
                                          .request_id = request_id,
                                          .arg0 = arg0,
                                          .arg1 = arg1,
                                          .arg2 = arg2,
                                          .arg3 = arg3,
                                          .source = source,
                                          .destination = destination};
    ++send_count;
    return send_status;
}

/* The awaits the bridge registered (wasmos_ipc_peer_await): the last waiter
 * and awaited endpoint, how many there were, and what the next one answers --
 * 0, or WASMOS_NOENT for an awaited endpoint with no owner. A case that relies
 * on them arms them itself. */
static int32_t await_waiter;
static int32_t await_awaited;
static int await_count;
static int await_status;
/* The send counter at the last await, so a case can tell the await came first. */
static int await_send_count;

int32_t wasmos_ipc_peer_await(int32_t waiter, int32_t awaited) {
    await_waiter = waiter;
    await_awaited = awaited;
    ++await_count;
    await_send_count = send_count;
    return await_status;
}

/* Hands over the one armed reply and disarms it: 1 when queued_message becomes
 * the last-received message, 0 when nothing is armed. `endpoint` is ignored --
 * a single queue serves every endpoint -- so the kernel shim's IPC_ERR_NOENT
 * for an unknown endpoint is unreachable from here. A scripted message that
 * names no source comes from the endpoint the last request went to, as a real
 * reply does (a loop resolves an intent only from that endpoint). */
int32_t wasmos_ipc_drain(int32_t endpoint) {
    (void)endpoint;
    if (!queued_reply) {
        return 0;
    }
    queued_reply = 0;
    if (queued_message.source == 0) {
        queued_message.source = sent_message.destination;
    }
    return 1;
}

/* Reads queued_message by the ABI's field index -- 0=type, 1=request_id,
 * 2=arg0, 3=arg1, 4=source, 5=destination, 6=arg2, 7=arg3 -- which is the order
 * wasmos_ipc_message_read_last walks. Two divergences from the kernel shims: an
 * out-of-range index yields 0 instead of IPC_ERR_INVALID, and the scripted
 * message is readable before any drain has delivered it, where the shims report
 * IPC_ERR_NOENT until a message is stored. Neither is exercised: the cases only
 * read fields after a successful poll. */
int32_t wasmos_ipc_last_field(int32_t field) {
    switch (field) {
    case 0:
        return queued_message.type;
    case 1:
        return queued_message.request_id;
    case 2:
        return queued_message.arg0;
    case 3:
        return queued_message.arg1;
    case 4:
        return queued_message.source;
    case 5:
        return queued_message.destination;
    case 6:
        return queued_message.arg2;
    case 7:
        return queued_message.arg3;
    default:
        return 0;
    }
}

int32_t wasmos_ipc_try_recv_messages(int32_t endpoint, wasmos_ipc_message_t* out, int32_t len) {
    (void)len;
    return stub_ipc_message_take(wasmos_ipc_drain(endpoint), out);
}
int32_t wasmos_ipc_select_wait_recv(int32_t sel, int32_t endpoint, wasmos_ipc_message_t* out,
                                    int32_t len, int32_t timeout_ms) {
    (void)len;
    const int32_t queued = stub_ipc_message_take(wasmos_ipc_drain(endpoint), out);
    if (queued != 0) {
        return queued; /* the kernel's wait returns at once on a queued message */
    }
    const int32_t waited = timeout_ms > 0 ? wasmos_ipc_select_wait_timeout(sel, timeout_ms)
                                          : wasmos_ipc_select_wait(sel);
    return waited < 0 ? waited : stub_ipc_message_take(wasmos_ipc_drain(endpoint), out);
}

/* The loop here takes no doorbell and arms no timer: a notification endpoint
 * is never raised and the clock never has to move. */
int32_t wasmos_ipc_notification_take(int32_t endpoint) {
    (void)endpoint;
    return 0;
}
int32_t wasmos_sched_ticks(void) {
    return 0;
}

/* Select-set creation always fails, so an event loop built on these stubs keeps
 * select_id < 0 and never blocks in wasmos_ipc_select_wait: the cases below
 * drive the queued-message path only, with replies scripted through
 * queued_message/queued_reply. */
int32_t wasmos_ipc_select_create(void) {
    return -1;
}
int32_t wasmos_ipc_select_add(int32_t select_id, int32_t endpoint) {
    (void)select_id;
    (void)endpoint;
    return -1;
}
int32_t wasmos_ipc_select_wait(int32_t select_id) {
    (void)select_id;
    return -1;
}
/* Unreachable for the same reason as the untimed wait -- select_id stays < 0 --
 * but the loop references it, so it has to link. */
int32_t wasmos_ipc_select_wait_timeout(int32_t select_id, int32_t timeout_ms) {
    (void)select_id;
    (void)timeout_ms;
    return -1;
}
int32_t wasmos_ipc_select_destroy(int32_t select_id) {
    (void)select_id;
    return 0;
}

typedef struct {
    int pc;
    uint32_t* events;
    size_t* event_count;
} yield_state_t;

static int32_t yield_task(void* user, uintptr_t* out_value) {
    yield_state_t* state = user;
    if (state->pc == 0) {
        state->events[(*state->event_count)++] = 1u;
        state->pc = 1;
        return wasmos_wasm_coroutine_yield();
    }
    state->events[(*state->event_count)++] = 3u;
    *out_value = 7u;
    return WASMOS_WASM_TASK_COMPLETE;
}

typedef struct {
    int pc;
    wasmos_future_t* future;
    int status;
    uintptr_t value;
} waiter_state_t;

static int32_t waiter_task(void* user, uintptr_t* out_value) {
    waiter_state_t* state = user;
    if (state->pc == 0) {
        state->pc = 1;
        state->status = wasmos_future_await(state->future, &state->value);
        if (state->status == WASMOS_WASM_AWAIT_PENDING)
            return WASMOS_WASM_TASK_YIELDED;
    }
    if (state->pc == 1) {
        state->status = wasmos_future_await(state->future, &state->value);
        if (state->status == WASMOS_WASM_AWAIT_PENDING)
            return WASMOS_WASM_TASK_YIELDED;
        *out_value = state->value;
        return state->status;
    }
    return -1;
}

typedef struct {
    wasmos_promise_t* promise;
    uintptr_t value;
} resolver_state_t;

static int32_t resolver_task(void* user, uintptr_t* out_value) {
    resolver_state_t* state = user;
    if (!wasmos_promise_resolve(state->promise, state->value))
        return -1;
    *out_value = state->value;
    return 0;
}

static int test_yield_await_and_join(void) {
    wasmos_wasm_runtime_t runtime = {0};
    wasmos_wasm_coroutine_t first = {0}, waiter = {0}, resolver = {0};
    wasmos_future_t source;
    wasmos_promise_t promise;
    uint32_t events[4] = {0};
    size_t event_count = 0;
    yield_state_t first_state = {.events = events, .event_count = &event_count};
    waiter_state_t waiter_state = {.future = &source};
    resolver_state_t resolver_state = {.promise = &promise, .value = 42u};
    int32_t joined = 0;
    int32_t status = 0;
    uintptr_t value = 0;

    wasmos_wasm_runtime_init(&runtime);
    wasmos_future_init(&source, &promise);
    if (!wasmos_async_start(&runtime, &first, yield_task, &first_state) ||
        !wasmos_async_start(&runtime, &waiter, waiter_task, &waiter_state) ||
        !wasmos_async_start(&runtime, &resolver, resolver_task, &resolver_state) ||
        wasmos_wasm_coroutine_run(&runtime) != 5 || event_count != 2u || events[0] != 1u ||
        events[1] != 3u || waiter.state != WASMOS_WASM_COROUTINE_DEAD || waiter_state.status != 0 ||
        waiter_state.value != 42u || wasmos_wasm_coroutine_join(&first, &joined) != 0 ||
        joined != 7 || !wasmos_future_poll(&waiter.completion, &status, &value) || status != 0 ||
        value != 42u || wasmos_promise_resolve(&promise, 9u)) {
        return __LINE__;
    }
    return 0;
}

typedef struct {
    unsigned calls;
} callback_state_t;

static int32_t increment(void* user, uintptr_t value, uintptr_t* out_value) {
    callback_state_t* state = user;
    state->calls++;
    *out_value = value + 1u;
    return 0;
}

static int32_t recover(void* user, int32_t status, uintptr_t* out_value) {
    callback_state_t* state = user;
    state->calls++;
    if (status >= 0)
        return -1;
    *out_value = 55u;
    return 0;
}

static int32_t reject_callback(void* user, uintptr_t value, uintptr_t* out_value) {
    (void)user;
    (void)value;
    (void)out_value;
    return -41;
}

static int test_future_chains_and_deferred_callbacks(void) {
    wasmos_wasm_runtime_t runtime = {0};
    wasmos_future_t source, rejected;
    wasmos_promise_t source_promise, rejected_promise;
    wasmos_future_continuation_t plus_one = {0}, recover_continuation = {0},
                                 reject_continuation = {0}, late_continuation = {0};
    wasmos_future_t settled;
    wasmos_promise_t settled_promise;
    wasmos_future_t* child;
    callback_state_t state = {0};
    int32_t status = 0;
    uintptr_t value = 0;

    wasmos_wasm_runtime_init(&runtime);
    wasmos_future_init(&source, &source_promise);
    child = wasmos_future_then(&runtime, &source, &plus_one, increment, NULL, &state);
    if (!child || !wasmos_promise_resolve(&source_promise, 20u) || state.calls != 0u ||
        wasmos_wasm_coroutine_run(&runtime) != 0 || state.calls != 1u ||
        !wasmos_future_poll(child, &status, &value) || status != 0 || value != 21u) {
        return __LINE__;
    }
    wasmos_future_init(&rejected, &rejected_promise);
    child = wasmos_future_then(&runtime, &rejected, &recover_continuation, NULL, recover, &state);
    if (!child || !wasmos_promise_reject(&rejected_promise, -23) ||
        wasmos_promise_reject(&rejected_promise, -24) || wasmos_wasm_coroutine_run(&runtime) != 0 ||
        !wasmos_future_poll(child, &status, &value) || status != 0 || value != 55u) {
        return __LINE__;
    }
    wasmos_future_init(&source, &source_promise);
    child =
        wasmos_future_then(&runtime, &source, &reject_continuation, reject_callback, NULL, NULL);
    if (!child || !wasmos_promise_resolve(&source_promise, 1u) ||
        wasmos_wasm_coroutine_run(&runtime) != 0 || !wasmos_future_poll(child, &status, &value) ||
        status != -41 || value != 0u) {
        return __LINE__;
    }
    /* Registering on an ALREADY-SETTLED future must still defer to the runtime
     * rather than dispatch inline from wasmos_future_then. Every case above
     * registers BEFORE settling, so this is the only one covering the settled
     * branch; without it, calling continuation_dispatch directly from there
     * passes the whole suite. */
    wasmos_future_init(&settled, &settled_promise);
    state.calls = 0u;
    if (!wasmos_promise_resolve(&settled_promise, 70u))
        return __LINE__;
    child = wasmos_future_then(&runtime, &settled, &late_continuation, increment, NULL, &state);
    if (!child || state.calls != 0u || wasmos_wasm_coroutine_run(&runtime) != 0 ||
        state.calls != 1u || !wasmos_future_poll(child, &status, &value) || status != 0 ||
        value != 71u) {
        return __LINE__;
    }
    return 0;
}

static int test_race_and_all(void) {
    wasmos_wasm_runtime_t runtime = {0};
    wasmos_future_t first, second, third;
    wasmos_promise_t first_promise, second_promise, third_promise;
    wasmos_future_group_t race_group = {0}, all_group = {0}, failed_group = {0};
    wasmos_future_continuation_t race_continuations[3] = {0};
    wasmos_future_continuation_t all_continuations[3] = {0};
    wasmos_future_continuation_t failed_continuations[2] = {0};
    uintptr_t values[3] = {0};
    wasmos_future_t* result;
    int32_t status = 0;
    uintptr_t value = 0;

    wasmos_wasm_runtime_init(&runtime);
    wasmos_future_init(&first, &first_promise);
    wasmos_future_init(&second, &second_promise);
    wasmos_future_init(&third, &third_promise);
    result = WASMOS_FUTURE_RACE(&runtime, &race_group, race_continuations, &first, &second, &third);
    if (!result || !wasmos_promise_resolve(&second_promise, 2u) ||
        !wasmos_promise_reject(&first_promise, -9) || !wasmos_promise_resolve(&third_promise, 3u) ||
        wasmos_wasm_coroutine_run(&runtime) != 0 || !wasmos_future_poll(result, &status, &value) ||
        status != 0 || value != 2u || race_group.active) {
        return __LINE__;
    }
    wasmos_future_init(&first, &first_promise);
    wasmos_future_init(&second, &second_promise);
    wasmos_future_init(&third, &third_promise);
    result =
        WASMOS_FUTURE_ALL(&runtime, &all_group, values, all_continuations, &first, &second, &third);
    if (!result || !wasmos_promise_resolve(&third_promise, 3u) ||
        !wasmos_promise_resolve(&first_promise, 1u) ||
        !wasmos_promise_resolve(&second_promise, 2u) || wasmos_wasm_coroutine_run(&runtime) != 0 ||
        !wasmos_future_poll(result, &status, &value) || status != 0 || value != (uintptr_t)values ||
        values[0] != 1u || values[1] != 2u || values[2] != 3u || all_group.active) {
        return __LINE__;
    }
    wasmos_future_init(&first, &first_promise);
    wasmos_future_init(&second, &second_promise);
    result =
        WASMOS_FUTURE_ALL(&runtime, &failed_group, values, failed_continuations, &first, &second);
    /* A fail-fast all settles on the first rejection, immediately marks the
     * group inactive, and unlinks the still-pending source so its later
     * completion is a no-op that never touches group storage. */
    if (!result || !wasmos_promise_reject(&first_promise, -7) ||
        wasmos_wasm_coroutine_run(&runtime) != 0 || !wasmos_future_poll(result, &status, &value) ||
        status != -7 || !failed_group.settled || failed_group.active ||
        failed_continuations[1].active || second.continuations != NULL ||
        !wasmos_promise_resolve(&second_promise, 2u) || wasmos_wasm_coroutine_run(&runtime) != 0 ||
        failed_group.active) {
        return __LINE__;
    }
    return 0;
}

static int test_contracts(void) {
    wasmos_wasm_runtime_t runtime = {0}, other = {0};
    wasmos_wasm_coroutine_t coroutine = {0};
    wasmos_future_t future;
    wasmos_promise_t promise;
    wasmos_future_continuation_t continuation = {0};

    wasmos_wasm_runtime_init(&runtime);
    wasmos_wasm_runtime_init(&other);
    wasmos_future_init(&future, &promise);
    if (wasmos_wasm_coroutine_run(NULL) != -1 || wasmos_future_await(&future, NULL) != -1 ||
        wasmos_promise_reject(&promise, 0) ||
        !wasmos_future_then(&runtime, &future, &continuation, NULL, NULL, NULL) ||
        wasmos_future_then(&other, &future, &(wasmos_future_continuation_t){0}, NULL, NULL, NULL) ||
        !wasmos_async_start(&runtime, &coroutine, yield_task, NULL) ||
        wasmos_async_start(&runtime, &coroutine, yield_task, NULL) ||
        wasmos_future_race(&runtime, NULL, NULL, 0, NULL) ||
        wasmos_future_all(&runtime, NULL, NULL, 0, NULL, NULL)) {
        return __LINE__;
    }
    return 0;
}

static int32_t reject_arg0(void* user, const wasmos_ipc_message_t* reply) {
    (void)user;
    return reply->arg0 < 0 ? reply->arg0 : 0;
}

/* A reply-status callback that returns arg0 as is, positive values included. */
static int32_t status_from_arg0(void* user, const wasmos_ipc_message_t* reply) {
    (void)user;
    return reply->arg0;
}

static int test_ipc_future(void) {
    wasmos_sys_event_loop_t loop;
    wasmos_sys_wasm_ipc_future_t operation;
    wasmos_future_t* future;
    int32_t request_id = 0;
    int32_t status = 0;
    uintptr_t value = 0;

    send_status = 0;
    queued_reply = 0;
    wasmos_sys_event_loop_init(&loop, 55, 700);
    wasmos_sys_wasm_ipc_future_init(&operation, NULL, NULL);
    future =
        wasmos_sys_wasm_ipc_future_send(&loop, &operation, 44, 55, 0x123, 1, 2, 3, 4, &request_id);
    if (future != &operation.future || request_id != 700 || !operation.active ||
        sent_message.destination != 44 || sent_message.source != 55 ||
        sent_message.request_id != request_id) {
        return __LINE__;
    }
    queued_message = (wasmos_ipc_message_t){
        .type = 0x280, .request_id = request_id, .arg0 = 77, .source = 44, .destination = 55};
    queued_reply = 1;
    if (wasmos_sys_event_loop_poll(&loop, 1) != 1 || operation.active ||
        !wasmos_future_poll(future, &status, &value) || status != 0 ||
        value != (uintptr_t)&operation.reply || operation.reply.arg0 != 77) {
        return __LINE__;
    }
    wasmos_sys_wasm_ipc_future_init(&operation, reject_arg0, NULL);
    future = wasmos_sys_wasm_ipc_future_send(&loop, &operation, 44, 55, 1, 0, 0, 0, 0, NULL);
    queued_message = (wasmos_ipc_message_t){.request_id = sent_message.request_id, .arg0 = -29};
    queued_reply = 1;
    if (!future || wasmos_sys_event_loop_poll(&loop, 1) != 1 ||
        !wasmos_future_poll(future, &status, &value) || status != -29 || value != 0) {
        return __LINE__;
    }
    /* Regression: #658: a refused send rejects with the send's own status. */
    send_status = WASMOS_FULL;
    wasmos_sys_wasm_ipc_future_init(&operation, NULL, NULL);
    future = wasmos_sys_wasm_ipc_future_send(&loop, &operation, 44, 55, 1, 0, 0, 0, 0, NULL);
    if (future != &operation.future || operation.active ||
        !wasmos_future_poll(future, &status, &value) || status != WASMOS_FULL) {
        return __LINE__;
    }
    send_status = 0;
    return 0;
}

/* The kernel's hangup of `dead`, delivered on `endpoint`: request id 0, from no
 * endpoint, arg0 naming the endpoint that was the peer (doc 09, "Peer Hangup"). */
static wasmos_ipc_message_t hangup_of(int32_t dead, int32_t endpoint) {
    return (wasmos_ipc_message_t){.type = WASMOS_IPC_HANGUP,
                                  .request_id = 0,
                                  .source = UINT32_MAX,
                                  .destination = (uint32_t)endpoint,
                                  .arg0 = (uint32_t)dead,
                                  .arg1 = 0x77u};
}

static int g_hangups_seen;
static int32_t g_hangup_arg0;
static void count_hangup(void* user, const wasmos_ipc_message_t* msg) {
    (void)user;
    ++g_hangups_seen;
    g_hangup_arg0 = (int32_t)msg->arg0;
}

/* Regression: #798 -- the IPC-future bridge followed no server: a server that
 * ended with a request outstanding left that request's future pending forever,
 * so every future-based client registered an await and rejected its own
 * futures by hand. Its hangup rejects the future addressed to it with
 * WASMOS_PEER_GONE, and the hangup still reaches the owner's handler (#155:
 * no receive path discards a hangup). */
static int test_a_servers_hangup_rejects_its_future(void) {
    wasmos_sys_event_loop_t loop;
    wasmos_sys_wasm_ipc_future_t operation;
    wasmos_future_t* future;
    int32_t status = 0;
    uintptr_t value = 0;

    send_status = 0;
    queued_reply = 0;
    await_status = 0;
    g_hangups_seen = 0;
    wasmos_sys_event_loop_init(&loop, 55, 1300);
    if (wasmos_sys_event_register(&loop, WASMOS_IPC_HANGUP, count_hangup, NULL) != 0) {
        return __LINE__;
    }
    wasmos_sys_wasm_ipc_future_init(&operation, NULL, NULL);
    future = wasmos_sys_wasm_ipc_future_send(&loop, &operation, 44, 55, 0x123, 0, 0, 0, 0, NULL);
    if (!future || wasmos_future_poll(future, &status, &value)) {
        return __LINE__;
    }
    queued_message = hangup_of(44, 55);
    queued_reply = 1;
    if (wasmos_sys_event_loop_poll(&loop, 1) != 1) {
        return __LINE__;
    }
    if (!wasmos_future_poll(future, &status, &value) || status != WASMOS_PEER_GONE) {
        return __LINE__; /* the request to the ended server stays pending */
    }
    if (operation.active) {
        return __LINE__;
    }
    if (g_hangups_seen != 1 || g_hangup_arg0 != 44) {
        return __LINE__; /* the owner's handler did not hear of the end */
    }
    return 0;
}

/* Regression: #798 -- a hangup rejects only the futures addressed to the
 * server that ended: with requests outstanding to two servers from one reply
 * endpoint, the other one's future still settles on its reply. */
static int test_a_hangup_rejects_only_its_servers_futures(void) {
    wasmos_sys_event_loop_t loop;
    wasmos_sys_wasm_ipc_future_t first;
    wasmos_sys_wasm_ipc_future_t second;
    wasmos_future_t* first_future;
    wasmos_future_t* second_future;
    int32_t first_request = 0;
    int32_t status = 0;
    uintptr_t value = 0;

    send_status = 0;
    queued_reply = 0;
    await_status = 0;
    g_hangups_seen = 0;
    wasmos_sys_event_loop_init(&loop, 55, 1400);
    (void)wasmos_sys_event_register(&loop, WASMOS_IPC_HANGUP, count_hangup, NULL);
    wasmos_sys_wasm_ipc_future_init(&first, NULL, NULL);
    wasmos_sys_wasm_ipc_future_init(&second, NULL, NULL);
    first_future =
        wasmos_sys_wasm_ipc_future_send(&loop, &first, 44, 55, 0x123, 0, 0, 0, 0, &first_request);
    second_future =
        wasmos_sys_wasm_ipc_future_send(&loop, &second, 46, 55, 0x124, 0, 0, 0, 0, NULL);
    if (!first_future || !second_future) {
        return __LINE__;
    }
    queued_message = hangup_of(46, 55);
    queued_reply = 1;
    (void)wasmos_sys_event_loop_poll(&loop, 1);
    if (!wasmos_future_poll(second_future, &status, &value) || status != WASMOS_PEER_GONE) {
        return __LINE__;
    }
    if (wasmos_future_poll(first_future, &status, &value)) {
        return __LINE__; /* the live server's request was settled by another's end */
    }
    queued_message = (wasmos_ipc_message_t){
        .type = 0x280, .request_id = first_request, .arg0 = 5, .source = 44, .destination = 55};
    queued_reply = 1;
    (void)wasmos_sys_event_loop_poll(&loop, 1);
    if (!wasmos_future_poll(first_future, &status, &value) || status != 0) {
        return __LINE__;
    }
    return g_hangups_seen == 1 ? 0 : __LINE__;
}

/* Regression: #798 -- a server that ends before it ever answered owes the
 * reply endpoint no hangup of its own (doc 09, "Peer Hangup"), so the bridge
 * awaits the destination on every send, before the send; a destination with
 * no owner left rejects the future with WASMOS_PEER_GONE and nothing is sent. */
static int test_a_send_awaits_its_destination(void) {
    wasmos_sys_event_loop_t loop;
    wasmos_sys_wasm_ipc_future_t operation;
    wasmos_future_t* future;
    int32_t status = 0;
    uintptr_t value = 0;
    int sends_before;

    send_status = 0;
    queued_reply = 0;
    await_status = 0;
    await_count = 0;
    await_waiter = await_awaited = -1;
    wasmos_sys_event_loop_init(&loop, 55, 1500);
    wasmos_sys_wasm_ipc_future_init(&operation, NULL, NULL);
    sends_before = send_count;
    future = wasmos_sys_wasm_ipc_future_send(&loop, &operation, 44, 55, 0x123, 0, 0, 0, 0, NULL);
    if (!future || await_count != 1 || await_waiter != 55 || await_awaited != 44) {
        return __LINE__; /* the destination was not awaited */
    }
    if (await_send_count != sends_before) {
        return __LINE__; /* the await came after the send */
    }
    wasmos_sys_wasm_ipc_future_cancel(&operation, WASMOS_ERR_LIBSYS_BAD_ARGS);

    await_status = WASMOS_NOENT;
    sends_before = send_count;
    wasmos_sys_wasm_ipc_future_init(&operation, NULL, NULL);
    future = wasmos_sys_wasm_ipc_future_send(&loop, &operation, 47, 55, 0x123, 0, 0, 0, 0, NULL);
    await_status = 0;
    if (!future || !wasmos_future_poll(future, &status, &value) || status != WASMOS_PEER_GONE) {
        return __LINE__;
    }
    if (send_count != sends_before || operation.active) {
        return __LINE__; /* a request went to an endpoint with no owner */
    }
    return 0;
}

/* Regression: #658. A non-negative status names no failure, so a reply-status
 * callback returning one, or a cancel given one, rejects the future with
 * WASMOS_ERR_LIBSYS_BAD_FUTURE_STATUS rather than a bare -1. */
static int test_a_non_negative_rejection_is_named(void) {
    wasmos_sys_event_loop_t loop;
    wasmos_sys_wasm_ipc_future_t positive;
    wasmos_sys_wasm_ipc_future_t cancelled;
    wasmos_future_t* future;
    int32_t status = 0;
    uintptr_t value = 0;

    send_status = 0;
    queued_reply = 0;
    wasmos_sys_event_loop_init(&loop, 55, 750);
    wasmos_sys_wasm_ipc_future_init(&positive, status_from_arg0, NULL);
    future = wasmos_sys_wasm_ipc_future_send(&loop, &positive, 44, 55, 1, 0, 0, 0, 0, NULL);
    queued_message =
        (wasmos_ipc_message_t){.request_id = sent_message.request_id, .arg0 = 5, .source = 44};
    queued_reply = 1;
    if (!future || wasmos_sys_event_loop_poll(&loop, 1) != 1 ||
        !wasmos_future_poll(future, &status, &value) ||
        status != WASMOS_ERR_LIBSYS_BAD_FUTURE_STATUS) {
        return __LINE__;
    }
    wasmos_sys_wasm_ipc_future_init(&cancelled, NULL, NULL);
    future = wasmos_sys_wasm_ipc_future_send(&loop, &cancelled, 44, 55, 1, 0, 0, 0, 0, NULL);
    wasmos_sys_wasm_ipc_future_cancel(&cancelled, 0);
    if (!future || !wasmos_future_poll(future, &status, &value) ||
        status != WASMOS_ERR_LIBSYS_BAD_FUTURE_STATUS) {
        return __LINE__;
    }
    return 0;
}

/* The callable exports a language binding uses reach the loop: a handler
 * registered through them hears its message type, an intent sent through them
 * resolves on its reply, and a cancelled intent's reply reaches no callback. */
static int g_exported_handled;
static int g_exported_resolved;
static void exported_on_message(void* user, const wasmos_ipc_message_t* msg) {
    (void)user;
    g_exported_handled = msg->arg0;
}
static void exported_on_resolve(void* user, const wasmos_ipc_message_t* msg) {
    (void)user;
    g_exported_resolved = msg->arg0;
}

static int test_exported_loop_calls(void) {
    wasmos_sys_event_loop_t loop;
    int32_t request_id = 0;

    send_status = 0;
    queued_reply = 0;
    g_exported_handled = 0;
    g_exported_resolved = 0;
    wasmos_sys_wasm_event_loop_init(&loop, 55, 900);
    if (wasmos_sys_wasm_event_register(&loop, 0x7A1, exported_on_message, NULL) != 0) {
        return __LINE__;
    }
    queued_message = (wasmos_ipc_message_t){.type = 0x7A1, .arg0 = 11, .destination = 55};
    queued_reply = 1;
    if (wasmos_sys_wasm_event_loop_drain(&loop, 1) != 1 || g_exported_handled != 11) {
        return __LINE__;
    }
    if (wasmos_sys_wasm_intent_send(
            &loop, 44, 55, 0x123, 1, 2, 3, 4, exported_on_resolve, NULL, &request_id) != 0 ||
        request_id != 900 || sent_message.request_id != 900 || sent_message.type != 0x123) {
        return __LINE__;
    }
    queued_message = (wasmos_ipc_message_t){.type = 0x280, .request_id = 900, .arg0 = 22};
    queued_reply = 1;
    if (wasmos_sys_wasm_event_loop_drain(&loop, 1) != 1 || g_exported_resolved != 22) {
        return __LINE__;
    }
    if (wasmos_sys_wasm_intent_send(
            &loop, 44, 55, 0x123, 0, 0, 0, 0, exported_on_resolve, NULL, &request_id) != 0) {
        return __LINE__;
    }
    wasmos_sys_wasm_intent_cancel(&loop, request_id);
    g_exported_resolved = 0;
    queued_message = (wasmos_ipc_message_t){.type = 0x280, .request_id = request_id, .arg0 = 33};
    queued_reply = 1;
    (void)wasmos_sys_wasm_event_loop_drain(&loop, 1);
    if (g_exported_resolved != 0) {
        return __LINE__;
    }
    return 0;
}

static int test_fs_request_future(void) {
    wasmos_sys_event_loop_t loop;
    wasmos_sys_wasm_fs_request_t request;
    wasmos_future_t* future;
    int32_t status = 0;
    uintptr_t value = 0;

    send_status = 0;
    queued_reply = 0;
    wasmos_sys_event_loop_init(&loop, 55, 900);
    wasmos_sys_wasm_fs_request_init(&request);
    future =
        wasmos_sys_wasm_fs_request_send(&loop, &request, 44, 55, FS_IPC_OPEN_REQ, 1, 2, 3, 4, NULL);
    if (future != &request.ipc.future || sent_message.request_id != 900) {
        return __LINE__;
    }
    queued_message = (wasmos_ipc_message_t){
        .type = FS_IPC_RESP, .request_id = sent_message.request_id, .arg0 = 17};
    queued_reply = 1;
    if (wasmos_sys_event_loop_poll(&loop, 1) != 1 || !wasmos_future_poll(future, &status, &value) ||
        status != 0 || wasmos_sys_wasm_fs_request_reply(&request)->arg0 != 17) {
        return __LINE__;
    }
    wasmos_sys_wasm_fs_request_init(&request);
    future =
        wasmos_sys_wasm_fs_request_send(&loop, &request, 44, 55, FS_IPC_OPEN_REQ, 0, 0, 0, 0, NULL);
    queued_message = (wasmos_ipc_message_t){.type = 0x77, .request_id = sent_message.request_id};
    queued_reply = 1;
    if (!future || wasmos_sys_event_loop_poll(&loop, 1) != 1 ||
        !wasmos_future_poll(future, &status, &value) || status >= 0) {
        return __LINE__;
    }
    return 0;
}

/* Regression: #655 -- an FS request's future rejected every FS_IPC_ERROR reply
 * with -1, dropping the packed code the reply carries, and failed at once on
 * fs-manager's retryable answer. The synchronous bindings (libc_fs_exchange,
 * src/libc/src/unistd.c) return the reply's code and retry
 * WASMOS_ERR_FS_CLIENT_INFLIGHT, the one retryable fs code
 * (docs/architecture/33-completion-ports.md, "Plain IPC"), up to 256 tries,
 * yielding between them; WASMOS_ERR_FS_BUSY is final. */

/* Sends `msg_type` on a fresh FS request and answers it with one reply. */
static wasmos_future_t* fs_request_answered(wasmos_sys_event_loop_t* loop,
                                            wasmos_sys_wasm_fs_request_t* request, int32_t type,
                                            int32_t arg0) {
    wasmos_future_t* future;

    wasmos_sys_wasm_fs_request_init(request);
    future =
        wasmos_sys_wasm_fs_request_send(loop, request, 44, 55, FS_IPC_OPEN_REQ, 1, 2, 3, 4, NULL);
    queued_message =
        (wasmos_ipc_message_t){.type = type, .request_id = sent_message.request_id, .arg0 = arg0};
    queued_reply = 1;
    (void)wasmos_sys_event_loop_poll(loop, 1);
    return future;
}

static int test_fs_request_rejects_with_the_reply_code(void) {
    wasmos_sys_event_loop_t loop;
    wasmos_sys_wasm_fs_request_t request;
    wasmos_future_t* future;
    int32_t status = 0;
    uintptr_t value = 0;

    send_status = 0;
    queued_reply = 0;
    wasmos_sys_event_loop_init(&loop, 55, 900);
    future = fs_request_answered(&loop, &request, FS_IPC_ERROR, WASMOS_ERR_FS_NOT_FOUND);
    if (!future || !wasmos_future_poll(future, &status, &value) ||
        status != WASMOS_ERR_FS_NOT_FOUND) {
        return __LINE__;
    }
    /* An error reply that carries no code, and a reply of an unexpected type,
     * are a broken exchange rather than a verdict on the request. */
    future = fs_request_answered(&loop, &request, FS_IPC_ERROR, 0);
    if (!future || !wasmos_future_poll(future, &status, &value) ||
        status != WASMOS_ERR_FS_BACKEND_IPC) {
        return __LINE__;
    }
    future = fs_request_answered(&loop, &request, 0x77, 0);
    if (!future || !wasmos_future_poll(future, &status, &value) ||
        status != WASMOS_ERR_FS_BACKEND_IPC) {
        return __LINE__;
    }
    /* BUSY is final: it rejects at once, with no resend and no yield. */
    send_count = 0;
    yield_count = 0;
    future = fs_request_answered(&loop, &request, FS_IPC_ERROR, WASMOS_ERR_FS_BUSY);
    if (!future || !wasmos_future_poll(future, &status, &value) || status != WASMOS_ERR_FS_BUSY ||
        send_count != 1 || yield_count != 0) {
        return __LINE__;
    }
    return 0;
}

static int test_fs_request_retries_client_inflight(void) {
    wasmos_sys_event_loop_t loop;
    wasmos_sys_wasm_fs_request_t request;
    wasmos_future_t* future;
    int32_t status = 0;
    uintptr_t value = 0;
    int32_t first_id;

    send_status = 0;
    queued_reply = 0;
    send_count = 0;
    yield_count = 0;
    wasmos_sys_event_loop_init(&loop, 55, 900);
    future = fs_request_answered(&loop, &request, FS_IPC_ERROR, WASMOS_ERR_FS_CLIENT_INFLIGHT);
    first_id = queued_message.request_id;
    if (!future || wasmos_future_poll(future, &status, &value) || send_count != 2 ||
        sent_message.request_id == first_id || sent_message.type != FS_IPC_OPEN_REQ ||
        sent_message.destination != 44 || sent_message.source != 55 || sent_message.arg0 != 1 ||
        sent_message.arg1 != 2 || sent_message.arg2 != 3 || sent_message.arg3 != 4) {
        return __LINE__;
    }
    queued_message = (wasmos_ipc_message_t){.type = FS_IPC_ERROR,
                                            .request_id = sent_message.request_id,
                                            .arg0 = WASMOS_ERR_FS_CLIENT_INFLIGHT};
    queued_reply = 1;
    (void)wasmos_sys_event_loop_poll(&loop, 1);
    queued_message = (wasmos_ipc_message_t){
        .type = FS_IPC_RESP, .request_id = sent_message.request_id, .arg0 = 17};
    queued_reply = 1;
    (void)wasmos_sys_event_loop_poll(&loop, 1);
    if (!wasmos_future_poll(future, &status, &value) || status != 0 || send_count != 3 ||
        yield_count != 2 || wasmos_sys_wasm_fs_request_reply(&request)->arg0 != 17) {
        return __LINE__;
    }
    return 0;
}

static int test_fs_request_client_inflight_that_never_clears(void) {
    wasmos_sys_event_loop_t loop;
    wasmos_sys_wasm_fs_request_t request;
    wasmos_future_t* future;
    int32_t status = 0;
    uintptr_t value = 0;

    send_status = 0;
    queued_reply = 0;
    send_count = 0;
    yield_count = 0;
    wasmos_sys_event_loop_init(&loop, 55, 900);
    future = fs_request_answered(&loop, &request, FS_IPC_ERROR, WASMOS_ERR_FS_CLIENT_INFLIGHT);
    for (int i = 0; i < 1000 && future && !wasmos_future_poll(future, &status, &value); ++i) {
        queued_message = (wasmos_ipc_message_t){.type = FS_IPC_ERROR,
                                                .request_id = sent_message.request_id,
                                                .arg0 = WASMOS_ERR_FS_CLIENT_INFLIGHT};
        queued_reply = 1;
        (void)wasmos_sys_event_loop_poll(&loop, 1);
    }
    if (!future || !wasmos_future_poll(future, &status, &value) ||
        status != WASMOS_ERR_FS_CLIENT_INFLIGHT || send_count != 256 || yield_count != 255) {
        return __LINE__;
    }
    return 0;
}

/* Regression: #817 -- the FS request future retried a send that found
 * fs-manager's queue full up to 4096 times, a yield apart, inside the loop
 * step of every user (and, for a resend, inside the reply callback), and
 * reported a send to an fs-manager that had ended as
 * WASMOS_ERR_FS_BACKEND_IPC. The future makes one send: a full queue rejects
 * it with WASMOS_FULL at once, for the caller to retry on a later turn of its
 * loop, and an fs-manager that has ended rejects it with WASMOS_PEER_GONE. */
static int test_fs_request_full_queue_rejects_at_once(void) {
    wasmos_sys_event_loop_t loop;
    wasmos_sys_wasm_fs_request_t request;
    wasmos_future_t* future;
    int32_t status = 0;
    uintptr_t value = 0;

    queued_reply = 0;
    send_count = 0;
    yield_count = 0;
    send_status = WASMOS_FULL;
    wasmos_sys_event_loop_init(&loop, 55, 900);
    wasmos_sys_wasm_fs_request_init(&request);
    future =
        wasmos_sys_wasm_fs_request_send(&loop, &request, 44, 55, FS_IPC_OPEN_REQ, 1, 2, 3, 4, NULL);
    send_status = 0;
    if (!future || !wasmos_future_poll(future, &status, &value) || status != WASMOS_FULL ||
        send_count != 1 || yield_count != 0) {
        return __LINE__;
    }
    return 0;
}

static int test_fs_request_to_an_ended_fs_manager_is_peer_gone(void) {
    wasmos_sys_event_loop_t loop;
    wasmos_sys_wasm_fs_request_t request;
    wasmos_future_t* future;
    int32_t status = 0;
    uintptr_t value = 0;

    queued_reply = 0;
    send_status = WASMOS_NOENT;
    wasmos_sys_event_loop_init(&loop, 55, 900);
    wasmos_sys_wasm_fs_request_init(&request);
    future =
        wasmos_sys_wasm_fs_request_send(&loop, &request, 44, 55, FS_IPC_OPEN_REQ, 1, 2, 3, 4, NULL);
    send_status = 0;
    if (!future || !wasmos_future_poll(future, &status, &value) || status != WASMOS_PEER_GONE) {
        return __LINE__;
    }
    return 0;
}

/* The resend a CLIENT_INFLIGHT answer makes follows the same rules from inside
 * the reply callback: one send, WASMOS_FULL for a full queue, WASMOS_PEER_GONE
 * for an fs-manager that ended after it answered CLIENT_INFLIGHT. */
static int test_fs_request_inflight_resend_failures_are_named(void) {
    wasmos_sys_event_loop_t loop;
    wasmos_sys_wasm_fs_request_t request;
    wasmos_future_t* future;
    int32_t status = 0;
    uintptr_t value = 0;

    queued_reply = 0;
    send_status = 0;
    wasmos_sys_event_loop_init(&loop, 55, 900);
    wasmos_sys_wasm_fs_request_init(&request);
    future =
        wasmos_sys_wasm_fs_request_send(&loop, &request, 44, 55, FS_IPC_OPEN_REQ, 1, 2, 3, 4, NULL);
    queued_message = (wasmos_ipc_message_t){.type = FS_IPC_ERROR,
                                            .request_id = sent_message.request_id,
                                            .arg0 = WASMOS_ERR_FS_CLIENT_INFLIGHT};
    queued_reply = 1;
    send_status = WASMOS_NOENT;
    (void)wasmos_sys_event_loop_poll(&loop, 1);
    send_status = 0;
    if (!future || !wasmos_future_poll(future, &status, &value) || status != WASMOS_PEER_GONE) {
        return __LINE__;
    }

    wasmos_sys_wasm_fs_request_init(&request);
    future =
        wasmos_sys_wasm_fs_request_send(&loop, &request, 44, 55, FS_IPC_OPEN_REQ, 1, 2, 3, 4, NULL);
    queued_message = (wasmos_ipc_message_t){.type = FS_IPC_ERROR,
                                            .request_id = sent_message.request_id,
                                            .arg0 = WASMOS_ERR_FS_CLIENT_INFLIGHT};
    queued_reply = 1;
    send_count = 0;
    yield_count = 0;
    send_status = WASMOS_FULL;
    (void)wasmos_sys_event_loop_poll(&loop, 1);
    send_status = 0;
    if (!future || !wasmos_future_poll(future, &status, &value) || status != WASMOS_FULL ||
        send_count != 1 || yield_count != 1) {
        return __LINE__;
    }
    return 0;
}

/* A predicate that answers WASMOS_SYS_IPC_FUTURE_RESENT without having sent
 * anything (a boolean "mismatch" result is 1) rejects the future: with no intent
 * behind it, nothing would ever settle a future left pending. */
static int32_t answers_one(void* user, const wasmos_ipc_message_t* reply) {
    (void)user;
    (void)reply;
    return 1;
}

static int test_ipc_future_resent_without_a_send_rejects(void) {
    wasmos_sys_event_loop_t loop;
    wasmos_sys_wasm_ipc_future_t operation;
    wasmos_future_t* future;
    int32_t status = 0;
    uintptr_t value = 0;

    send_status = 0;
    queued_reply = 0;
    wasmos_sys_event_loop_init(&loop, 55, 900);
    wasmos_sys_wasm_ipc_future_init(&operation, answers_one, NULL);
    future = wasmos_sys_wasm_ipc_future_send(&loop, &operation, 44, 55, 0x280, 0, 0, 0, 0, NULL);
    queued_message = (wasmos_ipc_message_t){.type = 0x280, .request_id = sent_message.request_id};
    queued_reply = 1;
    (void)wasmos_sys_event_loop_poll(&loop, 1);
    if (!future || !wasmos_future_poll(future, &status, &value) ||
        status != WASMOS_ERR_LIBSYS_BAD_FUTURE_STATUS) {
        return __LINE__;
    }
    return 0;
}

/* finish() reports how the operation settled: a rejected request's status, not
 * the zeroed reply a send failure leaves behind, which would read as success. */
static int test_fs_operation_finish_reports_a_rejection(void) {
    wasmos_sys_event_loop_t loop;
    wasmos_sys_wasm_fs_operation_t operation;
    wasmos_future_t* future;
    int32_t status = 0;
    uintptr_t value = 0;

    queued_reply = 0;
    wasmos_sys_event_loop_init(&loop, 55, 900);
    wasmos_sys_wasm_fs_operation_init(&operation);
    send_status = 1;
    future = wasmos_sys_wasm_fs_close_async(&loop, &operation, 44, 55, 3, NULL);
    send_status = 0;
    if (!future || !wasmos_future_poll(future, &status, &value) ||
        status != WASMOS_ERR_FS_BACKEND_IPC) {
        return __LINE__;
    }
    if (wasmos_sys_wasm_fs_operation_finish(&operation, NULL, 0, NULL) !=
        WASMOS_ERR_FS_BACKEND_IPC) {
        return __LINE__;
    }
    future = wasmos_sys_wasm_fs_close_async(&loop, &operation, 44, 55, 3, NULL);
    queued_message = (wasmos_ipc_message_t){
        .type = FS_IPC_ERROR, .request_id = sent_message.request_id, .arg0 = WASMOS_ERR_FS_BAD_FD};
    queued_reply = 1;
    (void)wasmos_sys_event_loop_poll(&loop, 1);
    if (!future ||
        wasmos_sys_wasm_fs_operation_finish(&operation, NULL, 0, NULL) != WASMOS_ERR_FS_BAD_FD) {
        return __LINE__;
    }
    if (wasmos_sys_wasm_fs_operation_finish(NULL, NULL, 0, NULL) != WASMOS_ERR_FS_BAD_ARGS) {
        return __LINE__;
    }
    return 0;
}

/* ------------------------------------------------------------------------
 * Parity with the native suite (tests/unit/test_native_coroutine.c). None of
 * the scenarios below depend on the stackful model, so they apply to the
 * stackless runtime unchanged. Mirrored in tests/unit/test_as_coroutine.ts.
 * ---------------------------------------------------------------------- */

#define TEST_WAITER_COUNT 4u
#define TEST_STRESS_COUNT 8u
#define TEST_STRESS_YIELDS 4u

typedef struct {
    int pc;
    wasmos_future_t* future;
    int32_t status;
    uintptr_t value;
} many_waiter_state_t;

static int32_t many_waiter_task(void* user, uintptr_t* out_value) {
    many_waiter_state_t* state = user;
    state->status = wasmos_future_await(state->future, &state->value);
    if (state->status == WASMOS_WASM_AWAIT_PENDING) {
        state->pc = 1;
        return WASMOS_WASM_TASK_YIELDED;
    }
    *out_value = state->value;
    return state->status;
}

/* Several coroutines parked on ONE future. The runtime keeps them on a
 * singly-linked wait list and splices the whole list at settle time; with a
 * single waiter that loop body runs once with next == NULL, so it was in
 * effect untested. */
static int test_multiple_waiters(void) {
    for (int failing = 0; failing < 2; ++failing) {
        wasmos_wasm_runtime_t runtime = {0};
        wasmos_wasm_coroutine_t coroutines[TEST_WAITER_COUNT] = {0};
        many_waiter_state_t states[TEST_WAITER_COUNT] = {0};
        wasmos_future_t future;
        wasmos_promise_t promise;

        wasmos_wasm_runtime_init(&runtime);
        wasmos_future_init(&future, &promise);
        for (size_t i = 0; i < TEST_WAITER_COUNT; ++i) {
            states[i].future = &future;
            if (!wasmos_async_start(&runtime, &coroutines[i], many_waiter_task, &states[i]))
                return __LINE__;
        }
        if (wasmos_wasm_coroutine_run(&runtime) != (int)TEST_WAITER_COUNT)
            return __LINE__;
        if (failing == 0) {
            if (!wasmos_promise_resolve(&promise, 77u))
                return __LINE__;
        } else if (!wasmos_promise_reject(&promise, -31)) {
            return __LINE__;
        }
        /* Settling wakes ALL of them, so the second drain resumes each once. */
        if (wasmos_wasm_coroutine_run(&runtime) != (int)TEST_WAITER_COUNT)
            return __LINE__;
        for (size_t i = 0; i < TEST_WAITER_COUNT; ++i) {
            if (coroutines[i].state != WASMOS_WASM_COROUTINE_DEAD)
                return __LINE__;
            if (failing == 0 && (states[i].status != 0 || states[i].value != 77u))
                return __LINE__;
            if (failing != 0 && (states[i].status != -31 || states[i].value != 0u))
                return __LINE__;
        }
    }
    return 0;
}

typedef struct {
    int pc;
} target_state_t;

static int32_t target_task(void* user, uintptr_t* out_value) {
    target_state_t* state = user;
    if (state->pc == 0) {
        state->pc = 1;
        return WASMOS_WASM_TASK_YIELDED;
    }
    *out_value = 23u;
    return WASMOS_WASM_TASK_COMPLETE;
}

typedef struct {
    wasmos_wasm_coroutine_t* target;
    int32_t status;
    int32_t result;
} joiner_state_t;

static int32_t joiner_task(void* user, uintptr_t* out_value) {
    joiner_state_t* state = user;
    (void)out_value;
    state->status = wasmos_wasm_coroutine_join(state->target, &state->result);
    if (state->status == WASMOS_WASM_AWAIT_PENDING)
        return WASMOS_WASM_TASK_YIELDED;
    return 0;
}

/* The same wait list, reached through a coroutine's completion future. */
static int test_multiple_joiners(void) {
    wasmos_wasm_runtime_t runtime = {0};
    wasmos_wasm_coroutine_t target = {0};
    wasmos_wasm_coroutine_t joiners[TEST_WAITER_COUNT] = {0};
    joiner_state_t states[TEST_WAITER_COUNT] = {0};
    target_state_t target_state = {0};

    wasmos_wasm_runtime_init(&runtime);
    if (!wasmos_async_start(&runtime, &target, target_task, &target_state))
        return __LINE__;
    for (size_t i = 0; i < TEST_WAITER_COUNT; ++i) {
        states[i].target = &target;
        if (!wasmos_async_start(&runtime, &joiners[i], joiner_task, &states[i]))
            return __LINE__;
    }
    if (wasmos_wasm_coroutine_run(&runtime) < 0)
        return __LINE__;
    for (size_t i = 0; i < TEST_WAITER_COUNT; ++i) {
        /* Every joiner sees the target's return value, not just the first. */
        if (joiners[i].state != WASMOS_WASM_COROUTINE_DEAD || states[i].status != 0 ||
            states[i].result != 23) {
            return __LINE__;
        }
    }
    if (target.state != WASMOS_WASM_COROUTINE_DEAD)
        return __LINE__;
    return 0;
}

typedef struct {
    unsigned remaining;
    unsigned* completed;
} stress_state_t;

static int32_t stress_task(void* user, uintptr_t* out_value) {
    stress_state_t* state = user;
    if (state->remaining > 0u) {
        state->remaining--;
        return WASMOS_WASM_TASK_YIELDED;
    }
    (*state->completed)++;
    *out_value = 0u;
    return WASMOS_WASM_TASK_COMPLETE;
}

/* Round-robin fairness at scale: the exact resume count is the schedule, so a
 * queue that starved or double-scheduled anyone changes it. */
static int test_scheduler_stress(void) {
    wasmos_wasm_runtime_t runtime = {0};
    wasmos_wasm_coroutine_t coroutines[TEST_STRESS_COUNT] = {0};
    stress_state_t states[TEST_STRESS_COUNT] = {0};
    unsigned completed = 0u;

    wasmos_wasm_runtime_init(&runtime);
    for (size_t i = 0; i < TEST_STRESS_COUNT; ++i) {
        states[i].remaining = TEST_STRESS_YIELDS;
        states[i].completed = &completed;
        if (!wasmos_async_start(&runtime, &coroutines[i], stress_task, &states[i]))
            return __LINE__;
    }
    if (wasmos_wasm_coroutine_run(&runtime) !=
            (int)(TEST_STRESS_COUNT * (TEST_STRESS_YIELDS + 1u)) ||
        completed != TEST_STRESS_COUNT) {
        return __LINE__;
    }
    for (size_t i = 0; i < TEST_STRESS_COUNT; ++i) {
        int32_t status = -1;
        uintptr_t value = 1u;
        if (!wasmos_future_poll(&coroutines[i].completion, &status, &value) || status != 0 ||
            value != 0u) {
            return __LINE__;
        }
    }
    return 0;
}

typedef struct {
    wasmos_wasm_runtime_t* runtime;
    wasmos_future_t* settled;
    wasmos_future_continuation_t nested;
    wasmos_future_t* nested_child;
    int reentrant_run_result;
    callback_state_t nested_state;
} reentrant_state_t;

static int32_t reentrant_callback(void* user, uintptr_t value, uintptr_t* out_value) {
    reentrant_state_t* state = user;
    state->reentrant_run_result = wasmos_wasm_coroutine_run(state->runtime);
    state->nested_child = wasmos_future_then(
        state->runtime, state->settled, &state->nested, increment, NULL, &state->nested_state);
    *out_value = value;
    return state->nested_child ? 0 : -1;
}

typedef struct {
    unsigned* runs;
} respawn_state_t;

static int32_t respawn_task(void* user, uintptr_t* out_value) {
    respawn_state_t* state = user;
    (*state->runs)++;
    *out_value = 0u;
    return WASMOS_WASM_TASK_COMPLETE;
}

static int test_reentrancy_respawn_and_pending_poll(void) {
    wasmos_wasm_runtime_t runtime = {0};
    wasmos_future_t source, settled;
    wasmos_promise_t source_promise, settled_promise;
    wasmos_future_continuation_t continuation = {0};
    reentrant_state_t state = {0};
    int32_t status = 123;
    uintptr_t value = 456u;

    wasmos_wasm_runtime_init(&runtime);
    wasmos_future_init(&source, &source_promise);
    wasmos_future_init(&settled, &settled_promise);
    state.runtime = &runtime;
    state.settled = &settled;

    /* poll() on a PENDING future reports nothing and leaves the outputs be. */
    if (wasmos_future_poll(&source, &status, &value) || status != 123 || value != 456u)
        return __LINE__;

    if (!wasmos_promise_resolve(&settled_promise, 9u) ||
        !wasmos_future_then(&runtime, &source, &continuation, reentrant_callback, NULL, &state) ||
        !wasmos_promise_resolve(&source_promise, 7u) || wasmos_wasm_coroutine_run(&runtime) != 0) {
        return __LINE__;
    }
    /* run() from inside a dispatched callback is refused, not recursed. */
    if (state.reentrant_run_result != -1 || !state.nested_child)
        return __LINE__;
    /* A continuation registered from inside a callback still settles. */
    if (!wasmos_future_poll(state.nested_child, NULL, &value) || value != 10u)
        return __LINE__;

    /* A DEAD coroutine record may be reused; async_start accepts NEW or DEAD. */
    wasmos_wasm_runtime_t respawn_runtime = {0};
    wasmos_wasm_coroutine_t coroutine = {0};
    unsigned runs = 0u;
    respawn_state_t respawn = {.runs = &runs};
    wasmos_wasm_runtime_init(&respawn_runtime);
    if (!wasmos_async_start(&respawn_runtime, &coroutine, respawn_task, &respawn) ||
        wasmos_async_start(&respawn_runtime, &coroutine, respawn_task, &respawn) ||
        wasmos_wasm_coroutine_run(&respawn_runtime) != 1 || runs != 1u ||
        coroutine.state != WASMOS_WASM_COROUTINE_DEAD ||
        !wasmos_async_start(&respawn_runtime, &coroutine, respawn_task, &respawn) ||
        wasmos_wasm_coroutine_run(&respawn_runtime) != 1 || runs != 2u) {
        return __LINE__;
    }
    return 0;
}

/* Race with N candidates that ALL settle, run once per winning position, which
 * keeps the implementation position-agnostic: test_race_and_all above exercises
 * only one ordering (the second of three winning).
 *
 * Scope: this does NOT distinguish the head/middle/tail branches of the
 * dispatch-queue removal. Removing only the head passes as well, because
 * continuation_cancel nulls the node's next regardless -- truncating the list
 * anyway -- and nulls its future, so a surviving stale entry dispatches as a
 * no-op.
 *
 * What IS pinned: the first to settle wins from any position, and every loser
 * ends up inactive, off its source future, and off the dispatch queue. */
#define RACE_MAX 4u
static int race_winner_case(size_t winner, size_t count) {
    wasmos_wasm_runtime_t runtime = {0};
    wasmos_future_t futures[RACE_MAX];
    wasmos_promise_t promises[RACE_MAX];
    wasmos_future_continuation_t continuations[RACE_MAX] = {0};
    wasmos_future_t* inputs[RACE_MAX];
    wasmos_future_group_t group = {0};
    wasmos_future_t* result;
    int32_t status = 0;
    uintptr_t value = 0;
    const uintptr_t expected = (uintptr_t)(100u + winner);

    wasmos_wasm_runtime_init(&runtime);
    for (size_t i = 0; i < count; ++i) {
        wasmos_future_init(&futures[i], &promises[i]);
        inputs[i] = &futures[i];
    }
    result = wasmos_future_race(&runtime, &group, inputs, count, continuations);
    if (!result)
        return __LINE__;

    /* Winner settles first, so it dispatches first and wins; the rest settle
     * before the drain and queue behind it, making them losers that were
     * already enqueued rather than merely pending. Losers settle in descending
     * index order so the abandon order (ascending) differs from queue order. */
    if (!wasmos_promise_resolve(&promises[winner], expected))
        return __LINE__;
    for (size_t i = count; i-- > 0;) {
        if (i == winner)
            continue;
        if (!wasmos_promise_resolve(&promises[i], (uintptr_t)(900u + i)))
            return __LINE__;
    }
    if (!runtime.continuation_head || wasmos_wasm_coroutine_run(&runtime) != 0)
        return __LINE__;
    if (!wasmos_future_poll(result, &status, &value) || status != 0 || value != expected ||
        !group.settled || group.active) {
        return __LINE__;
    }
    /* The losers were DISCARDED, not merely outvoted: exactly one group
     * callback ran. Without this a runtime that leaves them queued and lets
     * them run -- their resolve refused because the group already settled --
     * is indistinguishable from one that cancels them. */
    if (group.completed != 1u)
        return __LINE__;
    for (size_t i = 0; i < count; ++i) {
        if (continuations[i].active || futures[i].continuations != NULL)
            return __LINE__;
    }
    /* The losers were removed from the dispatch queue, not merely ignored. */
    if (runtime.continuation_head || runtime.continuation_tail)
        return __LINE__;
    if (wasmos_wasm_coroutine_run(&runtime) != 0 || !wasmos_future_poll(result, &status, &value) ||
        value != expected) {
        return __LINE__;
    }
    return 0;
}

static int race_reject_case(size_t loser, size_t count) {
    wasmos_wasm_runtime_t runtime = {0};
    wasmos_future_t futures[RACE_MAX];
    wasmos_promise_t promises[RACE_MAX];
    wasmos_future_continuation_t continuations[RACE_MAX] = {0};
    wasmos_future_t* inputs[RACE_MAX];
    wasmos_future_group_t group = {0};
    wasmos_future_t* result;
    int32_t status = 0;
    uintptr_t value = 0;
    const int32_t expected = -40 - (int32_t)loser;

    wasmos_wasm_runtime_init(&runtime);
    for (size_t i = 0; i < count; ++i) {
        wasmos_future_init(&futures[i], &promises[i]);
        inputs[i] = &futures[i];
    }
    result = wasmos_future_race(&runtime, &group, inputs, count, continuations);
    if (!result || !wasmos_promise_reject(&promises[loser], expected))
        return __LINE__;
    for (size_t i = count; i-- > 0;) {
        if (i == loser)
            continue;
        if (!wasmos_promise_resolve(&promises[i], (uintptr_t)(900u + i)))
            return __LINE__;
    }
    if (wasmos_wasm_coroutine_run(&runtime) != 0)
        return __LINE__;
    if (!wasmos_future_poll(result, &status, &value) || status != expected || !group.settled ||
        group.active) {
        return __LINE__;
    }
    if (group.completed != 1u)
        return __LINE__;
    for (size_t i = 0; i < count; ++i) {
        if (continuations[i].active || futures[i].continuations != NULL)
            return __LINE__;
    }
    if (runtime.continuation_head || runtime.continuation_tail)
        return __LINE__;
    return 0;
}

/* all() fails fast, so the rejecting source's position is the same question. */
static int all_reject_case(size_t rejecter, size_t count) {
    wasmos_wasm_runtime_t runtime = {0};
    wasmos_future_t futures[RACE_MAX];
    wasmos_promise_t promises[RACE_MAX];
    wasmos_future_continuation_t continuations[RACE_MAX] = {0};
    wasmos_future_t* inputs[RACE_MAX];
    uintptr_t values[RACE_MAX] = {0};
    wasmos_future_group_t group = {0};
    wasmos_future_t* result;
    int32_t status = 0;
    uintptr_t value = 0;
    const int32_t expected = -60 - (int32_t)rejecter;

    wasmos_wasm_runtime_init(&runtime);
    for (size_t i = 0; i < count; ++i) {
        wasmos_future_init(&futures[i], &promises[i]);
        inputs[i] = &futures[i];
    }
    result = wasmos_future_all(&runtime, &group, inputs, count, values, continuations);
    if (!result || !wasmos_promise_reject(&promises[rejecter], expected))
        return __LINE__;
    if (wasmos_wasm_coroutine_run(&runtime) != 0)
        return __LINE__;
    if (!wasmos_future_poll(result, &status, &value) || status != expected || !group.settled ||
        group.active) {
        return __LINE__;
    }
    if (group.completed != 1u)
        return __LINE__;
    for (size_t i = 0; i < count; ++i) {
        if (continuations[i].active)
            return __LINE__;
        if (i != rejecter && futures[i].continuations != NULL)
            return __LINE__;
    }
    /* Survivors settling afterwards are inert. */
    for (size_t i = 0; i < count; ++i) {
        if (i == rejecter)
            continue;
        if (!wasmos_promise_resolve(&promises[i], 999u))
            return __LINE__;
    }
    if (wasmos_wasm_coroutine_run(&runtime) != 0 || !wasmos_future_poll(result, &status, &value) ||
        status != expected) {
        return __LINE__;
    }
    return 0;
}

static int test_race_and_all_every_position(void) {
    int rc = 0;
    for (size_t winner = 0; winner < 3u; ++winner) {
        rc = race_winner_case(winner, 3u);
        if (rc != 0)
            return rc;
    }
    /* A fourth candidate, so more than two losers are abandoned at once. */
    rc = race_winner_case(1u, 4u);
    if (rc != 0)
        return rc;
    for (size_t loser = 0; loser < 3u; ++loser) {
        rc = race_reject_case(loser, 3u);
        if (rc != 0)
            return rc;
    }
    for (size_t rejecter = 0; rejecter < 3u; ++rejecter) {
        rc = all_reject_case(rejecter, 3u);
        if (rc != 0)
            return rc;
    }
    return 0;
}

/* Regression: #150 -- a race/all group record still collecting its sources is
 * refused as the record of a second group. Accepting it reset the record under
 * the first group's continuations, which then settled the second group's future
 * and counted against the second group's sources. */
static int test_group_refuses_an_active_record(void) {
    wasmos_wasm_runtime_t runtime = {0};
    wasmos_future_t first, second, third;
    wasmos_promise_t first_promise, second_promise, third_promise;
    wasmos_future_group_t group = {0};
    wasmos_future_continuation_t live[2] = {0};
    wasmos_future_continuation_t reused[1] = {0};
    wasmos_future_t* inputs[1] = {&third};
    wasmos_future_t* result;
    int32_t status = 0;
    uintptr_t value = 0;

    wasmos_wasm_runtime_init(&runtime);
    wasmos_future_init(&first, &first_promise);
    wasmos_future_init(&second, &second_promise);
    wasmos_future_init(&third, &third_promise);
    result = WASMOS_FUTURE_RACE(&runtime, &group, live, &first, &second);
    if (!result || !group.active)
        return __LINE__;
    if (wasmos_future_race(&runtime, &group, inputs, 1u, reused))
        return __LINE__;
    /* The refused call registered nothing and left the live group intact. */
    if (reused[0].active || third.continuations != NULL || group.count != 2u ||
        group.continuations != live || !live[0].active || !live[1].active)
        return __LINE__;
    if (!wasmos_promise_resolve(&second_promise, 22u) || wasmos_wasm_coroutine_run(&runtime) != 0 ||
        !wasmos_future_poll(result, &status, &value) || status != 0 || value != 22u ||
        group.active || first.continuations != NULL)
        return __LINE__;
    return 0;
}

/* Regression: #150 -- a group start that fails after linking some sources
 * unlinks them again, so a NULL return leaves nothing registered, an input
 * that had no runtime is left unbound, and the caller's continuation records
 * are free for reuse.
 *
 * Validation runs before any source is linked, so the failure it cannot foresee
 * is caller storage that linking itself rewrites: here the inputs array lives in
 * the child future of the first continuation record, which
 * wasmos_future_then() reinitializes, so the second input reads back as NULL
 * after the first source is linked. */
static int test_group_partial_registration_unlinks(void) {
    wasmos_wasm_runtime_t runtime = {0};
    wasmos_future_t first, second;
    wasmos_promise_t first_promise, second_promise;
    wasmos_future_group_t group = {0};
    wasmos_future_continuation_t continuations[2] = {0};
    wasmos_future_t** inputs = (wasmos_future_t**)(void*)&continuations[0].child;
    callback_state_t state = {0};
    int32_t status = 0;
    uintptr_t value = 0;

    _Static_assert(sizeof(continuations[0].child) >= 2u * sizeof(wasmos_future_t*),
                   "the aliased inputs array must fit the child future");
    wasmos_wasm_runtime_init(&runtime);
    wasmos_future_init(&first, &first_promise);
    wasmos_future_init(&second, &second_promise);
    inputs[0] = &first;
    inputs[1] = &second;
    if (wasmos_future_race(&runtime, &group, inputs, 2u, continuations))
        return __LINE__;
    if (group.active || continuations[0].active || continuations[1].active ||
        first.continuations != NULL || second.continuations != NULL || first.runtime != NULL ||
        second.runtime != NULL)
        return __LINE__;
    /* Settling the source dispatches nothing that belonged to the failed group,
     * and the record takes a fresh registration. */
    if (!wasmos_promise_resolve(&first_promise, 5u) || wasmos_wasm_coroutine_run(&runtime) != 0 ||
        runtime.continuation_head != NULL)
        return __LINE__;
    wasmos_future_t* child =
        wasmos_future_then(&runtime, &first, &continuations[0], increment, NULL, &state);
    if (!child || wasmos_wasm_coroutine_run(&runtime) != 0 || state.calls != 1u ||
        !wasmos_future_poll(child, &status, &value) || status != 0 || value != 6u)
        return __LINE__;
    return 0;
}

typedef struct {
    int32_t status;
    uintptr_t value;
} fixed_result_state_t;

static int32_t fixed_result_task(void* user, uintptr_t* out_value) {
    fixed_result_state_t* state = user;
    *out_value = state->value;
    return state->status;
}

/* Regression: #149 -- a task's completion future resolves with its output value
 * on WASMOS_WASM_TASK_COMPLETE and rejects with the task's negative status on
 * failure, so join() reports a failure as its status and leaves the result
 * untouched. A positive status other than WASMOS_WASM_TASK_YIELDED names no
 * failure and rejects with WASMOS_ERR_LIBSYS_BAD_FUTURE_STATUS; the completion
 * future never stays PENDING behind a DEAD task. */
static int test_task_completion_polarity(void) {
    wasmos_wasm_runtime_t runtime = {0};
    wasmos_wasm_coroutine_t ok = {0}, failed = {0}, positive = {0};
    wasmos_wasm_coroutine_t join_ok = {0}, join_failed = {0};
    fixed_result_state_t ok_state = {.status = WASMOS_WASM_TASK_COMPLETE, .value = 31u};
    fixed_result_state_t failed_state = {.status = -77, .value = 99u};
    fixed_result_state_t positive_state = {.status = 2, .value = 99u};
    joiner_state_t join_ok_state = {.target = &ok, .result = 1234};
    joiner_state_t join_failed_state = {.target = &failed, .result = 1234};
    int32_t status = 0;
    uintptr_t value = 0;

    wasmos_wasm_runtime_init(&runtime);
    if (!wasmos_async_start(&runtime, &join_ok, joiner_task, &join_ok_state) ||
        !wasmos_async_start(&runtime, &join_failed, joiner_task, &join_failed_state) ||
        !wasmos_async_start(&runtime, &ok, fixed_result_task, &ok_state) ||
        !wasmos_async_start(&runtime, &failed, fixed_result_task, &failed_state) ||
        !wasmos_async_start(&runtime, &positive, fixed_result_task, &positive_state) ||
        wasmos_wasm_coroutine_run(&runtime) < 0)
        return __LINE__;
    if (!wasmos_future_poll(&ok.completion, &status, &value) || status != 0 || value != 31u ||
        ok.completion.state != WASMOS_FUTURE_READY)
        return __LINE__;
    if (!wasmos_future_poll(&failed.completion, &status, &value) || status != -77 ||
        failed.completion.state != WASMOS_FUTURE_FAILED)
        return __LINE__;
    if (positive.state != WASMOS_WASM_COROUTINE_DEAD ||
        !wasmos_future_poll(&positive.completion, &status, &value) ||
        status != WASMOS_ERR_LIBSYS_BAD_FUTURE_STATUS)
        return __LINE__;
    if (join_ok_state.status != 0 || join_ok_state.result != 31 ||
        join_failed_state.status != -77 || join_failed_state.result != 1234)
        return __LINE__;
    return 0;
}

static int32_t positive_callback(void* user, uintptr_t value, uintptr_t* out_value) {
    (void)user;
    (void)value;
    *out_value = 0u;
    return 3;
}

static int32_t chain_to_nothing(void* user, uintptr_t value, uintptr_t* out_value) {
    (void)user;
    (void)value;
    *out_value = 0u;
    return WASMOS_FUTURE_CHAIN_NEXT;
}

static int32_t chain_to_user_future(void* user, uintptr_t value, uintptr_t* out_value) {
    (void)value;
    *out_value = (uintptr_t)user;
    return WASMOS_FUTURE_CHAIN_NEXT;
}

static int32_t chain_next_from_error(void* user, int32_t status, uintptr_t* out_value) {
    (void)status;
    *out_value = (uintptr_t)user;
    return WASMOS_FUTURE_CHAIN_NEXT;
}

/* Regression: #1123 -- only a then_flat() SUCCESS callback hands the child to a
 * next future. An error callback's WASMOS_FUTURE_CHAIN_NEXT is a positive
 * status like any other: the child rejects with
 * WASMOS_ERR_LIBSYS_BAD_FUTURE_STATUS and nothing registers on the value it
 * returned. */
static int test_then_flat_error_callback_does_not_chain(void) {
    wasmos_wasm_runtime_t runtime;
    wasmos_future_t source, decoy;
    wasmos_promise_t source_promise, decoy_promise;
    wasmos_future_continuation_t record = {0}, adopt = {0};
    wasmos_future_t* child;
    int32_t status = 0;

    wasmos_wasm_runtime_init(&runtime);
    wasmos_future_init(&source, &source_promise);
    wasmos_future_init(&decoy, &decoy_promise);
    child = wasmos_future_then_flat(
        &runtime, &source, &record, &adopt, NULL, chain_next_from_error, &decoy);
    if (!child || !wasmos_promise_reject(&source_promise, -5) ||
        wasmos_wasm_coroutine_run(&runtime) != 0)
        return __LINE__;
    if (!wasmos_future_poll(child, &status, NULL) ||
        status != WASMOS_ERR_LIBSYS_BAD_FUTURE_STATUS || adopt.active ||
        decoy.continuations != NULL)
        return __LINE__;
    return 0;
}

/* Regression: #664 -- a chain's child future rejects with a named code, never a
 * bare -1: WASMOS_ERR_LIBSYS_BAD_FUTURE_STATUS for a callback status that is
 * positive (and not a WASMOS_FUTURE_CHAIN_NEXT adoption), and
 * WASMOS_ERR_LIBSYS_CHAIN_NOT_ADOPTED for an adoption with no future or with a
 * future of another runtime. */
static int test_chain_rejections_are_named(void) {
    wasmos_wasm_runtime_t runtime = {0}, other = {0};
    wasmos_future_t source, foreign;
    wasmos_promise_t source_promise, foreign_promise;
    wasmos_future_continuation_t positive = {0}, empty = {0}, empty_adopt = {0};
    wasmos_future_continuation_t cross = {0}, cross_adopt = {0}, foreign_holder = {0};
    wasmos_future_t *positive_child, *empty_child, *cross_child;
    int32_t status = 0;
    uintptr_t value = 0;

    wasmos_wasm_runtime_init(&runtime);
    wasmos_wasm_runtime_init(&other);
    wasmos_future_init(&source, &source_promise);
    wasmos_future_init(&foreign, &foreign_promise);
    /* Binds `foreign` to the other runtime. */
    if (!wasmos_future_then(&other, &foreign, &foreign_holder, NULL, NULL, NULL))
        return __LINE__;
    positive_child =
        wasmos_future_then(&runtime, &source, &positive, positive_callback, NULL, NULL);
    empty_child = wasmos_future_then_flat(
        &runtime, &source, &empty, &empty_adopt, chain_to_nothing, NULL, NULL);
    cross_child = wasmos_future_then_flat(
        &runtime, &source, &cross, &cross_adopt, chain_to_user_future, NULL, &foreign);
    if (!positive_child || !empty_child || !cross_child ||
        !wasmos_promise_resolve(&source_promise, 1u) || wasmos_wasm_coroutine_run(&runtime) != 0)
        return __LINE__;
    if (!wasmos_future_poll(positive_child, &status, &value) ||
        status != WASMOS_ERR_LIBSYS_BAD_FUTURE_STATUS)
        return __LINE__;
    if (!wasmos_future_poll(empty_child, &status, &value) ||
        status != WASMOS_ERR_LIBSYS_CHAIN_NOT_ADOPTED)
        return __LINE__;
    if (!wasmos_future_poll(cross_child, &status, &value) ||
        status != WASMOS_ERR_LIBSYS_CHAIN_NOT_ADOPTED)
        return __LINE__;
    return 0;
}

/* race()/all() refuse every invalid call before registering anything: a NULL
 * runtime, group, inputs array or continuations array, a count of 0, all()
 * without a values array, a NULL input, an input pinned to another runtime, and
 * a continuation record that is already active. A refused call leaves every
 * input unregistered and unbound and the group record inactive. */
static int test_group_refuses_invalid_inputs(void) {
    wasmos_wasm_runtime_t runtime, other;
    wasmos_future_t first, second, foreign;
    wasmos_promise_t first_promise, second_promise, foreign_promise;
    wasmos_future_group_t group = {0};
    wasmos_future_continuation_t continuations[2] = {0};
    wasmos_future_continuation_t foreign_holder = {0}, busy = {0};
    uintptr_t values[2] = {0};
    wasmos_future_t* inputs[2] = {&first, &second};
    wasmos_future_t* with_null[2] = {&first, NULL};
    wasmos_future_t* with_foreign[2] = {&first, &foreign};
    wasmos_future_t* result;
    int32_t status = 0;
    uintptr_t value = 0;

    wasmos_wasm_runtime_init(&runtime);
    wasmos_wasm_runtime_init(&other);
    wasmos_future_init(&first, &first_promise);
    wasmos_future_init(&second, &second_promise);
    wasmos_future_init(&foreign, &foreign_promise);
    /* Binds `foreign` to the other runtime. */
    if (!wasmos_future_then(&other, &foreign, &foreign_holder, NULL, NULL, NULL))
        return __LINE__;
    if (wasmos_future_race(NULL, &group, inputs, 2u, continuations) ||
        wasmos_future_race(&runtime, NULL, inputs, 2u, continuations) ||
        wasmos_future_race(&runtime, &group, NULL, 2u, continuations) ||
        wasmos_future_race(&runtime, &group, inputs, 2u, NULL) ||
        wasmos_future_race(&runtime, &group, inputs, 0u, continuations) ||
        wasmos_future_all(&runtime, &group, inputs, 2u, NULL, continuations) ||
        wasmos_future_all(&runtime, &group, with_null, 2u, values, continuations) ||
        wasmos_future_race(&runtime, &group, with_foreign, 2u, continuations))
        return __LINE__;
    /* An active continuation record in the second slot. */
    if (!wasmos_future_then(&runtime, &second, &busy, NULL, NULL, NULL))
        return __LINE__;
    continuations[1] = busy;
    if (wasmos_future_race(&runtime, &group, inputs, 2u, continuations))
        return __LINE__;
    if (group.active || continuations[0].active || first.continuations != NULL ||
        first.runtime != NULL || foreign.runtime != &other)
        return __LINE__;
    /* The same storage registers once the call is valid. */
    continuations[1] = (wasmos_future_continuation_t){0};
    inputs[1] = &foreign;
    wasmos_future_init(&foreign, &foreign_promise);
    result = wasmos_future_all(&runtime, &group, inputs, 2u, values, continuations);
    if (!result || !wasmos_promise_resolve(&first_promise, 3u) ||
        !wasmos_promise_resolve(&foreign_promise, 4u) || wasmos_wasm_coroutine_run(&runtime) != 0 ||
        !wasmos_future_poll(result, &status, &value) || status != 0 || value != (uintptr_t)values ||
        values[0] != 3u || values[1] != 4u)
        return __LINE__;
    return 0;
}

typedef struct {
    int pc;
    wasmos_wasm_runtime_t inner;
    wasmos_wasm_coroutine_t inner_task;
    int inner_steps;
    int inner_run;
    wasmos_future_t* future;
    int first_await;
    int status;
    uintptr_t value;
} nested_run_state_t;

static int32_t nested_inner_task(void* user, uintptr_t* out_value) {
    int* steps = user;
    *out_value = 0u;
    return (*steps)++ == 0 ? WASMOS_WASM_TASK_YIELDED : WASMOS_WASM_TASK_COMPLETE;
}

/* Runs a second runtime to completion from inside a task of the first, then
 * awaits an unbound future: the await parks this task on the outer runtime. */
static int32_t nested_outer_task(void* user, uintptr_t* out_value) {
    nested_run_state_t* state = user;
    if (state->pc == 0) {
        state->pc = 1;
        wasmos_wasm_runtime_init(&state->inner);
        if (!wasmos_async_start(
                &state->inner, &state->inner_task, nested_inner_task, &state->inner_steps))
            return -1;
        state->inner_run = wasmos_wasm_coroutine_run(&state->inner);
        state->first_await = wasmos_future_await(state->future, &state->value);
        if (state->first_await == WASMOS_WASM_AWAIT_PENDING)
            return WASMOS_WASM_TASK_YIELDED;
        return -2;
    }
    state->status = wasmos_future_await(state->future, &state->value);
    *out_value = state->value;
    return state->status;
}

/* Regression: #1124 -- a run loop started inside a task restores the outer
 * runtime when it returns, so the task can still await a future the outer
 * runtime has not seen yet. */
static int test_nested_run_restores_the_outer_runtime(void) {
    wasmos_wasm_runtime_t runtime;
    wasmos_wasm_coroutine_t outer = {0};
    wasmos_future_t future;
    wasmos_promise_t promise;
    nested_run_state_t state = {.future = &future};

    wasmos_wasm_runtime_init(&runtime);
    wasmos_future_init(&future, &promise);
    if (!wasmos_async_start(&runtime, &outer, nested_outer_task, &state) ||
        wasmos_wasm_coroutine_run(&runtime) != 1)
        return __LINE__;
    if (state.inner_run != 2 || state.inner_task.state != WASMOS_WASM_COROUTINE_DEAD ||
        state.first_await != WASMOS_WASM_AWAIT_PENDING || future.runtime != &runtime ||
        outer.state != WASMOS_WASM_COROUTINE_WAITING)
        return __LINE__;
    if (!wasmos_promise_resolve(&promise, 19u) || wasmos_wasm_coroutine_run(&runtime) != 1 ||
        outer.state != WASMOS_WASM_COROUTINE_DEAD || state.status != 0 || state.value != 19u)
        return __LINE__;
    return 0;
}

/* Randomized order: a case that leaks state must not be able to make its
 * neighbour pass. The seed is printed before the first case runs and repeated
 * on failure; WASMOS_TEST_SEED replays that order. See test_shuffle.h. */
static const wasmos_test_case_t k_cases[] = {
    WASMOS_TEST_CASE(test_group_refuses_invalid_inputs),
    WASMOS_TEST_CASE(test_nested_run_restores_the_outer_runtime),
    WASMOS_TEST_CASE(test_group_refuses_an_active_record),
    WASMOS_TEST_CASE(test_group_partial_registration_unlinks),
    WASMOS_TEST_CASE(test_task_completion_polarity),
    WASMOS_TEST_CASE(test_chain_rejections_are_named),
    WASMOS_TEST_CASE(test_then_flat_error_callback_does_not_chain),
    WASMOS_TEST_CASE(test_yield_await_and_join),
    WASMOS_TEST_CASE(test_future_chains_and_deferred_callbacks),
    WASMOS_TEST_CASE(test_race_and_all),
    WASMOS_TEST_CASE(test_contracts),
    WASMOS_TEST_CASE(test_ipc_future),
    WASMOS_TEST_CASE(test_a_servers_hangup_rejects_its_future),
    WASMOS_TEST_CASE(test_a_hangup_rejects_only_its_servers_futures),
    WASMOS_TEST_CASE(test_a_send_awaits_its_destination),
    WASMOS_TEST_CASE(test_a_non_negative_rejection_is_named),
    WASMOS_TEST_CASE(test_exported_loop_calls),
    WASMOS_TEST_CASE(test_fs_request_future),
    WASMOS_TEST_CASE(test_fs_request_rejects_with_the_reply_code),
    WASMOS_TEST_CASE(test_fs_request_retries_client_inflight),
    WASMOS_TEST_CASE(test_fs_request_client_inflight_that_never_clears),
    WASMOS_TEST_CASE(test_fs_request_full_queue_rejects_at_once),
    WASMOS_TEST_CASE(test_fs_request_to_an_ended_fs_manager_is_peer_gone),
    WASMOS_TEST_CASE(test_fs_request_inflight_resend_failures_are_named),
    WASMOS_TEST_CASE(test_fs_operation_finish_reports_a_rejection),
    WASMOS_TEST_CASE(test_ipc_future_resent_without_a_send_rejects),
    WASMOS_TEST_CASE(test_multiple_waiters),
    WASMOS_TEST_CASE(test_multiple_joiners),
    WASMOS_TEST_CASE(test_scheduler_stress),
    WASMOS_TEST_CASE(test_reentrancy_respawn_and_pending_poll),
    WASMOS_TEST_CASE(test_race_and_all_every_position),
};

int main(void) {
    return wasmos_test_run_all(k_cases, (int)(sizeof(k_cases) / sizeof(k_cases[0])));
}
