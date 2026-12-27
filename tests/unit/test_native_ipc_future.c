/* Runtime-behaviour tests for the native IPC-to-future adapter.
 *
 * Native services do not make host calls; they are handed a wasmos_driver_api_t
 * function table by the kernel loader. That table is the only thing stubbed
 * here: the adapter, the event loop, the service bootstrap and the stackful
 * coroutine runtime are the real sources (ipc_future_native.c,
 * libsys_native.c, service_runtime_native.c, coroutines_native.c and
 * coroutines_core.c plus the host's
 * context-switch assembly), compiled for the build host.
 *
 * A case fills in only the api slots its path touches, so an adapter that
 * started calling a further slot would trap on a NULL rather than pass.
 *
 * MODELLING NOTE (blocking). Two kernel facilities that would suspend the
 * caller are flattened. api->ipc_recv never waits -- it reports "empty"
 * immediately, which is the same code a non-blocking receive gives, so the
 * event loop's drain path is unchanged. api->sched_yield, really
 * process_yield(PROCESS_RUN_IDLE), only counts calls: nothing else can run on
 * the host, so all forward progress in the service-run loop has to come from
 * the root coroutine itself, and the yield COUNT is what pins the loop's shape.
 */
#include <stdint.h>
#include <string.h>

#include "test_shuffle.h"

#include "wasmos/libsys_native.h"

/* The scripted transport. sent_message keeps only the LAST message given to
 * fake_ipc_send -- which is how a case learns the request id the loop minted --
 * and queued_reply plus reply_queued are one pending reply the next receive
 * hands over. reset_transport() clears these four; service_steps and
 * service_yields belong to the service-runtime case and are cleared there. */
static nd_ipc_message_t sent_message;
static nd_ipc_message_t queued_reply;
static int32_t send_status;
static uint8_t reply_queued;
/* Sends made since reset_transport(). */
static uint32_t send_count;
/* Set by a case that must not wait: an empty endpoint then reports a transport
 * error instead of "empty", so a caller that would park returns. */
static uint8_t empty_is_error;
static uint32_t service_steps;
static uint32_t service_yields;

/* Records the outgoing message and reports send_status. The context id and
 * endpoint are ignored, so no ownership or delivery rule is modelled and
 * nothing is queued for anyone. The real nd_ipc_send returns 0 or a negative
 * IPC code, and send_status is returned verbatim. */
static int fake_ipc_send(uint32_t sender_context_id, uint32_t endpoint,
                         const nd_ipc_message_t* message) {
    (void)sender_context_id;
    (void)endpoint;
    sent_message = *message;
    send_count++;
    return send_status;
}

/* driver_api ipc_recv convention: 0 delivered a message, 1 means the endpoint is
 * empty, and any other value is an error the poll loop reports as -1. A scripted
 * message that names no source comes from the endpoint the last request went
 * to, as a real reply does (a loop resolves an intent only from there). */
static int fake_ipc_recv(uint32_t receiver_context_id, uint32_t endpoint,
                         nd_ipc_message_t* out_message) {
    (void)receiver_context_id;
    (void)endpoint;
    if (!reply_queued) {
        return empty_is_error ? -5 : 1;
    }
    *out_message = queued_reply;
    if (out_message->source == 0u) {
        out_message->source = sent_message.destination;
    }
    reply_queued = 0u;
    return 0;
}

/* The awaits the bridge registered (api->ipc_peer_await): the last caller,
 * waiter and awaited endpoint, how many, the sends made before the last one,
 * and what the next one answers (0, or WASMOS_NOENT for an endpoint with no
 * owner). reset_transport() clears them. */
static uint32_t await_caller;
static uint32_t await_waiter;
static uint32_t await_awaited;
static uint32_t await_count;
static uint32_t await_sends_before;
static int await_status;

static int fake_peer_await(uint32_t caller_context_id, uint32_t waiter, uint32_t awaited) {
    await_caller = caller_context_id;
    await_waiter = waiter;
    await_awaited = awaited;
    await_sends_before = send_count;
    await_count++;
    return await_status;
}

/* A fixed caller context. The loop reads it once per send and once per poll and
 * passes it to the transport; both stubs ignore it, so context checks are not
 * modelled at all here. */
static uint32_t fake_current_pid(void) {
    return 9u;
}

/* Counts only -- see the MODELLING NOTE in the file header. */
static void fake_sched_yield(void) {
    service_yields++;
}

/* Stands in for a service's main coroutine: checks that it is handed the api,
 * the runtime and its own user pointer, records a step either side of one
 * suspension, and returns 37 so the case can prove service_run reports the
 * root's return value rather than a status of its own. */
static int32_t service_main(wasmos_driver_api_t* api, wasmos_native_coroutine_runtime_t* runtime,
                            void* user) {
    if (api == NULL || runtime == NULL || user != (void*)(uintptr_t)0x1234u) {
        return -1;
    }
    service_steps++;
    wasmos_native_coroutine_yield();
    service_steps++;
    return 37;
}

/* A reply classifier: the adapter resolves the future when this returns 0 and
 * rejects it otherwise, carrying a negative status through unchanged and any
 * positive one as WASMOS_ERR_LIBSYS_BAD_FUTURE_STATUS. Reading the status straight out of
 * arg0 lets a case script either outcome from the reply it queues. */
static int32_t reject_from_arg0(void* user, const nd_ipc_message_t* reply) {
    (void)user;
    return (int32_t)reply->arg0;
}

/* Clears the scripted transport between cases: no recorded send, no queued
 * reply, and sends succeeding again. It does not touch the event loop or the
 * futures, which each case declares on its own stack. */
static void reset_transport(void) {
    sent_message = (nd_ipc_message_t){0};
    queued_reply = (nd_ipc_message_t){0};
    send_status = 0;
    reply_queued = 0u;
    await_caller = await_waiter = await_awaited = 0u;
    await_count = await_sends_before = send_count = 0u;
    await_status = 0;
}

static int test_resolve_and_copy_reply(void) {
    wasmos_driver_api_t api = {0};
    wasmos_sys_native_event_loop_t loop;
    wasmos_sys_native_ipc_future_t operation;
    wasmos_future_t* future;
    uint32_t request_id = 0u;
    int32_t status = -1;
    uintptr_t value = 0u;

    reset_transport();
    api.ipc_send = fake_ipc_send;
    api.ipc_recv = fake_ipc_recv;
    api.ipc_peer_await = fake_peer_await;
    api.sched_current_pid = fake_current_pid;
    wasmos_sys_native_event_loop_init(&loop, &api, 55u, 700u);
    wasmos_sys_native_ipc_future_init(&operation, NULL, NULL);
    future = wasmos_sys_native_ipc_future_send(
        &loop, &operation, 44u, 55u, 0x123u, 1u, 2u, 3u, 4u, &request_id);
    if (future != &operation.future || request_id != 700u || !operation.active ||
        sent_message.type != 0x123u || sent_message.source != 55u ||
        sent_message.destination != 44u || sent_message.request_id != request_id ||
        wasmos_future_poll(future, &status, &value)) {
        return __LINE__;
    }
    queued_reply = (nd_ipc_message_t){
        .type = 0x280u, .source = 44u, .destination = 55u, .request_id = request_id, .arg0 = 77u};
    reply_queued = 1u;
    if (wasmos_sys_native_event_loop_poll(&loop, 1u) != 1 || operation.active ||
        !wasmos_future_poll(future, &status, &value) || status != 0 ||
        value != (uintptr_t)&operation.reply || operation.reply.arg0 != 77u ||
        operation.reply.request_id != request_id) {
        return __LINE__;
    }
    return 0;
}

