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

/* Sends the request's recorded message on its record, once. Returns 0, or
 * what the request rejects with when the send fails: WASMOS_FULL for a full
 * fs-manager queue, which a caller with a retry policy sends again on a later
 * turn of its loop (libc's file calls do); WASMOS_PEER_GONE when fs-manager's
 * endpoint no longer exists (the send's WASMOS_NOENT or WASMOS_PEER_GONE: the
 * endpoint was fs-manager's, so it has ended); WASMOS_ERR_FS_BACKEND_IPC for
 * any other failure. */
static int32_t fs_request_post(wasmos_sys_wasm_fs_request_t* request, wasmos_sys_event_loop_t* loop,
                               int32_t* out_request_id) {
    const int32_t status = ipc_future_post(loop,
                                           &request->ipc,
                                           request->fs_endpoint,
                                           request->reply_endpoint,
                                           request->msg_type,
                                           request->args[0],
                                           request->args[1],
                                           request->args[2],
                                           request->args[3],
                                           out_request_id);
    if (status == 0 || status == WASMOS_FULL) {
        return status;
    }
    if (status == WASMOS_NOENT || status == WASMOS_PEER_GONE) {
        return WASMOS_PEER_GONE;
    }
    return WASMOS_ERR_FS_BACKEND_IPC;
}

/* The FS reply predicate (wasmos_sys_wasm_fs_request_init). An FS_IPC_ERROR
 * carries the backend's packed code in arg0, relayed unchanged by fs-manager;
 * CLIENT_INFLIGHT says fs-manager refused the request because this context
 * already has 16 plain-IPC requests in flight
 * (docs/architecture/33-completion-ports.md, "Plain IPC"), so the process
 * yields and the same message goes again: one send, whose failure rejects the
 * request with fs_request_post's code. Once the retries are spent the request
 * rejects with CLIENT_INFLIGHT. Every other code, WASMOS_ERR_FS_BUSY included,
 * is final. libc's file calls are this record
 * (src/libc/src/unistd.c, libc_fs_exchange). */
static int32_t fs_reply_status(void* user, const wasmos_ipc_message_t* reply) {
    wasmos_sys_wasm_fs_request_t* request = user;

    if (!request || !reply) {
        return WASMOS_ERR_FS_BACKEND_IPC;
    }
    if (reply->type == FS_IPC_RESP) {
        return 0;
    }
    if (reply->type != FS_IPC_ERROR || reply->arg0 >= 0) {
        return WASMOS_ERR_FS_BACKEND_IPC;
    }
    if (reply->arg0 == WASMOS_ERR_FS_CLIENT_INFLIGHT &&
        ++request->inflight_tries < WASMOS_SYS_FS_INFLIGHT_RETRY_LIMIT) {
        int32_t status;
        (void)wasmos_sched_yield();
        status = fs_request_post(request, request->ipc.loop, NULL);
        return status == 0 ? WASMOS_SYS_IPC_FUTURE_RESENT : status;
    }
    return reply->arg0;
}

void wasmos_sys_wasm_fs_request_init(wasmos_sys_wasm_fs_request_t* request) {
    if (!request) {
        return;
    }
    *request = (wasmos_sys_wasm_fs_request_t){0};
    wasmos_sys_wasm_ipc_future_init(&request->ipc, fs_reply_status, request);
}

wasmos_future_t* wasmos_sys_wasm_fs_request_send(wasmos_sys_event_loop_t* loop,
                                                 wasmos_sys_wasm_fs_request_t* request,
                                                 int32_t fs_endpoint, int32_t reply_endpoint,
                                                 int32_t msg_type, int32_t arg0, int32_t arg1,
                                                 int32_t arg2, int32_t arg3,
                                                 int32_t* out_request_id) {
    int32_t status;
    if (out_request_id) {
        *out_request_id = 0;
    }
    if (!request || fs_endpoint < 0 || reply_endpoint < 0 ||
        !ipc_future_sendable(loop, &request->ipc)) {
        return NULL;
    }
    request->fs_endpoint = fs_endpoint;
    request->reply_endpoint = reply_endpoint;
    request->msg_type = msg_type;
    request->args[0] = arg0;
    request->args[1] = arg1;
    request->args[2] = arg2;
    request->args[3] = arg3;
    request->inflight_tries = 0;
    status = fs_request_post(request, loop, out_request_id);
    if (status != 0) {
        (void)wasmos_promise_reject(&request->ipc.promise, status);
    }
    return &request->ipc.future;
}

