/* process_manager_reply.c - the process manager's reserved replies
 * (docs/architecture/09-process-and-ipc.md, "Reserved Replies").
 *
 * Every request the PM answers is answered through a reply the kernel reserved
 * when the run loop took the request (ipc_reply_reserve), so a client whose
 * endpoint is full when the answer is ready still receives it, behind
 * everything queued before it. A handler that answers at once posts through
 * g_pm.reply (pm_reply); one that answers later moves the reservation into the
 * record that will answer (pm_reply_take) and posts through that
 * (pm_reply_to). A record dropped without an answer gives the reservation up
 * (pm_reply_drop).
 *
 * Everything here runs on the PM's own context, like the rest of g_pm. */
#include "process_manager_internal.h"
#include "klog.h"

int pm_reply_reserve(uint32_t server, const ipc_message_t* request, ipc_owed_t** out) {
    *out = 0;
    int rc = ipc_reply_reserve(request->source, server, request->request_id, out);
    if (rc == IPC_OK) {
        return 0;
    }
    /* No record, no request: the caller answers REPLY_RESERVE and performs
     * nothing. Any other refusal means the source is no live message endpoint,
     * so nobody can be answered and the request is handled without one. */
    return rc == IPC_ERR_FULL ? WASMOS_ERR_PROC_PM_REPLY_RESERVE : 0;
}

int pm_reply_to(uint32_t pm_context_id, ipc_owed_t** reply, const ipc_message_t* resp) {
    if (*reply) {
        ipc_reply_post(*reply, resp->type, resp->arg0, resp->arg1, resp->arg2, resp->arg3);
        *reply = 0;
        return 0;
    }
    /* Unreserved: a request whose source was already gone when it was taken,
     * one the PM refused for want of a reservation, or a test seam's. */
    return ipc_send_from(pm_context_id, resp->destination, resp) == IPC_OK
               ? 0
               : WASMOS_ERR_PROC_PM_REPLY_SEND;
}

int pm_reply(uint32_t pm_context_id, const ipc_message_t* resp) {
    return pm_reply_to(pm_context_id, &g_pm.reply, resp);
}

ipc_owed_t* pm_reply_take(void) {
    ipc_owed_t* reply = g_pm.reply;
    g_pm.reply = 0;
    return reply;
}

void pm_reply_drop(ipc_owed_t** reply) {
    ipc_owed_cancel(*reply);
    *reply = 0;
}

void pm_reply_unreserved(uint32_t pm_context_id, uint32_t server, const ipc_message_t* request,
                         uint32_t error_type) {
    ipc_message_t resp;
    resp.type = error_type;
    resp.source = server;
    resp.destination = request->source;
    resp.request_id = request->request_id;
    resp.arg0 = request->type;
    resp.arg1 = (uint32_t)WASMOS_ERR_PROC_PM_REPLY_RESERVE;
    resp.arg2 = 0;
    resp.arg3 = 0;
    if (ipc_send_from(pm_context_id, request->source, &resp) != IPC_OK) {
        klog_printf("[pm] no memory to reserve a reply, and the refusal of request 0x%x "
                    "id=%u met a full queue at endpoint %u\n",
                    (unsigned)request->type,
                    (unsigned)request->request_id,
                    (unsigned)request->source);
    }
}