static int test_reject_send_failure_and_cancel(void) {
    wasmos_driver_api_t api = {0};
    wasmos_sys_native_event_loop_t loop;
    wasmos_sys_native_ipc_future_t rejected;
    wasmos_sys_native_ipc_future_t failed_send;
    wasmos_sys_native_ipc_future_t cancelled;
    wasmos_future_t* future;
    int32_t status = 0;
    uintptr_t value = 1u;

    reset_transport();
    api.ipc_send = fake_ipc_send;
    api.ipc_recv = fake_ipc_recv;
    api.ipc_peer_await = fake_peer_await;
    api.sched_current_pid = fake_current_pid;
    wasmos_sys_native_event_loop_init(&loop, &api, 55u, 800u);

    wasmos_sys_native_ipc_future_init(&rejected, reject_from_arg0, NULL);
    future =
        wasmos_sys_native_ipc_future_send(&loop, &rejected, 44u, 55u, 1u, 0u, 0u, 0u, 0u, NULL);
    queued_reply = (nd_ipc_message_t){.request_id = sent_message.request_id, .arg0 = (uint32_t)-29};
    reply_queued = 1u;
    if (!future || wasmos_sys_native_event_loop_poll(&loop, 1u) != 1 ||
        !wasmos_future_poll(future, &status, &value) || status != -29 || value != 0u) {
        return __LINE__;
    }

    /* Regression: #658: a refused send rejects with the send's own status. */
    send_status = WASMOS_FULL;
    wasmos_sys_native_ipc_future_init(&failed_send, NULL, NULL);
    future =
        wasmos_sys_native_ipc_future_send(&loop, &failed_send, 44u, 55u, 1u, 0u, 0u, 0u, 0u, NULL);
    if (future != &failed_send.future || failed_send.active ||
        !wasmos_future_poll(future, &status, &value) || status != WASMOS_FULL || value != 0u) {
        return __LINE__;
    }

    send_status = 0;
    wasmos_sys_native_ipc_future_init(&cancelled, NULL, NULL);
    future =
        wasmos_sys_native_ipc_future_send(&loop, &cancelled, 44u, 55u, 1u, 0u, 0u, 0u, 0u, NULL);
    if (!future || !cancelled.active) {
        return __LINE__;
    }
    wasmos_sys_native_ipc_future_cancel(&cancelled, -61);
    if (cancelled.active || !wasmos_future_poll(future, &status, &value) || status != -61 ||
        value != 0u) {
        return __LINE__;
    }
    queued_reply = (nd_ipc_message_t){.request_id = sent_message.request_id, .arg0 = 99u};
    reply_queued = 1u;
    if (wasmos_sys_native_event_loop_poll(&loop, 1u) != 1 ||
        !wasmos_future_poll(future, &status, &value) || status != -61 || value != 0u) {
        return __LINE__;
    }
    return 0;
}

/* A reply-status callback that sends the request again on the same record
 * answers WASMOS_SYS_NATIVE_IPC_FUTURE_RESENT: that reply settles nothing and
 * the future waits for the next one (doc 32 §51; the WASM bridge's
 * WASMOS_SYS_IPC_FUTURE_RESENT). RESENT with nothing sent rejects, as nothing
 * would settle the future otherwise. */
typedef struct {
    wasmos_sys_native_event_loop_t* loop;
    wasmos_sys_native_ipc_future_t* operation;
    uint32_t resends_left;
} resend_state_t;

static int32_t resend_once(void* user, const nd_ipc_message_t* reply) {
    resend_state_t* state = (resend_state_t*)user;
    if (reply->arg0 != 0u) {
        return WASMOS_SYS_NATIVE_IPC_FUTURE_RESENT;
    }
    if (state->resends_left == 0u) {
        return 0;
    }
    state->resends_left--;
    if (!wasmos_sys_native_ipc_future_send(
            state->loop, state->operation, 44u, 55u, 0x124u, 0u, 0u, 0u, 0u, NULL)) {
        return WASMOS_ERR_LIBSYS_BAD_ARGS;
    }
    return WASMOS_SYS_NATIVE_IPC_FUTURE_RESENT;
}

static int test_a_resent_request_keeps_the_future_waiting(void) {
    wasmos_driver_api_t api = {0};
    wasmos_sys_native_event_loop_t loop;
    wasmos_sys_native_ipc_future_t operation;
    wasmos_sys_native_ipc_future_t unsent;
    resend_state_t state;
    resend_state_t unsent_state;
    wasmos_future_t* future;
    uint32_t first_id = 0u;
    int32_t status = 0;
    uintptr_t value = 0u;

    reset_transport();
    api.ipc_send = fake_ipc_send;
    api.ipc_recv = fake_ipc_recv;
    api.ipc_peer_await = fake_peer_await;
    api.sched_current_pid = fake_current_pid;
    wasmos_sys_native_event_loop_init(&loop, &api, 55u, 870u);
    state = (resend_state_t){&loop, &operation, 1u};
    wasmos_sys_native_ipc_future_init(&operation, resend_once, &state);
    future = wasmos_sys_native_ipc_future_send(
        &loop, &operation, 44u, 55u, 0x123u, 0u, 0u, 0u, 0u, &first_id);
    queued_reply = (nd_ipc_message_t){.request_id = first_id};
    reply_queued = 1u;
    if (!future || wasmos_sys_native_event_loop_poll(&loop, 1u) != 1 || send_count != 2u ||
        sent_message.type != 0x124u || sent_message.request_id == first_id || !operation.active ||
        wasmos_future_poll(future, &status, &value)) {
        return __LINE__;
    }
    queued_reply = (nd_ipc_message_t){.request_id = sent_message.request_id, .arg1 = 9u};
    reply_queued = 1u;
    if (wasmos_sys_native_event_loop_poll(&loop, 1u) != 1 || operation.active ||
        !wasmos_future_poll(future, &status, &value) || status != 0 ||
        value != (uintptr_t)&operation.reply || operation.reply.arg1 != 9u) {
        return __LINE__;
    }

    unsent_state = (resend_state_t){&loop, &unsent, 0u};
    wasmos_sys_native_ipc_future_init(&unsent, resend_once, &unsent_state);
    future = wasmos_sys_native_ipc_future_send(&loop, &unsent, 44u, 55u, 1u, 0u, 0u, 0u, 0u, NULL);
    queued_reply = (nd_ipc_message_t){.request_id = sent_message.request_id, .arg0 = 1u};
    reply_queued = 1u;
    if (!future || wasmos_sys_native_event_loop_poll(&loop, 1u) != 1 ||
        !wasmos_future_poll(future, &status, &value) ||
        status != WASMOS_ERR_LIBSYS_BAD_FUTURE_STATUS) {
        return __LINE__;
    }
    return 0;
}

/* Regression: #658. A non-negative status names no failure, so a reply-status
 * callback returning one, or a cancel given one, rejects the future with
 * WASMOS_ERR_LIBSYS_BAD_FUTURE_STATUS rather than a bare -1. */
static int test_a_non_negative_rejection_is_named(void) {
    wasmos_driver_api_t api = {0};
    wasmos_sys_native_event_loop_t loop;
    wasmos_sys_native_ipc_future_t positive;
    wasmos_sys_native_ipc_future_t cancelled;
    wasmos_future_t* future;
    int32_t status = 0;
    uintptr_t value = 1u;

    reset_transport();
    api.ipc_send = fake_ipc_send;
    api.ipc_recv = fake_ipc_recv;
    api.ipc_peer_await = fake_peer_await;
    api.sched_current_pid = fake_current_pid;
    wasmos_sys_native_event_loop_init(&loop, &api, 55u, 850u);
    wasmos_sys_native_ipc_future_init(&positive, reject_from_arg0, NULL);
    future =
        wasmos_sys_native_ipc_future_send(&loop, &positive, 44u, 55u, 1u, 0u, 0u, 0u, 0u, NULL);
    queued_reply = (nd_ipc_message_t){.request_id = sent_message.request_id, .arg0 = 5u};
    reply_queued = 1u;
    if (!future || wasmos_sys_native_event_loop_poll(&loop, 1u) != 1 ||
        !wasmos_future_poll(future, &status, &value) ||
        status != WASMOS_ERR_LIBSYS_BAD_FUTURE_STATUS) {
        return __LINE__;
    }
    wasmos_sys_native_ipc_future_init(&cancelled, NULL, NULL);
    future =
        wasmos_sys_native_ipc_future_send(&loop, &cancelled, 44u, 55u, 1u, 0u, 0u, 0u, 0u, NULL);
    wasmos_sys_native_ipc_future_cancel(&cancelled, 0);
    if (!future || !wasmos_future_poll(future, &status, &value) ||
        status != WASMOS_ERR_LIBSYS_BAD_FUTURE_STATUS) {
        return __LINE__;
    }
    return 0;
}

static void on_any(void* user, const nd_ipc_message_t* msg) {
    (void)user;
    (void)msg;
}

/* Regression: #658. The native event loop names each of its refusals and
 * passes a send's transport status on, as the WASM loop does. */