const wasmos_ipc_message_t*
wasmos_sys_wasm_fs_request_reply(const wasmos_sys_wasm_fs_request_t* request) {
    return request ? wasmos_sys_wasm_ipc_future_reply(&request->ipc) : NULL;
}

void wasmos_sys_wasm_fs_operation_init(wasmos_sys_wasm_fs_operation_t* operation) {
    if (!operation)
        return;
    *operation = (wasmos_sys_wasm_fs_operation_t){.buffer_id = -1, .buffer_borrow = -1};
    wasmos_sys_wasm_fs_request_init(&operation->request);
}

/* Starts are deliberately self-initialising: exposing this reset burden to
 * every language wrapper makes reuse error-prone.  A live transfer buffer
 * still requires finish() first, because it is the caller's data lifetime. */
static int fs_operation_prepare(wasmos_sys_wasm_fs_operation_t* operation) {
    if (!operation || operation->has_buffer || operation->request.ipc.active)
        return -1;
    wasmos_sys_wasm_fs_operation_init(operation);
    return 0;
}

static void fs_operation_release(wasmos_sys_wasm_fs_operation_t* operation) {
    if (operation && operation->has_buffer) {
        (void)wasmos_xfer_buffer_release(operation->buffer_id);
        operation->buffer_id = -1;
        operation->buffer_borrow = -1;
        operation->has_buffer = 0;
    }
}

static wasmos_future_t* fs_operation_buffer_send(wasmos_sys_event_loop_t* loop,
                                                 wasmos_sys_wasm_fs_operation_t* operation,
                                                 int32_t fs_endpoint, int32_t reply_endpoint,
                                                 int32_t type, const void* data, int32_t length,
                                                 int32_t arg0, int32_t arg1,
                                                 int32_t* out_request_id) {
    int32_t bid, borrow;
    if (!operation || length <= 0)
        return NULL;
    bid = wasmos_xfer_buffer_acquire(length);
    if (bid < 0 || (data && wasmos_xfer_buffer_write(bid, data, length, 0) != 0)) {
        if (bid >= 0)
            (void)wasmos_xfer_buffer_release(bid);
        return NULL;
    }
    borrow = wasmos_xfer_buffer_borrow(fs_endpoint, bid, 3 /* GRANT_READ|GRANT_WRITE */);
    if (borrow < 0) {
        (void)wasmos_xfer_buffer_release(bid);
        return NULL;
    }
    operation->buffer_id = bid;
    operation->buffer_borrow = borrow;
    operation->length = length;
    operation->has_buffer = 1;
    wasmos_future_t* future = wasmos_sys_wasm_fs_request_send(loop,
                                                              &operation->request,
                                                              fs_endpoint,
                                                              reply_endpoint,
                                                              type,
                                                              arg0,
                                                              arg1,
                                                              bid,
                                                              borrow,
                                                              out_request_id);
    if (!future)
        fs_operation_release(operation);
    return future;
}

static wasmos_future_t* fs_operation_path_send(wasmos_sys_event_loop_t* loop,
                                               wasmos_sys_wasm_fs_operation_t* operation,
                                               int32_t fs_endpoint, int32_t reply_endpoint,
                                               int32_t type, const char* path, int32_t arg1,
                                               int32_t* out_request_id) {
    int32_t length = 0;
    if (!path)
        return NULL;
    while (path[length])
        ++length;
    return fs_operation_buffer_send(loop,
                                    operation,
                                    fs_endpoint,
                                    reply_endpoint,
                                    type,
                                    path,
                                    length + 1,
                                    length,
                                    arg1,
                                    out_request_id);
}

