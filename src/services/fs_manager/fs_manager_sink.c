/* fs_manager_sink.c - where fs-manager's answer to a request goes.
 * See fs_manager_sink.h for the contract. */
#include "fs_manager_sink.h"

#include "wasmos_driver_abi.h"

fsmgr_reply_sink_t fsmgr_sink_none(void) {
    fsmgr_reply_sink_t s;
    s.kind = FSMGR_SINK_NONE;
    s.orphaned = 0;
    s.context = -1;
    s.endpoint = -1;
    s.request_id = 0;
    s.req.index = 0;
    s.req.generation = 0;
    return s;
}

fsmgr_reply_sink_t fsmgr_sink_ipc(int32_t endpoint, int32_t request_id, int32_t context) {
    fsmgr_reply_sink_t s = fsmgr_sink_none();
    s.kind = FSMGR_SINK_IPC;
    s.context = context;
    s.endpoint = endpoint;
    s.request_id = request_id;
    return s;
}

fsmgr_reply_sink_t fsmgr_sink_chan(wasmos_sys_chan_req_ref_t ref, int32_t context) {
    fsmgr_reply_sink_t s = fsmgr_sink_none();
    s.kind = FSMGR_SINK_CHAN;
    s.context = context;
    s.req = ref;
    return s;
}

int fsmgr_sink_live(const fsmgr_sink_ops_t* ops, const fsmgr_reply_sink_t* sink) {
    if (!sink || sink->orphaned) {
        return 0;
    }
    if (sink->kind == FSMGR_SINK_IPC) {
        return sink->endpoint >= 0;
    }
    if (sink->kind == FSMGR_SINK_CHAN) {
        return ops && ops->live && ops->live(ops->user, sink->req) == 1;
    }
    return 0;
}

static int32_t sink_deliver(const fsmgr_sink_ops_t* ops, fsmgr_reply_sink_t* sink, int32_t status,
                            int32_t ipc_type, const uint32_t reply[4], const void* result,
                            uint32_t length) {
    static const uint32_t k_zero[4] = {0, 0, 0, 0};
    const fsmgr_reply_sink_t s = *sink;
    const uint32_t* r = reply ? reply : k_zero;
    *sink = fsmgr_sink_none();
    if (s.kind == FSMGR_SINK_CHAN) {
        /* Completed even when orphaned: complete frees the handle, and on the
         * dropped channel of an ended client it writes nothing. */
        if (!ops || !ops->complete) {
            return WASMOS_ERR_CHAN_CLOSED;
        }
        return ops->complete(ops->user, s.req, status, r, status == 0 ? result : 0,
                             status == 0 ? length : 0u);
    }
    if (s.kind != FSMGR_SINK_IPC || s.orphaned || s.endpoint < 0 || !ops || !ops->send) {
        return WASMOS_ERR_CHAN_CLOSED;
    }
    if (status != 0) {
        return ops->send(ops->user, s.endpoint, FS_IPC_ERROR, s.request_id, status, 0, 0, 0);
    }
    return ops->send(ops->user,
                     s.endpoint,
                     ipc_type,
                     s.request_id,
                     (int32_t)r[0],
                     (int32_t)r[1],
                     (int32_t)r[2],
                     (int32_t)r[3]);
}

int32_t fsmgr_sink_ok(const fsmgr_sink_ops_t* ops, fsmgr_reply_sink_t* sink, int32_t ipc_type,
                      const uint32_t reply[4], const void* result, uint32_t length) {
    if (!sink) {
        return WASMOS_ERR_CHAN_CLOSED;
    }
    if (ipc_type == FS_IPC_ERROR) {
        const int32_t code = reply ? (int32_t)reply[0] : 0;
        return sink_deliver(
            ops, sink, code < 0 ? code : WASMOS_ERR_FS_BACKEND_IPC, FS_IPC_ERROR, 0, 0, 0u);
    }
    return sink_deliver(ops, sink, 0, ipc_type, reply, result, length);
}

int32_t fsmgr_sink_error(const fsmgr_sink_ops_t* ops, fsmgr_reply_sink_t* sink, int32_t code) {
    if (!sink) {
        return WASMOS_ERR_CHAN_CLOSED;
    }
    return sink_deliver(ops, sink, code, FS_IPC_ERROR, 0, 0, 0u);
}