static int test_native_loop_refusals_are_named(void) {
    wasmos_driver_api_t api = {0};
    wasmos_sys_native_event_loop_t loop;
    uint32_t rid = 0u;

    reset_transport();
    api.ipc_send = fake_ipc_send;
    api.ipc_recv = fake_ipc_recv;
    api.sched_current_pid = fake_current_pid;
    wasmos_sys_native_event_loop_init(&loop, &api, 55u, 1u);
    if (wasmos_sys_native_intent_send(NULL, 44u, 55u, 1u, 0u, 0u, 0u, 0u, on_any, NULL, &rid) !=
            WASMOS_ERR_LIBSYS_BAD_ARGS ||
        wasmos_sys_native_intent_send(&loop, 44u, 55u, 1u, 0u, 0u, 0u, 0u, NULL, NULL, &rid) !=
            WASMOS_ERR_LIBSYS_BAD_ARGS ||
        wasmos_sys_native_intent_send_with_request_id(
            &loop, 44u, 55u, 0u, 1u, 0u, 0u, 0u, 0u, on_any, NULL) != WASMOS_ERR_LIBSYS_BAD_ARGS ||
        wasmos_sys_native_event_register(&loop, 1u, NULL, NULL) != WASMOS_ERR_LIBSYS_BAD_ARGS ||
        wasmos_sys_native_event_set_default(&loop, NULL, NULL) != WASMOS_ERR_LIBSYS_BAD_ARGS ||
        wasmos_sys_native_event_loop_poll(NULL, 1u) != WASMOS_ERR_LIBSYS_BAD_ARGS) {
        return __LINE__;
    }
    send_status = WASMOS_FULL;
    if (wasmos_sys_native_intent_send(&loop, 44u, 55u, 1u, 0u, 0u, 0u, 0u, on_any, NULL, &rid) !=
        WASMOS_FULL) {
        return __LINE__;
    }
    send_status = 0;
    if (wasmos_sys_native_intent_send_with_request_id(
            &loop, 44u, 55u, 500u, 1u, 0u, 0u, 0u, 0u, on_any, NULL) != 0 ||
        wasmos_sys_native_intent_send_with_request_id(
            &loop, 44u, 55u, 500u, 1u, 0u, 0u, 0u, 0u, on_any, NULL) !=
            WASMOS_ERR_LIBSYS_DUPLICATE_REQUEST_ID) {
        return __LINE__;
    }
    for (uint32_t i = 1u; i < WASMOS_SYS_NATIVE_INTENT_MAX; ++i) {
        if (wasmos_sys_native_intent_send(
                &loop, 44u, 55u, 1u, 0u, 0u, 0u, 0u, on_any, NULL, &rid) != 0) {
            return __LINE__;
        }
    }
    if (wasmos_sys_native_intent_send(&loop, 44u, 55u, 1u, 0u, 0u, 0u, 0u, on_any, NULL, &rid) !=
            WASMOS_ERR_LIBSYS_INTENT_TABLE_FULL ||
        wasmos_sys_native_intent_send_with_request_id(
            &loop, 44u, 55u, 501u, 1u, 0u, 0u, 0u, 0u, on_any, NULL) !=
            WASMOS_ERR_LIBSYS_INTENT_TABLE_FULL) {
        return __LINE__;
    }
    for (uint32_t t = 0u; t < WASMOS_SYS_NATIVE_HANDLER_MAX; ++t) {
        if (wasmos_sys_native_event_register(&loop, 0x600u + t, on_any, NULL) != 0) {
            return __LINE__;
        }
    }
    if (wasmos_sys_native_event_register(&loop, 0x700u, on_any, NULL) !=
        WASMOS_ERR_LIBSYS_HANDLER_TABLE_FULL) {
        return __LINE__;
    }
    /* A failing receive is passed over like an empty queue, as the WASM loop
     * passes it over: the poll dispatched nothing. */
    empty_is_error = 1u;
    int32_t rc = wasmos_sys_native_event_loop_poll(&loop, 1u);
    empty_is_error = 0u;
    return rc == 0 ? 0 : __LINE__;
}

/* Regression: #658. The native blocking helpers name their own refusals and
 * pass the transport's status on. */
static int test_native_blocking_helpers_name_their_failure(void) {
    wasmos_driver_api_t api = {0};
    nd_ipc_message_t reply;
    int32_t rc;

    reset_transport();
    if (wasmos_sys_ipc_recv_matching_native(NULL, 50u, 7u, &reply) != WASMOS_ERR_LIBSYS_BAD_ARGS ||
        wasmos_sys_ipc_send_retry_native(NULL, 40u, 50u, 1u, 7u, 0u, 0u, 0u, 0u, 1u) !=
            WASMOS_ERR_LIBSYS_BAD_ARGS ||
        wasmos_sys_ipc_call_native(NULL, 50u, 40u, 7u, 1u, 0u, 0u, 0u, 0u, &reply) !=
            WASMOS_ERR_LIBSYS_BAD_ARGS) {
        return __LINE__;
    }
    api.ipc_send = fake_ipc_send;
    api.ipc_recv = fake_ipc_recv;
    api.sched_current_pid = fake_current_pid;
    api.sched_yield = fake_sched_yield;
    empty_is_error = 1u;
    rc = wasmos_sys_ipc_recv_matching_native(&api, 50u, 7u, &reply);
    if (rc != -5) {
        return __LINE__; /* the receive's own status */
    }
    rc = wasmos_sys_ipc_call_native(&api, 50u, 40u, 7u, 1u, 0u, 0u, 0u, 0u, &reply);
    if (rc != -5) {
        return __LINE__;
    }
    send_status = WASMOS_DENIED;
    rc = wasmos_sys_ipc_call_native(&api, 50u, 40u, 7u, 1u, 0u, 0u, 0u, 0u, &reply);
    if (rc != WASMOS_DENIED) {
        return __LINE__; /* the send's own status */
    }
    send_status = WASMOS_FULL;
    if (wasmos_sys_ipc_send_retry_native(&api, 40u, 50u, 1u, 7u, 0u, 0u, 0u, 0u, 3u) !=
        WASMOS_FULL) {
        return __LINE__;
    }
    send_status = 0;
    rc = wasmos_sys_svc_lookup_retry_native(&api, 20u, 50u, (const uint8_t*)"absent", 6u, 60u, 2u);
    empty_is_error = 0u;
    if (rc != WASMOS_ERR_LIBSYS_NOT_REGISTERED) {
        return __LINE__;
    }
    queued_reply =
        (nd_ipc_message_t){.type = SVC_IPC_LOOKUP_RESP, .request_id = 70u, .arg0 = 0xFFFFFFFFu};
    reply_queued = 1u;
    if (wasmos_sys_svc_lookup_native(&api, 20u, 50u, (const uint8_t*)"absent", 6u, 70u) !=
        WASMOS_ERR_LIBSYS_NOT_REGISTERED) {
        return __LINE__; /* the PM's unknown-name answer */
    }
    queued_reply = (nd_ipc_message_t){.type = 0x777u, .request_id = 71u};
    reply_queued = 1u;
    if (wasmos_sys_svc_lookup_native(&api, 20u, 50u, (const uint8_t*)"other", 5u, 71u) !=
        WASMOS_ERR_LIBSYS_UNEXPECTED_REPLY) {
        return __LINE__; /* a reply of another type */
    }
    return 0;
}

static int test_service_root_runtime(void) {
    wasmos_driver_api_t api = {0};
    wasmos_sys_native_service_t service;
    uint8_t root_stack[4096] __attribute__((aligned(16)));

    service_steps = 0u;
    service_yields = 0u;
    api.sched_yield = fake_sched_yield;
    /* One coroutine yield costs exactly one api->sched_yield: the run loop
     * resumes the root, finds it still alive, and only then yields the host
     * thread. The root's return value is what service_run reports. */
    wasmos_sys_native_service_init(&service, root_stack, sizeof(root_stack));
    if (wasmos_sys_native_service_run(&service, &api, service_main, (void*)(uintptr_t)0x1234u) !=
            37 ||
        service_steps != 2u || service_yields != 1u ||
        service.root.state != WASMOS_NATIVE_COROUTINE_DEAD) {
        return __LINE__;
    }
    return 0;
}

/* A liveness probe is answered by the loop: HEALTH_RESP to the prober, from the
 * loop's endpoint, with the probe's request id -- and it does not settle the
 * pending future whose request id it carries. */
