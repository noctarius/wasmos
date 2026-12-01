#include "hostcall_ipc_info.h"

#include "ipc.h"
#include "process.h"
#include "wasmos_status.h"

int32_t hostcall_ipc_endpoint_next(uint32_t after, uint32_t pid,
                                   hostcall_ipc_endpoint_info_t* out) {
    uint32_t context_id = 0;
    ipc_endpoint_info_t info;

    if (pid != 0) {
        process_t* proc = process_get(pid);
        if (!proc || proc->context_id == 0) {
            return WASMOS_ERR_KERNEL_NO_SUCH_PROCESS;
        }
        context_id = proc->context_id;
    }
    if (ipc_endpoint_info_next(after, context_id, pid == 0, &info) != IPC_OK) {
        return WASMOS_NOENT;
    }
    process_t* owner = info.owner_context_id ? process_find_by_context(info.owner_context_id) : 0;
    out->id = info.id;
    out->owner_pid = owner ? owner->pid : 0u;
    out->type = info.type;
    out->queued = info.queued;
    out->notify_count = info.notify_count;
    out->waiters = info.waiters;
    out->watched = info.watched;
    out->contact_count = info.contact_count;
    out->refused_count = info.refused_count;
    out->pending_hangups = info.pending_hangups;
    return WASMOS_OK;
}

int32_t hostcall_ipc_endpoint_contacts(uint32_t endpoint, uint32_t start, uint32_t* out,
                                       uint32_t cap) {
    /* Copied through a stack bounce in chunks: the endpoint's lock is a
     * spinlock, and a store into guest memory may fault. */
    uint32_t bounce[32];
    uint32_t done = 0;
    uint32_t total = 0;

    for (;;) {
        uint32_t want = cap - done;
        uint32_t copied = 0;
        if (want > (uint32_t)(sizeof(bounce) / sizeof(bounce[0]))) {
            want = (uint32_t)(sizeof(bounce) / sizeof(bounce[0]));
        }
        if (ipc_endpoint_contacts(endpoint, start + done, bounce, want, &copied, &total) !=
            IPC_OK) {
            return WASMOS_NOENT;
        }
        for (uint32_t i = 0; i < copied; ++i) {
            out[done + i] = bounce[i];
        }
        done += copied;
        if (copied < want || done >= cap) {
            break;
        }
    }
    return (int32_t)total;
}
