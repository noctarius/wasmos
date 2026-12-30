/* fs_manager_read_path.h - the outcome of a READ_PATH and its answer
 *
 * FS_IPC_READ_PATH_REQ is one record of three steps, an open, a read and a
 * close (docs/architecture/18-filesystem-stack.md, "Structural Invariants",
 * 4). The READ's answer is the outcome; the close changes nothing about it;
 * the client is answered with it once the close is (abi/opcodes.yaml,
 * FS_IPC_READ_PATH_REQ: reply[0] the bytes returned).
 *
 * Host-buildable: tests/unit/test_fs_manager_read_path.c drives it over a stub
 * fsmgr_sink_ops_t. */
#ifndef WASMOS_FS_MANAGER_READ_PATH_H
#define WASMOS_FS_MANAGER_READ_PATH_H

#include <stdint.h>

#include "fs_manager_sink.h"

/* The outcome of a READ_PATH's READ from its answer: `type` FS_IPC_RESP with
 * the bytes read in `r0`, or FS_IPC_ERROR with the packed code in `r0`.
 * Returns the bytes read, 0 to `read_cap` (0 for an empty file), or a
 * negative packed code: the backend's own, WASMOS_ERR_FS_BACKEND_IPC for an
 * answer that is neither, and WASMOS_ERR_FS_RANGE for a count past the
 * requested capacity. */
int32_t fsmgr_read_path_outcome(int32_t type, int32_t r0, int32_t read_cap);

/* Answer a READ_PATH with `outcome` (fsmgr_read_path_outcome, or the code its
 * read could not be sent with): for a count, 0 included, FS_IPC_RESP with the
 * bytes in reply[0], and on a channel that many bytes of the request's target;
 * for a negative code, a refusal with it. Returns as fsmgr_sink_ok. */
int32_t fsmgr_read_path_answer(const fsmgr_sink_ops_t* ops, fsmgr_reply_sink_t* sink,
                               int32_t outcome);

#endif