static int test_a_health_probe_is_answered_by_the_loop(void) {
    wasmos_driver_api_t api = {0};
    wasmos_sys_native_event_loop_t loop;
    wasmos_sys_native_ipc_future_t operation;
    wasmos_future_t* future;
    uint32_t request_id = 0u;
    int32_t status = -1;
    uintptr_t value = 0u;

    reset_transport();
    api.ipc_send = fake_ipc_send;
    api.ipc_recv = fake_ipc_recv;
    api.ipc_peer_await = fake_peer_await;
    api.sched_current_pid = fake_current_pid;
    wasmos_sys_native_event_loop_init(&loop, &api, 55u, 900u);
    wasmos_sys_native_ipc_future_init(&operation, NULL, NULL);
    future = wasmos_sys_native_ipc_future_send(
        &loop, &operation, 44u, 55u, 0x123u, 0u, 0u, 0u, 0u, &request_id);
    if (!future) {
        return __LINE__;
    }
    queued_reply = (nd_ipc_message_t){
        .type = WASMOS_IPC_HEALTH_REQ, .source = 66u, .destination = 55u, .request_id = request_id};
    reply_queued = 1u;
    if (wasmos_sys_native_event_loop_poll(&loop, 1u) != 1 ||
        sent_message.type != WASMOS_IPC_HEALTH_RESP || sent_message.destination != 66u ||
        sent_message.source != 55u || sent_message.request_id != request_id) {
        return __LINE__;
    }
    if (!operation.active || wasmos_future_poll(future, &status, &value)) {
        return __LINE__;
    }
    return 0;
}

/* Regression: 2026-11-20-ipc-call-ignores-peer-hangup -- the native mirror of
 * the libc call matched replies on the request id alone, so the server's
 * WASMOS_IPC_HANGUP (request id 0) was dropped and the caller waited on for a
 * reply that could no longer come. */
static int test_a_call_whose_server_hangs_up_ends(void) {
    wasmos_driver_api_t api = {0};
    nd_ipc_message_t reply;
    api.ipc_send = fake_ipc_send;
    api.ipc_recv = fake_ipc_recv;
    api.sched_current_pid = fake_current_pid;
    api.sched_yield = fake_sched_yield;
    send_status = 0;
    memset(&queued_reply, 0, sizeof(queued_reply));
    queued_reply.type = WASMOS_IPC_HANGUP;
    queued_reply.arg0 = 40u;
    reply_queued = 1u;
    empty_is_error = 1u;
    int32_t rc = wasmos_sys_ipc_call_native(&api, 50u, 40u, 7u, 0x100u, 0, 0, 0, 0, &reply);
    empty_is_error = 0u;
    reply_queued = 0u;
    return rc == WASMOS_PEER_GONE ? 0 : __LINE__;
}

static uint32_t g_native_hangups;
static uint32_t g_native_hangup_arg0;
static void on_native_hangup(void* user, const nd_ipc_message_t* msg) {
    (void)user;
    g_native_hangups++;
    g_native_hangup_arg0 = msg->arg0;
}

/* Regression: #798 -- the native IPC-future bridge followed no server: a
 * server that ended with a request outstanding left that request's future
 * pending forever. Its hangup rejects the futures addressed to it with
 * WASMOS_PEER_GONE, leaves another server's future pending, and still reaches
 * the owner's HANGUP handler (#155). */
static int test_a_servers_hangup_rejects_its_future(void) {
    wasmos_driver_api_t api = {0};
    wasmos_sys_native_event_loop_t loop;
    wasmos_sys_native_ipc_future_t first;
    wasmos_sys_native_ipc_future_t second;
    wasmos_future_t* first_future;
    wasmos_future_t* second_future;
    int32_t status = 0;
    uintptr_t value = 0u;

    reset_transport();
    g_native_hangups = 0u;
    api.ipc_send = fake_ipc_send;
    api.ipc_recv = fake_ipc_recv;
    api.sched_current_pid = fake_current_pid;
    api.ipc_peer_await = fake_peer_await;
    wasmos_sys_native_event_loop_init(&loop, &api, 55u, 900u);
    if (wasmos_sys_native_event_register(&loop, WASMOS_IPC_HANGUP, on_native_hangup, NULL) != 0) {
        return __LINE__;
    }
    wasmos_sys_native_ipc_future_init(&first, NULL, NULL);
    wasmos_sys_native_ipc_future_init(&second, NULL, NULL);
    first_future = wasmos_sys_native_ipc_future_send(&loop, &first, 44u, 55u, 1u, 0, 0, 0, 0, NULL);
    second_future =
        wasmos_sys_native_ipc_future_send(&loop, &second, 46u, 55u, 1u, 0, 0, 0, 0, NULL);
    if (!first_future || !second_future) {
        return __LINE__;
    }
    queued_reply = (nd_ipc_message_t){.type = WASMOS_IPC_HANGUP,
                                      .source = WASMOS_SYS_NATIVE_ENDPOINT_NONE,
                                      .destination = 55u,
                                      .request_id = 0u,
                                      .arg0 = 44u,
                                      .arg1 = 0x77u};
    reply_queued = 1u;
    (void)wasmos_sys_native_event_loop_poll(&loop, 1u);
    if (!wasmos_future_poll(first_future, &status, &value) || status != WASMOS_PEER_GONE) {
        return __LINE__; /* the request to the ended server stays pending */
    }
    if (first.active || wasmos_future_poll(second_future, &status, &value)) {
        return __LINE__;
    }
    return g_native_hangups == 1u && g_native_hangup_arg0 == 44u ? 0 : __LINE__;
}

/* Regression: #1157 -- the native loop handed out request id 0, from a counter
 * seeded at 0 and after wrapping past UINT32_MAX. on_reject refuses id 0, so
 * a future sent with it got no reject callback: its server's hangup released
 * the intent silently and the future stayed pending forever. Every id the
 * loop hands out is non-zero, and such a future rejects with
 * WASMOS_PEER_GONE. */
static int test_native_intent_ids_are_never_zero(void) {
    static const uint32_t bases[] = {0u, UINT32_MAX};
    for (uint32_t b = 0; b < sizeof(bases) / sizeof(bases[0]); ++b) {
        wasmos_driver_api_t api = {0};
        wasmos_sys_native_event_loop_t loop;
        wasmos_sys_native_ipc_future_t operations[2];
        wasmos_future_t* futures[2];
        uint32_t ids[2] = {0u, 0u};
        int32_t status = 0;
        uintptr_t value = 0u;

        reset_transport();
        api.ipc_send = fake_ipc_send;
        api.ipc_recv = fake_ipc_recv;
        api.sched_current_pid = fake_current_pid;
        api.ipc_peer_await = fake_peer_await;
        wasmos_sys_native_event_loop_init(&loop, &api, 55u, bases[b]);
        for (uint32_t i = 0; i < 2u; ++i) {
            wasmos_sys_native_ipc_future_init(&operations[i], NULL, NULL);
            futures[i] = wasmos_sys_native_ipc_future_send(
                &loop, &operations[i], 44u, 55u, 1u, 0, 0, 0, 0, &ids[i]);
            if (!futures[i] || !operations[i].active) {
                return __LINE__;
            }
        }
        queued_reply = (nd_ipc_message_t){.type = WASMOS_IPC_HANGUP,
                                          .source = WASMOS_SYS_NATIVE_ENDPOINT_NONE,
                                          .destination = 55u,
                                          .request_id = 0u,
                                          .arg0 = 44u};
        reply_queued = 1u;
        (void)wasmos_sys_native_event_loop_poll(&loop, 1u);
        for (uint32_t i = 0; i < 2u; ++i) {
            if (!wasmos_future_poll(futures[i], &status, &value) || status != WASMOS_PEER_GONE) {
                return __LINE__; /* the hangup left the future pending */
            }
        }
        if (ids[0] == 0u || ids[1] == 0u) {
            return __LINE__; /* the loop handed out request id 0 */
        }
    }
    return 0;
}

/* Regression: #1168. Every send awaits its destination first (doc 32 §51), so
 * an api table without ipc_peer_await or sched_current_pid cannot carry a
 * future: the future rejects with WASMOS_ERR_LIBSYS_BAD_ARGS and nothing is
 * sent, where the bridge used to send without the await and leave a future no
 * server end could reject. */
static int test_a_send_without_a_peer_await_is_refused(void) {
    wasmos_driver_api_t api = {0};
    wasmos_sys_native_event_loop_t loop;
    wasmos_sys_native_ipc_future_t operation;
    wasmos_future_t* future;
    uint32_t request_id = 1u;
    int32_t status = 0;
    uintptr_t value = 1u;

    reset_transport();
    api.ipc_send = fake_ipc_send;
    api.ipc_recv = fake_ipc_recv;
    api.sched_current_pid = fake_current_pid;
    wasmos_sys_native_event_loop_init(&loop, &api, 55u, 880u);
    wasmos_sys_native_ipc_future_init(&operation, NULL, NULL);
    future = wasmos_sys_native_ipc_future_send(
        &loop, &operation, 44u, 55u, 1u, 0u, 0u, 0u, 0u, &request_id);
    if (future != &operation.future || send_count != 0u || operation.active || request_id != 0u ||
        !wasmos_future_poll(future, &status, &value) || status != WASMOS_ERR_LIBSYS_BAD_ARGS ||
        value != 0u) {
        return __LINE__;
    }
    return 0;
}

