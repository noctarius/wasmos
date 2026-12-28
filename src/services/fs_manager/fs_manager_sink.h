/* fs_manager_sink.h - where fs-manager's answer to a request goes
 *
 * Every answer fs-manager produces goes to a reply sink, never to a bare
 * (source endpoint, request id) pair (docs/architecture/33-completion-
 * ports.md, "How fs-manager serves channels", "Reply sinks"):
 *  - an IPC sink names the requester's endpoint and the request id it echoes;
 *    the answer is one message (FS_IPC_RESP or the request's own response
 *    type, or FS_IPC_ERROR);
 *  - a channel sink names the request handle ({index, generation}) of a
 *    request taken off a client's channel; the answer is
 *    wasmos_sys_chan_complete, which writes the result per the handle's
 *    target and then the CQ slot;
 *  - a NONE sink is fs-manager's own request: nobody is answered.
 *
 * "The client ended" is the sink's state (`orphaned`), never inferred from an
 * endpoint below 0: an orphaned sink delivers nothing. A channel sink is
 * still completed once, writing nothing, because only `complete` frees its
 * handle and the channel's close acknowledgement waits for its last handle;
 * by the time a sink is orphaned its client's channels are dropped (the
 * hangup reaches the service core first), so that completion writes nothing.
 *
 * An answer is delivered once: answering clears the sink to NONE.
 *
 * Host-buildable: tests/unit/test_fs_manager_sink.c drives it over a stub
 * fsmgr_sink_ops_t and over the channel library. */
#ifndef WASMOS_FS_MANAGER_SINK_H
#define WASMOS_FS_MANAGER_SINK_H

#include <stdint.h>

#include "wasmos/chan.h"

#define FSMGR_SINK_NONE 0u
#define FSMGR_SINK_IPC 1u
#define FSMGR_SINK_CHAN 2u

typedef struct {
    uint8_t kind;                  /* FSMGR_SINK_* */
    uint8_t orphaned;              /* the client ended: deliver nothing */
    int32_t context;               /* the client's context, for both kinds; -1 for NONE */
    int32_t endpoint;              /* IPC: the requester's endpoint */
    int32_t request_id;            /* IPC: echoed */
    wasmos_sys_chan_req_ref_t req; /* CHAN: the request handle */
} fsmgr_reply_sink_t;

/* How a sink reaches IPC and the channel service. `send` is one reply message
 * (fs-manager's retrying send, reply_to_client); `complete` is
 * wasmos_sys_chan_complete on fs-manager's service; `live` is
 * wasmos_sys_chan_req_live. */
typedef struct {
    int32_t (*send)(void* user, int32_t endpoint, int32_t type, int32_t request_id, int32_t a0,
                    int32_t a1, int32_t a2, int32_t a3);
    int32_t (*complete)(void* user, wasmos_sys_chan_req_ref_t ref, int32_t status,
                        const uint32_t reply[4], const void* result, uint32_t length);
    int32_t (*live)(void* user, wasmos_sys_chan_req_ref_t ref);
    void* user;
} fsmgr_sink_ops_t;

fsmgr_reply_sink_t fsmgr_sink_none(void);
fsmgr_reply_sink_t fsmgr_sink_ipc(int32_t endpoint, int32_t request_id, int32_t context);
fsmgr_reply_sink_t fsmgr_sink_chan(wasmos_sys_chan_req_ref_t ref, int32_t context);

/* Whether an answer to `sink` would reach anyone: an IPC sink not orphaned,
 * or a channel sink not orphaned whose handle's channel is still open. */
int fsmgr_sink_live(const fsmgr_sink_ops_t* ops, const fsmgr_reply_sink_t* sink);

/* Answer success: an IPC sink gets `ipc_type` with the four reply words (the
 * result was written into the client's buffer by the caller, or by a backend
 * through fs-manager's reborrow); a channel sink completes with status 0, the
 * reply words, and `result` (`length` bytes; NULL reports `length` bytes a
 * backend placed in the handle's target). Returns 0; the send's code; or the
 * completion's (WASMOS_ERR_CHAN_CLOSED when the channel was dropped and
 * nothing was delivered). An orphaned IPC sink sends nothing and returns
 * WASMOS_ERR_CHAN_CLOSED; a NONE sink returns WASMOS_ERR_CHAN_CLOSED. The sink
 * is NONE afterwards. An `ipc_type` of FS_IPC_ERROR is a relayed refusal, its
 * code in reply[0], and is answered as fsmgr_sink_error with that code. */
int32_t fsmgr_sink_ok(const fsmgr_sink_ops_t* ops, fsmgr_reply_sink_t* sink, int32_t ipc_type,
                      const uint32_t reply[4], const void* result, uint32_t length);

/* Answer a refusal with the negative packed `code`: FS_IPC_ERROR carrying it,
 * or a completion with it as the status and no result. Returns as
 * fsmgr_sink_ok. */
int32_t fsmgr_sink_error(const fsmgr_sink_ops_t* ops, fsmgr_reply_sink_t* sink, int32_t code);

#endif
