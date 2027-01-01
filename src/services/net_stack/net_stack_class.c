/* net_stack_class.c - net-stack's class requests to PM; contract in
 * net_stack_class.h. */
#include "net_stack_class.h"

/* Bytes of a request's buffer: the class name on the way in, a lookup's
 * svc_class_entry_t on the way back. */
#define NET_STACK_CLASS_BUFFER_BYTES                                                               \
    (WASMOS_SVC_CLASS_MAX > sizeof(svc_class_entry_t) ? WASMOS_SVC_CLASS_MAX                       \
                                                      : (uint32_t)sizeof(svc_class_entry_t))

void net_stack_class_done(net_stack_class_req_t* req, wasmos_driver_api_t* api) {
    req->pending = 0u;
    if (req->buffer_id != 0u && api != NULL && api->xfer_buffer_release != NULL) {
        (void)api->xfer_buffer_release(req->buffer_id);
    }
    req->buffer_id = 0u;
    req->buffer = NULL;
}

int32_t net_stack_class_send(net_stack_class_req_t* req, wasmos_driver_api_t* api,
                             wasmos_sys_native_event_loop_t* loop, uint32_t pm_ep,
                             uint32_t source_ep, uint32_t opcode, uint32_t subscriber_ep,
                             const char* name,
                             void (*on_reply)(void* user, const nd_ipc_message_t* reply)) {
    uint32_t len = 0u;
    int32_t rc;
    if (req == NULL || api == NULL || api->xfer_buffer_acquire == NULL || name == NULL ||
        on_reply == NULL ||
        (opcode != SVC_IPC_SUBSCRIBE_CLASS_REQ && opcode != SVC_IPC_LOOKUP_CLASS_REQ)) {
        return WASMOS_INVAL;
    }
    if (req->pending || req->buffer_id != 0u) {
        return WASMOS_AGAIN;
    }
    while (name[len] != '\0') {
        if (++len >= WASMOS_SVC_CLASS_MAX) {
            return WASMOS_INVAL;
        }
    }
    req->buffer = (uint8_t*)api->xfer_buffer_acquire(
        ND_BUFFER_KIND_XFER, NET_STACK_CLASS_BUFFER_BYTES, &req->buffer_id);
    if (req->buffer == NULL) {
        req->buffer_id = 0u;
        return WASMOS_NOMEM;
    }
    __builtin_memcpy(req->buffer, name, len + 1u);
    if (opcode == SVC_IPC_SUBSCRIBE_CLASS_REQ) {
        rc = wasmos_sys_native_intent_send(loop,
                                           pm_ep,
                                           source_ep,
                                           opcode,
                                           subscriber_ep,
                                           req->buffer_id,
                                           0u,
                                           0u,
                                           on_reply,
                                           NULL,
                                           NULL);
    } else {
        rc = wasmos_sys_native_intent_send(
            loop, pm_ep, source_ep, opcode, req->buffer_id, 1u, 0u, 0u, on_reply, NULL, NULL);
    }
    if (rc != 0) {
        /* Nothing is pending: hold nothing, so the next send starts afresh. */
        net_stack_class_done(req, api);
        return rc;
    }
    req->pending = 1u;
    return 0;
}