/* Regression: #798 -- a server that ends before it ever answered owes the
 * reply endpoint no hangup of its own, so the native bridge awaits the
 * destination before every send; a destination with no owner left rejects
 * the future with WASMOS_PEER_GONE and nothing is sent. */
static int test_a_send_awaits_its_destination(void) {
    wasmos_driver_api_t api = {0};
    wasmos_sys_native_event_loop_t loop;
    wasmos_sys_native_ipc_future_t operation;
    wasmos_future_t* future;
    int32_t status = 0;
    uintptr_t value = 0u;

    reset_transport();
    api.ipc_send = fake_ipc_send;
    api.ipc_recv = fake_ipc_recv;
    api.sched_current_pid = fake_current_pid;
    api.ipc_peer_await = fake_peer_await;
    wasmos_sys_native_event_loop_init(&loop, &api, 55u, 950u);
    wasmos_sys_native_ipc_future_init(&operation, NULL, NULL);
    future = wasmos_sys_native_ipc_future_send(&loop, &operation, 44u, 55u, 1u, 0, 0, 0, 0, NULL);
    if (!future || await_count != 1u || await_caller != 9u || await_waiter != 55u ||
        await_awaited != 44u || await_sends_before != 0u || send_count != 1u) {
        return __LINE__; /* the destination was not awaited before the send */
    }
    wasmos_sys_native_ipc_future_cancel(&operation, WASMOS_ERR_LIBSYS_BAD_ARGS);

    await_status = WASMOS_NOENT;
    wasmos_sys_native_ipc_future_init(&operation, NULL, NULL);
    future = wasmos_sys_native_ipc_future_send(&loop, &operation, 47u, 55u, 1u, 0, 0, 0, 0, NULL);
    if (!future || !wasmos_future_poll(future, &status, &value) || status != WASMOS_PEER_GONE) {
        return __LINE__;
    }
    return send_count == 1u && !operation.active ? 0 : __LINE__;
}

static int g_foreign_handled;
static void on_foreign(void* user, const nd_ipc_message_t* msg) {
    (void)user;
    if (msg->arg0 == 0x55u)
        g_foreign_handled++;
}

/* Regression: #554 -- a reply was matched by request id alone, so another
 * peer's message that happened to carry the same id resolved the pending
 * request (in the guest loops, the vt's SUBSCRIBE was taken as a serial
 * driver's registration reply). The native loop is its own implementation of
 * the same match and must hold the same rule. */
static int test_another_peers_id_is_not_the_reply(void) {
    wasmos_driver_api_t api = {0};
    wasmos_sys_native_event_loop_t loop;
    wasmos_sys_native_ipc_future_t operation;
    wasmos_future_t* future;
    uint32_t request_id = 0u;
    int32_t status = -1;
    uintptr_t value = 0u;

    reset_transport();
    g_foreign_handled = 0;
    api.ipc_send = fake_ipc_send;
    api.ipc_recv = fake_ipc_recv;
    api.ipc_peer_await = fake_peer_await;
    api.sched_current_pid = fake_current_pid;
    wasmos_sys_native_event_loop_init(&loop, &api, 55u, 1u);
    if (wasmos_sys_native_event_register(&loop, 0x502u, on_foreign, NULL) != 0) {
        return __LINE__;
    }
    wasmos_sys_native_ipc_future_init(&operation, NULL, NULL);
    future = wasmos_sys_native_ipc_future_send(
        &loop, &operation, 44u, 55u, 0x123u, 0u, 0u, 0u, 0u, &request_id);
    if (!future || request_id != 1u) {
        return __LINE__;
    }
    /* A third endpoint's request with the same id arrives first. */
    queued_reply = (nd_ipc_message_t){
        .type = 0x502u, .source = 66u, .destination = 55u, .request_id = request_id, .arg0 = 0x55u};
    reply_queued = 1u;
    if (wasmos_sys_native_event_loop_poll(&loop, 1u) != 1 || g_foreign_handled != 1 ||
        !operation.active || wasmos_future_poll(future, &status, &value)) {
        return __LINE__; /* it went to its type's handler; the request is still pending */
    }
    queued_reply = (nd_ipc_message_t){
        .type = 0x280u, .source = 44u, .destination = 55u, .request_id = request_id, .arg0 = 7u};
    reply_queued = 1u;
    if (wasmos_sys_native_event_loop_poll(&loop, 1u) != 1 || operation.active ||
        !wasmos_future_poll(future, &status, &value) || status != 0 || operation.reply.arg0 != 7u) {
        return __LINE__; /* the real reply resolves it */
    }
    return 0;
}

/* Per-endpoint queues for the multi-endpoint case: each endpoint holds at most
 * one scripted message, received with the endpoint as its destination, as the
 * kernel reports it. */
static nd_ipc_message_t g_ep_queue[2];
static uint8_t g_ep_queued[2];
static const uint32_t g_ep_ids[2] = {55u, 56u};
static int multi_ipc_recv(uint32_t receiver_context_id, uint32_t endpoint,
                          nd_ipc_message_t* out_message) {
    (void)receiver_context_id;
    for (int i = 0; i < 2; ++i) {
        if (g_ep_ids[i] == endpoint && g_ep_queued[i]) {
            *out_message = g_ep_queue[i];
            out_message->destination = endpoint;
            g_ep_queued[i] = 0u;
            return 0;
        }
    }
    return 1;
}

static uint32_t g_multi_seen;
static void on_multi(void* user, const nd_ipc_message_t* msg) {
    (void)user;
    if (msg->destination == 55u && msg->arg0 == 0xA5u)
        g_multi_seen |= 1u;
    if (msg->destination == 56u && msg->arg0 == 0xA6u)
        g_multi_seen |= 2u;
}

/* A native loop takes messages from every endpoint added to it, a handler sees
 * which one each came in on, and a probe of an added endpoint is answered from
 * it. add_endpoint refuses the receiver, a repeat and a full table. */
static int test_a_loop_takes_from_its_added_endpoints(void) {
    wasmos_driver_api_t api = {0};
    wasmos_sys_native_event_loop_t loop;
    reset_transport();
    api.ipc_send = fake_ipc_send;
    api.ipc_recv = multi_ipc_recv;
    api.sched_current_pid = fake_current_pid;
    wasmos_sys_native_event_loop_init(&loop, &api, 55u, 1u);
    if (wasmos_sys_native_event_loop_add_endpoint(&loop, 55u) != WASMOS_INVAL ||
        wasmos_sys_native_event_loop_add_endpoint(&loop, 56u) != WASMOS_ERR_NONE ||
        wasmos_sys_native_event_loop_add_endpoint(&loop, 56u) != WASMOS_INVAL) {
        return __LINE__;
    }
    if (wasmos_sys_native_event_register(&loop, 0x503u, on_multi, NULL) != 0) {
        return __LINE__;
    }
    g_multi_seen = 0u;
    g_ep_queue[0] = (nd_ipc_message_t){.type = 0x503u, .source = 70u, .arg0 = 0xA5u};
    g_ep_queue[1] = (nd_ipc_message_t){.type = 0x503u, .source = 70u, .arg0 = 0xA6u};
    g_ep_queued[0] = g_ep_queued[1] = 1u;
    if (wasmos_sys_native_event_loop_poll(&loop, 4u) != 2 || g_multi_seen != 3u) {
        return __LINE__; /* both endpoints delivered, each naming itself */
    }
    g_ep_queue[1] =
        (nd_ipc_message_t){.type = WASMOS_IPC_HEALTH_REQ, .source = 71u, .request_id = 9u};
    g_ep_queued[1] = 1u;
    if (wasmos_sys_native_event_loop_poll(&loop, 1u) != 1 ||
        sent_message.type != WASMOS_IPC_HEALTH_RESP || sent_message.source != 56u ||
        sent_message.destination != 71u) {
        return __LINE__; /* answered from the probed endpoint */
    }
    for (uint32_t ep = 57u; ep < 57u + WASMOS_SYS_NATIVE_LOOP_EXTRA_ENDPOINTS - 1u; ++ep) {
        if (wasmos_sys_native_event_loop_add_endpoint(&loop, ep) != WASMOS_ERR_NONE) {
            return __LINE__;
        }
    }
    if (wasmos_sys_native_event_loop_add_endpoint(&loop, 99u) != WASMOS_FULL) {
        return __LINE__;
    }
    return 0;
}

