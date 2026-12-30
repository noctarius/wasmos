/* fs_manager_read_path.c - the outcome of a READ_PATH and its answer.
 * See fs_manager_read_path.h for the contract. */
#include "fs_manager_read_path.h"

#include "wasmos_driver_abi.h"

int32_t fsmgr_read_path_outcome(int32_t type, int32_t r0, int32_t read_cap) {
    if (type != FS_IPC_RESP || r0 < 0) {
        return r0 < 0 ? r0 : WASMOS_ERR_FS_BACKEND_IPC;
    }
    if (r0 > read_cap) {
        return WASMOS_ERR_FS_RANGE;
    }
    return r0;
}

int32_t fsmgr_read_path_answer(const fsmgr_sink_ops_t* ops, fsmgr_reply_sink_t* sink,
                               int32_t outcome) {
    if (outcome >= 0) {
        const uint32_t words[4] = {(uint32_t)outcome, 0u, 0u, 0u};
        return fsmgr_sink_ok(ops, sink, FS_IPC_RESP, words, 0, (uint32_t)outcome);
    }
    return fsmgr_sink_error(ops, sink, outcome);
}