wasmos_future_t* wasmos_sys_wasm_fs_open_async(wasmos_sys_event_loop_t* loop,
                                               wasmos_sys_wasm_fs_operation_t* operation,
                                               int32_t fs_endpoint, int32_t reply_endpoint,
                                               const char* path, int32_t flags,
                                               int32_t* out_request_id) {
    if (fs_operation_prepare(operation) != 0)
        return NULL;
    return fs_operation_path_send(
        loop, operation, fs_endpoint, reply_endpoint, FS_IPC_OPEN_REQ, path, flags, out_request_id);
}
wasmos_future_t* wasmos_sys_wasm_fs_read_async(wasmos_sys_event_loop_t* loop,
                                               wasmos_sys_wasm_fs_operation_t* operation,
                                               int32_t fs_endpoint, int32_t reply_endpoint,
                                               int32_t fd, void* dst, int32_t len,
                                               int32_t* out_request_id) {
    if (fs_operation_prepare(operation) != 0)
        return NULL;
    (void)dst; /* destination is supplied to finish after reply validation. */
    return fs_operation_buffer_send(loop,
                                    operation,
                                    fs_endpoint,
                                    reply_endpoint,
                                    FS_IPC_READ_REQ,
                                    NULL,
                                    len,
                                    fd,
                                    len,
                                    out_request_id);
}
wasmos_future_t* wasmos_sys_wasm_fs_write_async(wasmos_sys_event_loop_t* loop,
                                                wasmos_sys_wasm_fs_operation_t* operation,
                                                int32_t fs_endpoint, int32_t reply_endpoint,
                                                int32_t fd, const void* src, int32_t len,
                                                int32_t* out_request_id) {
    if (fs_operation_prepare(operation) != 0)
        return NULL;
    return fs_operation_buffer_send(loop,
                                    operation,
                                    fs_endpoint,
                                    reply_endpoint,
                                    FS_IPC_WRITE_REQ,
                                    src,
                                    len,
                                    fd,
                                    len,
                                    out_request_id);
}
wasmos_future_t* wasmos_sys_wasm_fs_close_async(wasmos_sys_event_loop_t* loop,
                                                wasmos_sys_wasm_fs_operation_t* operation,
                                                int32_t fs_endpoint, int32_t reply_endpoint,
                                                int32_t fd, int32_t* out_request_id) {
    if (fs_operation_prepare(operation) != 0)
        return NULL;
    return wasmos_sys_wasm_fs_request_send(loop,
                                           &operation->request,
                                           fs_endpoint,
                                           reply_endpoint,
                                           FS_IPC_CLOSE_REQ,
                                           fd,
                                           0,
                                           0,
                                           0,
                                           out_request_id);
}
wasmos_future_t* wasmos_sys_wasm_fs_unlink_async(wasmos_sys_event_loop_t* loop,
                                                 wasmos_sys_wasm_fs_operation_t* operation,
                                                 int32_t fs_endpoint, int32_t reply_endpoint,
                                                 const char* path, int32_t* out_request_id) {
    if (fs_operation_prepare(operation) != 0)
        return NULL;
    return fs_operation_path_send(
        loop, operation, fs_endpoint, reply_endpoint, FS_IPC_UNLINK_REQ, path, 0, out_request_id);
}
wasmos_future_t* wasmos_sys_wasm_fs_stat_async(wasmos_sys_event_loop_t* loop,
                                               wasmos_sys_wasm_fs_operation_t* operation,
                                               int32_t fs_endpoint, int32_t reply_endpoint,
                                               const char* path, int32_t* out_request_id) {
    if (fs_operation_prepare(operation) != 0)
        return NULL;
    return fs_operation_path_send(
        loop, operation, fs_endpoint, reply_endpoint, FS_IPC_STAT_REQ, path, 0, out_request_id);
}
int32_t wasmos_sys_wasm_fs_operation_finish(wasmos_sys_wasm_fs_operation_t* operation,
                                            void* read_dst, int32_t read_capacity,
                                            wasmos_ipc_message_t* out_reply) {
    const wasmos_ipc_message_t* reply;
    int32_t result;
    int32_t status = 0;
    uintptr_t value = 0;
    if (!operation)
        return WASMOS_ERR_FS_BAD_ARGS;
    reply = wasmos_sys_wasm_fs_request_reply(&operation->request);
    if (out_reply)
        *out_reply = *reply;
    /* A rejected request reports its rejection: a send that failed, or a reply
     * that was no response, leaves no arg0 that means anything. */
    if (wasmos_future_poll(&operation->request.ipc.future, &status, &value) && status < 0) {
        result = status;
    } else {
        result = reply->arg0;
        if (read_dst && result >= 0 && result <= read_capacity && result <= operation->length &&
            operation->has_buffer &&
            wasmos_xfer_buffer_read(operation->buffer_id, read_dst, result, 0) != 0)
            result = WASMOS_ERR_FS_BUFFER;
    }
    fs_operation_release(operation);
    return result;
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