/* The doorbell, timer, hook and park state of the native loop
 * (docs/architecture/33-completion-ports.md, "Event-Loop Support"): a scripted
 * notification counter per doorbell, a settable tick clock, and a select set
 * whose listen/destroy/wait record what the loop asked for. reset_loop_state()
 * clears them. */
static uint32_t g_bell_count[2];
static uint32_t g_bell_takes;
static uint32_t g_ticks;
static uint32_t g_listen_calls;
static uint32_t g_listen_eps[16];
static uint32_t g_listen_count;
static uint32_t g_destroy_calls;
static uint32_t g_wait_calls;
static uint32_t g_wait_timeout;
static uint32_t g_wait_select;
static uint32_t g_rings;
static char g_order[16];
static uint32_t g_order_len;

static void reset_loop_state(void) {
    g_bell_count[0] = g_bell_count[1] = 0u;
    g_bell_takes = 0u;
    g_ticks = 0u;
    g_listen_calls = g_listen_count = g_destroy_calls = 0u;
    memset(g_listen_eps, 0, sizeof(g_listen_eps));
    g_wait_calls = g_wait_timeout = g_wait_select = 0u;
    g_rings = 0u;
    memset(g_order, 0, sizeof(g_order));
    g_order_len = 0u;
}

/* Appends one character naming the callback that ran, so a case can pin the
 * order callbacks ran in. */
static void order_mark(char c) {
    if (g_order_len + 1u < sizeof(g_order)) {
        g_order[g_order_len++] = c;
    }
}

/* Doorbells 60 and 61: read-and-clear, as ipc_notification_take is. */
static int fake_notification_take(uint32_t owner_context_id, uint32_t endpoint) {
    (void)owner_context_id;
    g_bell_takes++;
    if (endpoint != 60u && endpoint != 61u) {
        return WASMOS_NOENT;
    }
    const uint32_t count = g_bell_count[endpoint - 60u];
    g_bell_count[endpoint - 60u] = 0u;
    return (int)count;
}

static uint32_t fake_sched_ticks(void) {
    return g_ticks;
}

/* Refuses more than eight endpoints with WASMOS_FULL and builds nothing, as
 * the kernel's ipc_select_listen does past IPC_SELECT_EPS_MAX (all or
 * nothing). */
static int fake_select_listen(uint32_t owner_context_id, const uint32_t* endpoints, uint32_t count,
                              uint32_t* out_select_id) {
    (void)owner_context_id;
    if (count > 8u) {
        return WASMOS_FULL;
    }
    g_listen_calls++;
    g_listen_count = count;
    for (uint32_t i = 0; i < count && i < 16u; ++i) {
        g_listen_eps[i] = endpoints[i];
    }
    *out_select_id = 300u + g_listen_calls;
    return 0;
}

static void fake_select_destroy(uint32_t select_id, uint32_t owner_context_id) {
    (void)select_id;
    (void)owner_context_id;
    g_destroy_calls++;
}

/* Returns at once: the timeout it was asked for is the observable. A bounded
 * wait advances the clock by its timeout, as an elapsed window would. */
static int fake_select_wait(uint32_t select_id, uint32_t owner_context_id, uint32_t* out_ready_ep,
                            uint32_t timeout_ms) {
    (void)owner_context_id;
    (void)out_ready_ep;
    g_wait_calls++;
    g_wait_select = select_id;
    g_wait_timeout = timeout_ms;
    if (timeout_ms != 0u) {
        g_ticks += (uint32_t)(((uint64_t)timeout_ms * WASMOS_SCHED_TICK_HZ + 999u) / 1000u);
    }
    return 1; /* IPC_EMPTY: a timeout */
}

static void on_ring(void* user) {
    (void)user;
    g_rings++;
}

static void on_order(void* user) {
    order_mark(*(const char*)user);
}

static void on_hangup_hook(void* user, const nd_ipc_message_t* msg) {
    if (msg->type == WASMOS_IPC_HANGUP) {
        order_mark(*(const char*)user);
    }
}

static void on_hangup_handler(void* user, const nd_ipc_message_t* msg) {
    (void)user;
    if (msg->type == WASMOS_IPC_HANGUP) {
        order_mark('H');
    }
}

/* The wait count a pre-park hook saw when it ran, so a case can pin that it
 * ran BEFORE the wait. */
static uint32_t g_hook_saw_waits;
static void on_park_hook(void* user) {
    (void)user;
    g_hook_saw_waits = g_wait_calls;
    order_mark('P');
}

/* Every native poll takes every doorbell, also when it delivers a message, so
 * steady traffic cannot hide a raised doorbell; an unraised one runs nothing. */
static int test_a_native_poll_takes_its_doorbells_every_time(void) {
    wasmos_driver_api_t api = {0};
    wasmos_sys_native_event_loop_t loop;
    reset_transport();
    reset_loop_state();
    api.ipc_send = fake_ipc_send;
    api.ipc_recv = fake_ipc_recv;
    api.sched_current_pid = fake_current_pid;
    api.ipc_notification_take = fake_notification_take;
    wasmos_sys_native_event_loop_init(&loop, &api, 55u, 1u);
    if (wasmos_sys_native_event_loop_add_doorbell(&loop, 60u, on_ring, NULL) != WASMOS_ERR_NONE ||
        wasmos_sys_native_event_loop_add_doorbell(&loop, 60u, on_ring, NULL) != WASMOS_INVAL ||
        wasmos_sys_native_event_loop_add_doorbell(&loop, 55u, on_ring, NULL) != WASMOS_INVAL ||
        wasmos_sys_native_event_loop_add_doorbell(&loop, 61u, NULL, NULL) != WASMOS_INVAL ||
        wasmos_sys_native_event_loop_add_doorbell(&loop, 61u, on_ring, NULL) != WASMOS_ERR_NONE ||
        wasmos_sys_native_event_loop_add_doorbell(&loop, 62u, on_ring, NULL) != WASMOS_FULL ||
        wasmos_sys_native_event_loop_add_endpoint(&loop, 61u) != WASMOS_INVAL) {
        return __LINE__;
    }
    for (uint32_t round = 0; round < 3u; ++round) {
        queued_reply = (nd_ipc_message_t){.type = 0x777u, .source = 70u};
        reply_queued = 1u;
        g_bell_count[0] = 3u;
        if (wasmos_sys_native_event_loop_poll(&loop, 1u) != 1 || g_rings != round + 1u ||
            g_bell_count[0] != 0u) {
            return __LINE__; /* the message was delivered AND the doorbell taken */
        }
    }
    if (wasmos_sys_native_event_loop_poll(&loop, 1u) != 0 || g_rings != 3u || g_bell_takes != 8u) {
        return __LINE__; /* an unraised doorbell is taken and runs nothing */
    }
    return 0;
}

/* park() waits on a set over the receiver, the added endpoints and the
 * doorbells; it is built once and rebuilt only after endpoint_generation
 * changes. The pre-park hooks run immediately before each wait. */
