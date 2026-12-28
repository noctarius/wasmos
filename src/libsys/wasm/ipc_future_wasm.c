/* ipc_future_wasm.c - non-blocking WASM IPC intent to local future bridge. */
#include "wasmos/gfx_events.h"
#include "wasmos/libsys.h"

/* The status a future rejects with: a negative status is a code and passes
 * through; a non-negative one names no failure and becomes
 * WASMOS_ERR_LIBSYS_BAD_FUTURE_STATUS. */
static int32_t ipc_future_status(int32_t status) {
    return status < 0 ? status : WASMOS_ERR_LIBSYS_BAD_FUTURE_STATUS;
}

/* The event loop's exports under the names the language bindings link
 * against. Each forwards verbatim to the function of the same name minus the
 * `_wasm_` infix (src/shared/libsys/event_loop.c) and has its contract exactly,
 * including poll()'s parking when the loop owns a select-set. */
void wasmos_sys_wasm_event_loop_init(wasmos_sys_event_loop_t* loop, int32_t endpoint,
                                     int32_t request_id_base) {
    wasmos_sys_event_loop_init(loop, endpoint, request_id_base);
}
int32_t wasmos_sys_wasm_event_loop_poll(wasmos_sys_event_loop_t* loop, int32_t budget) {
    return wasmos_sys_event_loop_poll(loop, budget);
}
int32_t wasmos_sys_wasm_event_loop_drain(wasmos_sys_event_loop_t* loop, int32_t budget) {
    return wasmos_sys_event_loop_drain(loop, budget);
}
int32_t wasmos_sys_wasm_event_loop_add_endpoint(wasmos_sys_event_loop_t* loop, int32_t endpoint) {
    return wasmos_sys_event_loop_add_endpoint(loop, endpoint);
}
int32_t wasmos_sys_wasm_event_loop_add_doorbell(wasmos_sys_event_loop_t* loop, int32_t endpoint,
                                                wasmos_sys_loop_fn on_ring, void* user) {
    return wasmos_sys_event_loop_add_doorbell(loop, endpoint, on_ring, user);
}
int32_t wasmos_sys_wasm_event_loop_add_timer(wasmos_sys_event_loop_t* loop,
                                             wasmos_sys_timer_t* timer, int32_t deadline_ms,
                                             wasmos_sys_loop_fn on_expire, void* user) {
    return wasmos_sys_event_loop_add_timer(loop, timer, deadline_ms, on_expire, user);
}
void wasmos_sys_wasm_event_loop_cancel_timer(wasmos_sys_event_loop_t* loop,
                                             wasmos_sys_timer_t* timer) {
    wasmos_sys_event_loop_cancel_timer(loop, timer);
}
int32_t wasmos_sys_wasm_event_loop_add_hangup_hook(wasmos_sys_event_loop_t* loop,
                                                   wasmos_sys_hangup_hook_t* hook) {
    return wasmos_sys_event_loop_add_hangup_hook(loop, hook);
}
void wasmos_sys_wasm_event_loop_remove_hangup_hook(wasmos_sys_event_loop_t* loop,
                                                   wasmos_sys_hangup_hook_t* hook) {
    wasmos_sys_event_loop_remove_hangup_hook(loop, hook);
}
int32_t wasmos_sys_wasm_event_loop_add_park_hook(wasmos_sys_event_loop_t* loop,
                                                 wasmos_sys_park_hook_t* hook) {
    return wasmos_sys_event_loop_add_park_hook(loop, hook);
}
void wasmos_sys_wasm_event_loop_remove_park_hook(wasmos_sys_event_loop_t* loop,
                                                 wasmos_sys_park_hook_t* hook) {
    wasmos_sys_event_loop_remove_park_hook(loop, hook);
}
int32_t wasmos_sys_wasm_event_register(wasmos_sys_event_loop_t* loop, int32_t msg_type,
                                       void (*on_message)(void* user,
                                                          const wasmos_ipc_message_t* msg),
                                       void* user) {
    return wasmos_sys_event_register(loop, msg_type, on_message, user);
}
int32_t wasmos_sys_wasm_intent_send(wasmos_sys_event_loop_t* loop, int32_t destination_endpoint,
                                    int32_t source_endpoint, int32_t type, int32_t arg0,
                                    int32_t arg1, int32_t arg2, int32_t arg3,
                                    void (*on_resolve)(void* user, const wasmos_ipc_message_t* msg),
                                    void* user, int32_t* out_request_id) {
    return wasmos_sys_intent_send(loop,
                                  destination_endpoint,
                                  source_endpoint,
                                  type,
                                  arg0,
                                  arg1,
                                  arg2,
                                  arg3,
                                  on_resolve,
                                  user,
                                  out_request_id);
}
void wasmos_sys_wasm_intent_cancel(wasmos_sys_event_loop_t* loop, int32_t request_id) {
    wasmos_sys_intent_cancel(loop, request_id);
}
int32_t wasmos_sys_wasm_intent_on_reject(wasmos_sys_event_loop_t* loop, int32_t request_id,
                                         wasmos_sys_intent_reject_fn on_reject) {
    return wasmos_sys_intent_on_reject(loop, request_id, on_reject);
}

static void ipc_future_reply(void* user, const wasmos_ipc_message_t* reply) {
    wasmos_sys_wasm_ipc_future_t* operation = user;
    int32_t status = 0;

    if (!operation || !reply) {
        return;
    }
    operation->reply = *reply;
    operation->active = 0u;
    operation->request_id = 0;
    if (operation->reply_status) {
        status = operation->reply_status(operation->user, &operation->reply);
    }
    /* RESENT keeps the future waiting only when a request is in flight again;
     * a predicate that answers it without sending rejects below instead, as
     * nothing would ever settle the future otherwise. */
    if (status == WASMOS_SYS_IPC_FUTURE_RESENT && operation->active) {
        return;
    }
    if (status == 0) {
        (void)wasmos_promise_resolve(&operation->promise, (uintptr_t)&operation->reply);
    } else {
        (void)wasmos_promise_reject(&operation->promise, ipc_future_status(status));
    }
}

