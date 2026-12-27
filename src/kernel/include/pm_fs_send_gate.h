#ifndef WASMOS_PM_FS_SEND_GATE_H
#define WASMOS_PM_FS_SEND_GATE_H

#include <stdint.h>

#include "ipc.h"
#include "list.h"

/* The process manager's send gate in front of one of its fs-manager reply
 * endpoints, fs_reply_endpoint or fs_ctrl_endpoint, each with a gate of its
 * own (docs/architecture/33-completion-ports.md, "The Process Manager").
 *
 * A request sent from the endpoint holds a PLACE until fs-manager's answer to
 * it arrives there, and at most PM_FS_SEND_GATE_PLACES places are held at once,
 * so the answers outstanding never exceed what the endpoint's queue holds.
 *
 * - A place is freed only by an answer whose request id matches a request
 *   outstanding on that endpoint, a late answer included. A hangup, or a
 *   message matching nothing outstanding (an answer already counted), frees
 *   nothing. Neither does a path job's step deadline or its drop: the request
 *   is still outstanding at fs-manager, and fs-manager answers every request
 *   of the process manager within its own deadline.
 *   TODO(#1087): an answer fs-manager's reply_to_client gives up on (its
 *   bounded retry spent while the process manager is parked in another
 *   receive) is lost, and its place stays held until fs-manager ends.
 * - Every place is freed when fs-manager ends: its endpoint changes, or the
 *   hangup of the context that owns it arrives. No answer can come then.
 * - A request finding every place held, or senders already waiting, waits in
 *   a FIFO (pm_fs_send_gate_request) and is released in order as places free
 *   (pm_fs_send_gate_next). A waiter holds no place; one that gives up leaves
 *   the FIFO (pm_fs_send_gate_leave).
 * - A message that must go at once or not at all is sent only when a place is
 *   free and nobody waits, and is otherwise dropped, never queued
 *   (pm_fs_send_gate_try_owed, pm_fs_send_gate_try_plain).
 *
 * Requests go out with ipc_kernel_send_owed, which a full fs-manager queue
 * never refuses; pm_fs_send_gate_try_plain alone uses ipc_send_from, for
 * FSMGR_IPC_CLONE_CWD_REQ, which must reach fs-manager before the child it
 * names runs.
 *
 * Unlocked: the process manager touches its gates only from its own context. */

/* Places per endpoint: the depth an ordinary sender sees at that endpoint. */
#define PM_FS_SEND_GATE_PLACES IPC_QUEUE_DEPTH

/* pm_fs_send_gate_request: the request waits in the FIFO; nothing was sent. */
#define PM_FS_SEND_GATE_WAITING 1

typedef struct {
    /* Request ids holding a place, outstanding_count of them. */
    uint32_t outstanding[PM_FS_SEND_GATE_PLACES];
    uint32_t outstanding_count;
    /* Places promised to waiters pm_fs_send_gate_next released and that have
     * not sent yet; counted as held, so a released waiter keeps its place. */
    uint32_t released_count;
    /* The fs-manager endpoint and its owner context the outstanding requests
     * went to (pm_fs_send_gate_peer); 0 / IPC_ENDPOINT_NONE before the first. */
    uint32_t peer_endpoint;
    uint32_t peer_context;
    /* pm_fs_send_gate_waiter_t, oldest first by `seq`. */
    list_t waiters;
    uint64_t next_seq;
} pm_fs_send_gate_t;

/* Returns 0, or WASMOS_NOMEM when the FIFO cannot be set up. */
int pm_fs_send_gate_init(pm_fs_send_gate_t* gate);
void pm_fs_send_gate_destroy(pm_fs_send_gate_t* gate);

/* Names the fs-manager the gate's requests go to: its endpoint and the context
 * that owns it now (0 when it has none). A peer other than the recorded one
 * means fs-manager ended, and frees every place. The caller names it before
 * each send and on every pass of its run loop. */
void pm_fs_send_gate_peer(pm_fs_send_gate_t* gate, uint32_t endpoint, uint32_t context);

/* 1 when `msg` is the peer's to act on: a kernel hangup (judged by the
 * context it names), or a message whose source is the peer's endpoint. Any
 * context can send to the process manager's reply and control endpoints and
 * the request ids are sequential, so a message from any other source is a
 * stranger's: it answers nothing and frees nothing. */
int pm_fs_send_gate_from_peer(const pm_fs_send_gate_t* gate, const ipc_message_t* msg);

/* Offers a message received on the gate's endpoint. An answer from the peer
 * (pm_fs_send_gate_from_peer) whose request id matches an outstanding request
 * frees that place; the hangup of the peer's context frees every place;
 * anything else frees nothing. Returns the places freed. */
uint32_t pm_fs_send_gate_received(pm_fs_send_gate_t* gate, const ipc_message_t* msg);

/* Sends request `msg` to `destination` with ipc_kernel_send_owed when a place
 * is free and nobody waits, and records msg->request_id as holding a place.
 * Otherwise appends `waiter` to the FIFO, unless it waits there already, and
 * sends nothing. Returns 0 when sent; PM_FS_SEND_GATE_WAITING when waiting;
 * WASMOS_NOMEM when the FIFO entry cannot be allocated; or the send's refusal
 * (ipc_kernel_send_owed), which holds no place and queues nothing. */
int pm_fs_send_gate_request(pm_fs_send_gate_t* gate, void* waiter, uint32_t destination,
                            const ipc_message_t* msg);

/* The oldest waiter, taken out of the FIFO, when a place is free for it; NULL
 * otherwise. The place is kept for it: the caller sends that waiter's request
 * with pm_fs_send_gate_send_released before it asks for the next one. */
void* pm_fs_send_gate_next(pm_fs_send_gate_t* gate);

/* Sends the request of a waiter pm_fs_send_gate_next released, in the place
 * kept for it, with ipc_kernel_send_owed. Returns 0 when sent and holding the
 * place; the send's refusal, which frees the place again; or WASMOS_FULL when
 * no place was kept. */
int pm_fs_send_gate_send_released(pm_fs_send_gate_t* gate, uint32_t destination,
                                  const ipc_message_t* msg);

/* Takes `waiter` out of the FIFO. It held no place, so none is freed. A waiter
 * that is not in the FIFO is ignored. */
void pm_fs_send_gate_leave(pm_fs_send_gate_t* gate, void* waiter);

/* Sends `msg` at once with ipc_kernel_send_owed when a place is free and nobody
 * waits, and records msg->request_id as holding a place; never queues. Returns
 * 0 when sent; WASMOS_FULL when no place is free or senders wait (nothing was
 * sent); or the send's refusal, which holds no place. */
int pm_fs_send_gate_try_owed(pm_fs_send_gate_t* gate, uint32_t destination,
                             const ipc_message_t* msg);

/* pm_fs_send_gate_try_owed with a plain ipc_send_from as `sender_context`. */
int pm_fs_send_gate_try_plain(pm_fs_send_gate_t* gate, uint32_t sender_context,
                              uint32_t destination, const ipc_message_t* msg);

/* Places held: requests outstanding, plus places kept for released waiters. */
uint32_t pm_fs_send_gate_held(const pm_fs_send_gate_t* gate);

/* Waiters in the FIFO. */
uint32_t pm_fs_send_gate_waiting(pm_fs_send_gate_t* gate);

#endif