static int test_a_native_park_rebuilds_its_set_on_a_new_generation(void) {
    wasmos_driver_api_t api = {0};
    wasmos_sys_native_event_loop_t loop;
    wasmos_sys_native_park_hook_t first = {.on_park = on_park_hook};
    wasmos_sys_native_park_hook_t second = {.on_park = on_order, .user = (void*)"Q"};
    reset_transport();
    reset_loop_state();
    api.sched_current_pid = fake_current_pid;
    api.ipc_select_listen = fake_select_listen;
    api.ipc_select_wait = fake_select_wait;
    api.ipc_select_destroy = fake_select_destroy;
    wasmos_sys_native_event_loop_init(&loop, &api, 55u, 1u);
    if (wasmos_sys_native_event_loop_add_park_hook(&loop, &first) != WASMOS_ERR_NONE ||
        wasmos_sys_native_event_loop_add_park_hook(&loop, &second) != WASMOS_ERR_NONE ||
        wasmos_sys_native_event_loop_add_park_hook(&loop, &first) != WASMOS_ERR_NONE) {
        return __LINE__;
    }
    if (wasmos_sys_native_event_loop_park(&loop, 0u) != WASMOS_ERR_NONE || g_listen_calls != 1u ||
        g_listen_count != 1u || g_listen_eps[0] != 55u || g_wait_select != 301u ||
        g_wait_timeout != 0u || g_hook_saw_waits != 0u || strcmp(g_order, "PQ") != 0) {
        return __LINE__; /* first park: a set over the receiver; hooks before the wait */
    }
    if (wasmos_sys_native_event_loop_park(&loop, 25u) != WASMOS_ERR_NONE || g_listen_calls != 1u ||
        g_destroy_calls != 0u || g_wait_calls != 2u || g_wait_timeout != 25u ||
        g_hook_saw_waits != 1u || strcmp(g_order, "PQPQ") != 0) {
        return __LINE__; /* same generation: the set is reused */
    }
    if (wasmos_sys_native_event_loop_add_endpoint(&loop, 56u) != WASMOS_ERR_NONE ||
        wasmos_sys_native_event_loop_add_doorbell(&loop, 60u, on_ring, NULL) != WASMOS_ERR_NONE) {
        return __LINE__;
    }
    wasmos_sys_native_event_loop_remove_park_hook(&loop, &second);
    if (wasmos_sys_native_event_loop_park(&loop, 0u) != WASMOS_ERR_NONE || g_destroy_calls != 1u ||
        g_listen_calls != 2u || g_listen_count != 3u || g_listen_eps[0] != 55u ||
        g_listen_eps[1] != 56u || g_listen_eps[2] != 60u || g_wait_select != 302u ||
        strcmp(g_order, "PQPQP") != 0) {
        return __LINE__; /* rebuilt over all three; the removed hook no longer runs */
    }
    return 0;
}

/* Timers fire in deadline order across the tick counter's wrap, and park() is
 * bounded by the earliest one; two hangup hooks and the app's handler all see
 * one hangup, hooks first. */
static int test_native_timers_and_hangup_hooks(void) {
    wasmos_driver_api_t api = {0};
    wasmos_sys_native_event_loop_t loop;
    wasmos_sys_native_timer_t late = {0};
    wasmos_sys_native_timer_t early = {0};
    wasmos_sys_native_timer_t middle = {0};
    wasmos_sys_native_timer_t cancelled = {0};
    wasmos_sys_native_hangup_hook_t one = {.on_hangup = on_hangup_hook, .user = (void*)"1"};
    wasmos_sys_native_hangup_hook_t two = {.on_hangup = on_hangup_hook, .user = (void*)"2"};
    reset_transport();
    reset_loop_state();
    api.ipc_send = fake_ipc_send;
    api.ipc_recv = fake_ipc_recv;
    api.sched_current_pid = fake_current_pid;
    api.ipc_select_listen = fake_select_listen;
    api.ipc_select_wait = fake_select_wait;
    api.ipc_select_destroy = fake_select_destroy;
    wasmos_sys_native_event_loop_init(&loop, &api, 55u, 1u);
    if (wasmos_sys_native_event_loop_add_timer(&loop, &early, 20u, on_order, (void*)"e") !=
        WASMOS_ERR_LIBSYS_BAD_ARGS) {
        return __LINE__; /* no clock in the api */
    }
    api.sched_ticks = fake_sched_ticks;
    g_ticks = 0xFFFFFFF0u; /* the deadlines below wrap */
    if (wasmos_sys_native_event_loop_add_timer(&loop, &late, 100u, on_order, (void*)"l") != 0 ||
        wasmos_sys_native_event_loop_add_timer(&loop, &early, 20u, on_order, (void*)"e") != 0 ||
        wasmos_sys_native_event_loop_add_timer(&loop, &cancelled, 40u, on_order, (void*)"x") != 0 ||
        wasmos_sys_native_event_loop_add_timer(&loop, &middle, 60u, on_order, (void*)"m") != 0) {
        return __LINE__;
    }
    wasmos_sys_native_event_loop_cancel_timer(&loop, &cancelled);
    while (loop.timers) {
        if (wasmos_sys_native_event_loop_park(&loop, 0u) != WASMOS_ERR_NONE ||
            wasmos_sys_native_event_loop_poll(&loop, 1u) != 0) {
            return __LINE__;
        }
    }
    if (strcmp(g_order, "eml") != 0 || g_wait_calls != 3u || cancelled.armed) {
        return __LINE__; /* deadline order across the wrap; the cancelled timer never ran */
    }
    /* A due timer is not waited for. */
    if (wasmos_sys_native_event_loop_add_timer(&loop, &early, 0u, on_order, (void*)"z") != 0 ||
        wasmos_sys_native_event_loop_park(&loop, 0u) != WASMOS_ERR_NONE || g_wait_calls != 3u ||
        wasmos_sys_native_event_loop_poll(&loop, 1u) != 0 || strcmp(g_order, "emlz") != 0) {
        return __LINE__;
    }

    g_order_len = 0u;
    memset(g_order, 0, sizeof(g_order));
    if (wasmos_sys_native_event_loop_add_hangup_hook(&loop, &one) != WASMOS_ERR_NONE ||
        wasmos_sys_native_event_loop_add_hangup_hook(&loop, &two) != WASMOS_ERR_NONE ||
        wasmos_sys_native_event_register(&loop, WASMOS_IPC_HANGUP, on_hangup_handler, NULL) != 0) {
        return __LINE__;
    }
    queued_reply = (nd_ipc_message_t){.type = WASMOS_IPC_HANGUP, .source = 1u, .arg0 = 44u};
    reply_queued = 1u;
    if (wasmos_sys_native_event_loop_poll(&loop, 1u) != 1 || strcmp(g_order, "12H") != 0) {
        return __LINE__;
    }
    wasmos_sys_native_event_loop_remove_hangup_hook(&loop, &one);
    queued_reply = (nd_ipc_message_t){.type = WASMOS_IPC_HANGUP, .source = 1u, .arg0 = 44u};
    reply_queued = 1u;
    if (wasmos_sys_native_event_loop_poll(&loop, 1u) != 1 || strcmp(g_order, "12H2H") != 0) {
        return __LINE__; /* the removed hook no longer runs */
    }
    return 0;
}

/* A pre-park hook that arms one timer, once, on the loop it names. The cases
 * arm whole numbers of ticks at WASMOS_SCHED_TICK_HZ (250), so the wait's
 * bound is exactly the deadline. */
static wasmos_sys_native_event_loop_t* g_arming_loop;
static wasmos_sys_native_timer_t g_armed_timer;
static int32_t g_arm_ms;
static void on_park_arm_timer(void* user) {
    (void)user;
    order_mark('P');
    if (!g_armed_timer.armed && g_arm_ms >= 0) {
        (void)wasmos_sys_native_event_loop_add_timer(
            g_arming_loop, &g_armed_timer, (uint32_t)g_arm_ms, on_order, (void*)"t");
        g_arm_ms = -1;
    }
}

/* Regression: #1108 -- park() folded the earliest timer into its wait before
 * the pre-park hooks ran, so a timer a hook armed did not bound the wait the
 * hook ran for. It bounds that wait, beating a later timeout_ms; one that is
 * already due means park() does not wait at all. */
static int test_a_timer_a_native_park_hook_arms_bounds_the_wait(void) {
    wasmos_driver_api_t api = {0};
    wasmos_sys_native_event_loop_t loop;
    wasmos_sys_native_park_hook_t arm = {.on_park = on_park_arm_timer};
    reset_transport();
    reset_loop_state();
    api.ipc_send = fake_ipc_send;
    api.ipc_recv = fake_ipc_recv;
    api.sched_current_pid = fake_current_pid;
    api.sched_ticks = fake_sched_ticks;
    api.ipc_select_listen = fake_select_listen;
    api.ipc_select_wait = fake_select_wait;
    api.ipc_select_destroy = fake_select_destroy;
    wasmos_sys_native_event_loop_init(&loop, &api, 55u, 1u);
    memset(&g_armed_timer, 0, sizeof(g_armed_timer));
    g_arming_loop = &loop;
    g_arm_ms = 40;
    if (wasmos_sys_native_event_loop_add_park_hook(&loop, &arm) != WASMOS_ERR_NONE) {
        return __LINE__;
    }
    if (wasmos_sys_native_event_loop_park(&loop, 0u) != WASMOS_ERR_NONE || g_wait_calls != 1u ||
        g_wait_timeout != 40u) {
        return __LINE__; /* bounded by the hook's timer, not unbounded */
    }
    if (wasmos_sys_native_event_loop_poll(&loop, 1u) != 0 || strcmp(g_order, "Pt") != 0) {
        return __LINE__; /* the timer runs on the poll after that wait */
    }
    g_arm_ms = 20;
    if (wasmos_sys_native_event_loop_park(&loop, 1000u) != WASMOS_ERR_NONE || g_wait_calls != 2u ||
        g_wait_timeout != 20u) {
        return __LINE__; /* and beats a later timeout_ms */
    }
    if (wasmos_sys_native_event_loop_poll(&loop, 1u) != 0 || strcmp(g_order, "PtPt") != 0) {
        return __LINE__;
    }
    g_arm_ms = 0;
    if (wasmos_sys_native_event_loop_park(&loop, 0u) != WASMOS_ERR_NONE || g_wait_calls != 2u) {
        return __LINE__; /* a timer due after the hooks is not waited for */
    }
    if (wasmos_sys_native_event_loop_poll(&loop, 1u) != 0 || strcmp(g_order, "PtPtPt") != 0) {
        return __LINE__;
    }
    return 0;
}