void wasmos_sys_wasm_ipc_future_init(wasmos_sys_wasm_ipc_future_t* operation,
                                     wasmos_sys_wasm_ipc_future_reply_status_fn reply_status,
                                     void* user) {
    if (!operation) {
        return;
    }
    *operation = (wasmos_sys_wasm_ipc_future_t){0};
    wasmos_future_init(&operation->future, &operation->promise);
    operation->reply_status = reply_status;
    operation->user = user;
}

/* The loop's reject callback for the record's intent: the kernel reported the
 * end of the server the request went to, so the future rejects with `status`
 * (WASMOS_PEER_GONE). */
static void ipc_future_rejected(void* user, int32_t status) {
    wasmos_sys_wasm_ipc_future_t* operation = user;

    if (!operation) {
        return;
    }
    operation->active = 0u;
    operation->request_id = 0;
    (void)wasmos_promise_reject(&operation->promise, ipc_future_status(status));
}

/* Posts one request for a pending, inactive record and arms the record for its
 * reply. The destination is awaited first (doc 09, "Peer Hangup"), so its end
 * reaches the source endpoint as a hangup even if it never answers, and the
 * loop then rejects the record through ipc_future_rejected. Returns 0;
 * WASMOS_PEER_GONE when the destination has no owner left, with nothing sent;
 * the await's other refusal; or the intent's status. The record is left
 * untouched when the post fails, so the caller chooses what the future rejects
 * with. */
static int32_t ipc_future_post(wasmos_sys_event_loop_t* loop,
                               wasmos_sys_wasm_ipc_future_t* operation,
                               int32_t destination_endpoint, int32_t source_endpoint,
                               int32_t msg_type, int32_t arg0, int32_t arg1, int32_t arg2,
                               int32_t arg3, int32_t* out_request_id) {
    int32_t request_id = 0;
    int32_t status = wasmos_ipc_peer_await(source_endpoint, destination_endpoint);
    if (status == WASMOS_NOENT) {
        return WASMOS_PEER_GONE;
    }
    if (status < 0) {
        return status;
    }
    status = wasmos_sys_intent_send(loop,
                                    destination_endpoint,
                                    source_endpoint,
                                    msg_type,
                                    arg0,
                                    arg1,
                                    arg2,
                                    arg3,
                                    ipc_future_reply,
                                    operation,
                                    &request_id);
    if (status != 0) {
        return status;
    }
    (void)wasmos_sys_intent_on_reject(loop, request_id, ipc_future_rejected);
    operation->loop = loop;
    operation->request_id = request_id;
    operation->active = 1u;
    if (out_request_id) {
        *out_request_id = request_id;
    }
    return 0;
}

static int ipc_future_sendable(const wasmos_sys_event_loop_t* loop,
                               const wasmos_sys_wasm_ipc_future_t* operation) {
    return loop && operation && !operation->active &&
           operation->future.state == WASMOS_FUTURE_PENDING;
}

wasmos_future_t* wasmos_sys_wasm_ipc_future_send(wasmos_sys_event_loop_t* loop,
                                                 wasmos_sys_wasm_ipc_future_t* operation,
                                                 int32_t destination_endpoint,
                                                 int32_t source_endpoint, int32_t msg_type,
                                                 int32_t arg0, int32_t arg1, int32_t arg2,
                                                 int32_t arg3, int32_t* out_request_id) {
    int32_t status;

    if (out_request_id) {
        *out_request_id = 0;
    }
    if (!ipc_future_sendable(loop, operation)) {
        return NULL;
    }
    status = ipc_future_post(loop,
                             operation,
                             destination_endpoint,
                             source_endpoint,
                             msg_type,
                             arg0,
                             arg1,
                             arg2,
                             arg3,
                             out_request_id);
    if (status != 0) {
        (void)wasmos_promise_reject(&operation->promise, ipc_future_status(status));
    }
    return &operation->future;
}

void wasmos_sys_wasm_ipc_future_cancel(wasmos_sys_wasm_ipc_future_t* operation, int32_t status) {
    if (!operation || !operation->active) {
        return;
    }
    wasmos_sys_intent_cancel(operation->loop, operation->request_id);
    operation->active = 0u;
    operation->request_id = 0;
    (void)wasmos_promise_reject(&operation->promise, ipc_future_status(status));
}

const wasmos_ipc_message_t*
wasmos_sys_wasm_ipc_future_reply(const wasmos_sys_wasm_ipc_future_t* operation) {
    return operation ? &operation->reply : NULL;
}

/* The window-event pump (wasmos/gfx_events.h) for language bindings: each
 * forwards to the inline of the same name minus the `sys_wasm_` infix and
 * inherits its contract. */
int32_t wasmos_sys_wasm_gfx_events_init(wasmos_gfx_events_t* ev, wasmos_sys_event_loop_t* loop,
                                        int32_t endpoint, wasmos_gfx_event_cb_t on_event,
                                        void* user) {
    return wasmos_gfx_events_init(ev, loop, endpoint, on_event, user);
}
int32_t wasmos_sys_wasm_gfx_events_bind(wasmos_gfx_events_t* ev, int32_t gfx_endpoint) {
    return wasmos_gfx_events_bind(ev, gfx_endpoint);
}
void wasmos_sys_wasm_gfx_events_unbind(wasmos_gfx_events_t* ev) {
    wasmos_gfx_events_unbind(ev);
}