/* A pre-park hook that adds endpoint 56 to the loop it names, once. */
static wasmos_sys_native_event_loop_t* g_adding_loop;
static int g_add_once;
static void on_park_add_endpoint(void* user) {
    (void)user;
    order_mark('A');
    if (g_add_once) {
        g_add_once = 0;
        (void)wasmos_sys_native_event_loop_add_endpoint(g_adding_loop, 56u);
    }
}

/* Regression: #1114 -- park() built its select set before the pre-park hooks
 * ran, so an endpoint a hook added was missing from the set the park waited
 * on, and a message on it could not wake that park. The set a park waits on
 * holds what the hooks added. */
static int test_an_endpoint_a_native_park_hook_adds_wakes_that_park(void) {
    wasmos_driver_api_t api = {0};
    wasmos_sys_native_event_loop_t loop;
    wasmos_sys_native_park_hook_t add = {.on_park = on_park_add_endpoint};
    reset_transport();
    reset_loop_state();
    api.sched_current_pid = fake_current_pid;
    api.ipc_select_listen = fake_select_listen;
    api.ipc_select_wait = fake_select_wait;
    api.ipc_select_destroy = fake_select_destroy;
    wasmos_sys_native_event_loop_init(&loop, &api, 55u, 1u);
    g_adding_loop = &loop;
    g_add_once = 1;
    if (wasmos_sys_native_event_loop_add_park_hook(&loop, &add) != WASMOS_ERR_NONE) {
        return __LINE__;
    }
    if (wasmos_sys_native_event_loop_park(&loop, 0u) != WASMOS_ERR_NONE || g_wait_calls != 1u ||
        strcmp(g_order, "A") != 0) {
        return __LINE__;
    }
    if (g_listen_count != 2u || g_listen_eps[0] != 55u || g_listen_eps[1] != 56u ||
        g_wait_select != 300u + g_listen_calls) {
        return __LINE__; /* the wait is on a set that watches the hook's endpoint */
    }
    if (wasmos_sys_native_event_loop_park(&loop, 0u) != WASMOS_ERR_NONE || g_wait_calls != 2u ||
        g_listen_calls != 1u || g_destroy_calls != 0u) {
        return __LINE__; /* built once: the next park reuses it */
    }
    return 0;
}

/* Regression: #1159 -- the native loop accepted up to 7 added endpoints and 2
 * doorbells beside its receiver, 10 endpoints, while one select set watches 8
 * (IPC_SELECT_EPS_MAX). park() puts them all in one set, so the kernel refused
 * it and every park failed: the service could not block. The add that would
 * overflow the set is refused with WASMOS_FULL, and park() keeps working. */
static int test_a_native_loop_refuses_what_its_select_set_cannot_watch(void) {
    wasmos_driver_api_t api = {0};
    wasmos_sys_native_event_loop_t endpoints_first;
    wasmos_sys_native_event_loop_t doorbells_first;
    reset_transport();
    reset_loop_state();
    api.sched_current_pid = fake_current_pid;
    api.ipc_select_listen = fake_select_listen;
    api.ipc_select_wait = fake_select_wait;
    api.ipc_select_destroy = fake_select_destroy;

    /* The receiver and seven added endpoints fill the set: no doorbell fits. */
    wasmos_sys_native_event_loop_init(&endpoints_first, &api, 55u, 1u);
    for (uint32_t ep = 56u; ep < 63u; ++ep) {
        if (wasmos_sys_native_event_loop_add_endpoint(&endpoints_first, ep) != WASMOS_ERR_NONE) {
            return __LINE__;
        }
    }
    const int32_t bell =
        wasmos_sys_native_event_loop_add_doorbell(&endpoints_first, 70u, on_ring, NULL);
    if (wasmos_sys_native_event_loop_park(&endpoints_first, 0u) != WASMOS_ERR_NONE ||
        g_listen_count != 8u) {
        return __LINE__; /* the set overflowed: every park fails */
    }
    if (bell != WASMOS_FULL) {
        return __LINE__; /* the doorbell the set cannot watch was accepted */
    }

    /* The receiver, two doorbells and five added endpoints fill it too. */
    reset_loop_state();
    wasmos_sys_native_event_loop_init(&doorbells_first, &api, 55u, 1u);
    if (wasmos_sys_native_event_loop_add_doorbell(&doorbells_first, 60u, on_ring, NULL) !=
            WASMOS_ERR_NONE ||
        wasmos_sys_native_event_loop_add_doorbell(&doorbells_first, 61u, on_ring, NULL) !=
            WASMOS_ERR_NONE) {
        return __LINE__;
    }
    int32_t sixth = WASMOS_ERR_NONE;
    for (uint32_t i = 0; i < 6u; ++i) {
        const int32_t rc = wasmos_sys_native_event_loop_add_endpoint(&doorbells_first, 80u + i);
        if (i < 5u && rc != WASMOS_ERR_NONE) {
            return __LINE__;
        }
        sixth = rc;
    }
    if (wasmos_sys_native_event_loop_park(&doorbells_first, 0u) != WASMOS_ERR_NONE ||
        g_listen_count != 8u) {
        return __LINE__; /* the set overflowed: every park fails */
    }
    if (sixth != WASMOS_FULL) {
        return __LINE__; /* the endpoint the set cannot watch was accepted */
    }
    return 0;
}

int main(void) {
    /* Randomized order: a case that leaks state must not be able to make its
     * neighbour pass. Replay a failure with WASMOS_TEST_SEED. */
    static const wasmos_test_case_t cases[] = {
        WASMOS_TEST_CASE(test_resolve_and_copy_reply),
        WASMOS_TEST_CASE(test_reject_send_failure_and_cancel),
        WASMOS_TEST_CASE(test_service_root_runtime),
        WASMOS_TEST_CASE(test_a_non_negative_rejection_is_named),
        WASMOS_TEST_CASE(test_a_resent_request_keeps_the_future_waiting),
        WASMOS_TEST_CASE(test_native_loop_refusals_are_named),
        WASMOS_TEST_CASE(test_native_blocking_helpers_name_their_failure),
        WASMOS_TEST_CASE(test_a_health_probe_is_answered_by_the_loop),
        WASMOS_TEST_CASE(test_a_call_whose_server_hangs_up_ends),
        WASMOS_TEST_CASE(test_another_peers_id_is_not_the_reply),
        WASMOS_TEST_CASE(test_a_loop_takes_from_its_added_endpoints),
        WASMOS_TEST_CASE(test_a_servers_hangup_rejects_its_future),
        WASMOS_TEST_CASE(test_a_send_awaits_its_destination),
        WASMOS_TEST_CASE(test_a_send_without_a_peer_await_is_refused),
        WASMOS_TEST_CASE(test_native_intent_ids_are_never_zero),
        WASMOS_TEST_CASE(test_a_native_poll_takes_its_doorbells_every_time),
        WASMOS_TEST_CASE(test_a_native_park_rebuilds_its_set_on_a_new_generation),
        WASMOS_TEST_CASE(test_native_timers_and_hangup_hooks),
        WASMOS_TEST_CASE(test_a_timer_a_native_park_hook_arms_bounds_the_wait),
        WASMOS_TEST_CASE(test_an_endpoint_a_native_park_hook_adds_wakes_that_park),
        WASMOS_TEST_CASE(test_a_native_loop_refuses_what_its_select_set_cannot_watch),
    };
    if (wasmos_test_run_all(cases, (int)(sizeof(cases) / sizeof(cases[0]))) != 0) {
        return 1;
    }
    return 0;
}
