#ifndef WASMOS_IPC_H
#define WASMOS_IPC_H

#include <stdint.h>

#include "wasmos_status.h" /* generated transport axis; see the asserts below */

/*
 * Kernel IPC transport.
 *
 * LOCK ORDER, file-wide and mandatory for anything reaching into ipc.c:
 *   g_select_table_lock -> g_endpoint_table_lock -> ep->lock -> an event lock
 *   (ep->event.lock, or sel->event.lock via poll_notify -> ipc_select_signal).
 * No two endpoint locks are ever held at once, which is why the send path
 * checks the sender's ownership through the table lock alone.
 *
 * BLOCKING. Everything here returns immediately except ipc_recv_blocking_for,
 * ipc_endpoint_wait_for, ipc_select_wait and ipc_select_recv, which park the
 * calling thread through sched_event_wait. A parked caller may resume
 * spuriously and must loop.
 */

/* Messages an endpoint can hold before ipc_send_from starts refusing with
 * IPC_ERR_FULL. There is no backpressure short of that: the sender is never
 * blocked, so a slow receiver turns into dropped sends at its peers. */
#define IPC_QUEUE_DEPTH 32
/* Ring slots actually allocated. The extra one is filled only by owed kernel
 * messages (ipc_owed_t: hangups, watched-spawn events, reserved replies), so
 * they reach even an endpoint whose ordinary depth is exhausted. Owed messages
 * beyond that one slot wait on the endpoint in kernel memory reserved when they
 * became owed, and move into the ring as the receiver drains it; none is ever
 * refused. Kept as a separate constant so IPC_QUEUE_DEPTH remains what it says:
 * the depth a sender sees. */
#define IPC_QUEUE_SLOTS (IPC_QUEUE_DEPTH + 1u)
/* Reserved replies (ipc_reply_reserve) one message endpoint may be owed that
 * have not entered its ring: replies the server still holds for requests it
 * answers later, and posted replies waiting on the endpoint's pending list. A
 * request to an endpoint marked with ipc_endpoint_reserve_replies from a source
 * owed this many is refused with IPC_ERR_FULL, so a client cannot grow kernel
 * memory without limit by asking without draining
 * (docs/architecture/09-process-and-ipc.md, "Reserved Replies"). */
#define IPC_REPLIES_OWED_MAX 32u
/* Endpoints per kmem chunk of the endpoint table. A growth granularity, not a
 * ceiling -- see IPC_ENDPOINT_PER_CONTEXT_MAX for the actual bound. */
#define IPC_ENDPOINT_TABLE_CHUNK 16u
/* The kernel's own context id. Passing it as the sender/receiver context
 * bypasses every ownership check, so it must never be used on behalf of a
 * guest; pass that guest's context id instead. */
#define IPC_CONTEXT_KERNEL 0u
/* Reserved id meaning "no endpoint". Never allocated, and rejected by every
 * lookup, so it is safe as an uninitialised value. */
#define IPC_ENDPOINT_NONE ((uint32_t)~0u)
/* Endpoints one select set may watch. A fixed array in the set, so a ninth
 * distinct endpoint is refused with IPC_ERR_FULL (re-adding one already watched
 * is not, and stays a no-op even on a full set). */
#define IPC_SELECT_EPS_MAX 8u

/*
 * Each code names ONE failure. A single code covering a NULL argument, a
 * non-existent endpoint and an operation applied to the wrong endpoint type
 * leaves the caller unable to tell a bug in its own code from a dead peer from
 * a type mismatch, and so with no basis for deciding whether to retry,
 * re-resolve, or give up. Values are the generated transport axis (see the
 * assertions below).
 */
typedef enum {
    IPC_OK = 0,
    IPC_EMPTY = 1,            /* nothing queued / no signal pending; not an error */
    IPC_ERR_INVALID = -1,     /* malformed argument: NULL pointer, zero count */
    IPC_ERR_PERM = -2,        /* the caller does not own what it named */
    IPC_ERR_FULL = -3,        /* resource exhausted: queue, table, or watch slots */
    IPC_ERR_NOENT = -4,       /* no such endpoint or select set */
    IPC_ERR_TIMEOUT = -5,     /* a bounded wait elapsed without becoming ready */
    IPC_ERR_UNSUPPORTED = -7, /* wrong endpoint type for this operation */
    IPC_ERR_PEER_GONE = -8    /* the endpoint was destroyed while the caller waited on it */
} ipc_result_t;

/*
 * ipc_result_t predates the generated transport axis and is one of the two
 * taxonomies still to be folded into it (see
 * docs/architecture/34-abi-idl-and-error-model.md: the axis exists to
 * consolidate "today's scattered IPC_ERR_* / PROC_PM_ERR_* fragments", and
 * abi/errors.yaml already annotates FULL as "legacy IPC_ERR_FULL").
 *
 * Until that migration lands, the values coincide by intent rather than by
 * accident, and these assertions say so: anything that reads an ipc_result_t
 * through the generated vocabulary — wasmos_status_str(), a peer decoding a
 * reply — stays correct, and a drift in either definition breaks the build
 * rather than a decoder somewhere downstream.
 *
 * IPC_EMPTY has no counterpart: the transport axis is negative-on-error with
 * no "nothing was waiting" value, so it is deliberately absent below.
 */
_Static_assert((int)IPC_OK == (int)WASMOS_OK, "IPC_OK must match the transport axis");
_Static_assert((int)IPC_ERR_INVALID == (int)WASMOS_INVAL,
               "IPC_ERR_INVALID must match WASMOS_INVAL");
_Static_assert((int)IPC_ERR_PERM == (int)WASMOS_DENIED, "IPC_ERR_PERM must match WASMOS_DENIED");
_Static_assert((int)IPC_ERR_FULL == (int)WASMOS_FULL, "IPC_ERR_FULL must match WASMOS_FULL");
_Static_assert((int)IPC_ERR_NOENT == (int)WASMOS_NOENT, "IPC_ERR_NOENT must match WASMOS_NOENT");
_Static_assert((int)IPC_ERR_TIMEOUT == (int)WASMOS_TIMEOUT,
               "IPC_ERR_TIMEOUT must match WASMOS_TIMEOUT");
_Static_assert((int)IPC_ERR_UNSUPPORTED == (int)WASMOS_UNSUPPORTED,
               "IPC_ERR_UNSUPPORTED must match WASMOS_UNSUPPORTED");
_Static_assert((int)IPC_ERR_PEER_GONE == (int)WASMOS_PEER_GONE,
               "IPC_ERR_PEER_GONE must match WASMOS_PEER_GONE");

/* An endpoint's type is fixed at creation and selects which half of the API
 * applies to it. MESSAGE endpoints carry ipc_message_t payloads through
 * send/recv and may be sent to by any context. NOTIFICATION endpoints carry
 * only a counter through notify/take/wait, and only their owner, the kernel,
 * or a context the owner granted (ipc_notify_grant) may raise one. Applying the
 * wrong half returns IPC_ERR_UNSUPPORTED. */
typedef enum {
    IPC_ENDPOINT_TYPE_MESSAGE = 0,
    IPC_ENDPOINT_TYPE_NOTIFICATION = 1
} ipc_endpoint_type_t;

/* The entire message: 32 bytes, copied by value into and out of the queue, with
 * no out-of-line payload. Anything larger travels in a transfer buffer whose id
 * is carried in one of the args.
 *
 * `type` is the protocol opcode (abi/opcodes.yaml). `source` is the endpoint a
 * reply should be sent to and is verified against the sender's context by
 * ipc_send_from -- a non-kernel sender cannot name an endpoint it does not own.
 * `destination` is OVERWRITTEN by the send with the endpoint actually delivered
 * to, so a receiver can trust it. `request_id` correlates a reply with its
 * request; the remaining four words are opcode-specific. */
typedef struct {
    uint32_t type;
    uint32_t source;
    uint32_t destination;
    uint32_t request_id;
    uint32_t arg0;
    uint32_t arg1;
    uint32_t arg2;
    uint32_t arg3;
} ipc_message_t;

/* Create the endpoint and select tables. Panics if either cannot be
 * initialised, since nothing in the system works without them. Call once,
 * early, before any endpoint is created. */
void ipc_init(void);
/* Create a MESSAGE / NOTIFICATION endpoint owned by owner_context_id and return
 * its id in *out_endpoint. Both kinds come from the same table and share one
 * per-context quota, so asking for a notification does not buy a second
 * allowance. Returns IPC_OK, IPC_ERR_INVALID for a NULL out pointer, or
 * IPC_ERR_FULL at the quota or when the table cannot grow. */
int ipc_endpoint_create(uint32_t owner_context_id, uint32_t* out_endpoint);
int ipc_notification_create(uint32_t owner_context_id, uint32_t* out_endpoint);
/* Owning context of an endpoint, for either kind. Returns IPC_OK,
 * IPC_ERR_NOENT if no such endpoint exists, or IPC_ERR_INVALID for a NULL out
 * pointer. The workhorse of PM-side authorisation: "who owns the endpoint this
 * request claims as its source?". */
int ipc_endpoint_owner(uint32_t endpoint, uint32_t* out_owner_context_id);
/* A snapshot of one endpoint for diagnostics (lsipc). Every field is read under
 * the endpoint's lock, so the record is consistent with itself, and stale once
 * the lock is dropped.
 *
 * queued: messages in the ring, hangups in the reserved slot included.
 * notify_count: a notification endpoint's counter; 0 for a message endpoint.
 * waiters: threads blocked in a receive on it.
 * watched: 1 when a select set watches it.
 * contact_count: destinations its teardown will send a hangup to.
 * refused_count: sends it refused because its queue was full.
 * pending_hangups: owed messages (ipc_owed_t: hangups and the rest) that wait
 * for room in its ring. */
typedef struct {
    uint32_t id;
    uint32_t owner_context_id;
    uint32_t type;
    uint32_t queued;
    uint32_t notify_count;
    uint32_t waiters;
    uint32_t watched;
    uint32_t contact_count;
    uint32_t refused_count;
    uint32_t pending_hangups;
} ipc_endpoint_info_t;
/* Snapshot `endpoint`. Returns IPC_OK, IPC_ERR_NOENT when it does not exist, or
 * IPC_ERR_INVALID for a NULL out pointer. */
int ipc_endpoint_info(uint32_t endpoint, ipc_endpoint_info_t* out);
/* Snapshot the live endpoint with the smallest id greater than `after`, owned
 * by `owner_context_id`, or by anyone when `any_owner` is set. Walking with
 * `after` = the previous record's id visits each endpoint that lives through
 * the walk exactly once, in id order. Returns IPC_OK, IPC_ERR_NOENT past the
 * last one, or IPC_ERR_INVALID for a NULL out pointer. One call walks the whole
 * table under its lock. */
int ipc_endpoint_info_next(uint32_t after, uint32_t owner_context_id, int any_owner,
                           ipc_endpoint_info_t* out);
/* Copy up to `cap` of the destinations `endpoint` owes a hangup to, skipping the
 * first `start`, into `out`, and report how many there are in *out_total.
 * *out_copied receives the number copied. The list is unordered and changes
 * with every first send to a new peer and every release, so paging through it
 * is a best-effort view. Returns IPC_OK, IPC_ERR_NOENT, or IPC_ERR_INVALID. */
int ipc_endpoint_contacts(uint32_t endpoint, uint32_t start, uint32_t* out, uint32_t cap,
                          uint32_t* out_copied, uint32_t* out_total);
/* Print what this endpoint refused (if anything) and the last `want` messages it
 * delivered, newest first.  These
 * need no trace ring: the endpoint's queue array already holds them, because
 * receiving advances the head without clearing the slot.  Per endpoint, so a
 * quiet one keeps its own history however long the rest of the system talks.
 * For the NMI diagnostic path: takes no locks and tolerates a torn read. */
void ipc_diag_dump_endpoint_history(uint32_t endpoint, uint32_t want);

/* Resolves an endpoint id to a service name, or NULL for a private endpoint.
 * Passed in rather than called directly so this layer keeps no dependency on the
 * process manager. */
typedef const char* (*ipc_diag_name_fn)(uint32_t endpoint);

/* Print, for every endpoint that has one in its history, the newest message sent
 * FROM `source_endpoint` -- naming each peer that received a request from it and
 * how far back.
 *
 * This is the answer to "who owes this thread a reply". A thread blocked on its
 * own private endpoint has an EMPTY history by definition: nothing ever arrived,
 * which is the complaint, not the evidence. What it sent is recorded only in the
 * receiver's queue, and nothing indexes messages by sender -- so the sender's
 * side is recovered by scanning the receivers.
 *
 * Cost is paid entirely by the reader: a scan of every endpoint's 32-slot ring,
 * run once on a machine that has already stopped, so the send path keeps no
 * bookkeeping for it. For the NMI diagnostic path: takes no locks and tolerates
 * a torn read. */
void ipc_diag_dump_requests_from(uint32_t source_endpoint, ipc_diag_name_fn name_of);

/* ipc_diag_wait_info's return values: which kind of object a blocked thread's
 * event belongs to. */
#define IPC_DIAG_WAIT_ENDPOINT 0
#define IPC_DIAG_WAIT_SELECT 1

/* Describe the wait a blocked thread is in, from its sched_event_t alone and
 * WITHOUT taking any lock -- it is called from the NMI diagnostic path, where a
 * lock may be held by a CPU that will never release it.  See the definition in
 * ipc.c for the fields; returns IPC_DIAG_WAIT_ENDPOINT, IPC_DIAG_WAIT_SELECT,
 * or -1 for any other kind of wait.  Values are read racily by design. */
int ipc_diag_wait_info(const void* event, uint32_t* out_id, uint32_t* out_count,
                       uint32_t* out_owner, uint32_t watch_max, uint32_t* out_watch_ids,
                       uint32_t* out_watch_counts, uint32_t* out_watched);

/* Queued message count. A snapshot taken under the endpoint lock and stale as
 * soon as it is returned. Returns IPC_OK / IPC_ERR_NOENT / IPC_ERR_INVALID. */
int ipc_endpoint_count(uint32_t endpoint, uint32_t* out_count);
/*
 * Enqueue a copy of *message on a MESSAGE endpoint and wake one waiter plus any
 * select sets watching it. Never blocks and never overwrites: a full queue is
 * refused with IPC_ERR_FULL and the caller decides what to do. So is a
 * non-kernel request -- a type the endpoint's ipc_reply_request_fn answers -- to
 * an endpoint marked with ipc_endpoint_reserve_replies from a source already
 * owed IPC_REPLIES_OWED_MAX reserved replies. Replies held by the server count
 * until it posts them, so the source drops below the bound as posted replies
 * reach its ring (it drains its endpoint) and as held ones are answered. Either
 * refusal is counted on the refusing endpoint.
 *
 * Any context may send to any message endpoint -- send is the one operation
 * without an owner check. What IS checked is message->source: a non-kernel
 * sender must own it, else IPC_ERR_PERM. Also IPC_ERR_INVALID for a NULL
 * message, IPC_ERR_NOENT for an unknown endpoint, IPC_ERR_UNSUPPORTED for a
 * notification endpoint.
 */
int ipc_send_from(uint32_t sender_context_id, uint32_t endpoint, const ipc_message_t* message);
/* Non-blocking dequeue: IPC_OK with *out_message filled, or IPC_EMPTY when the
 * queue is empty. Only the endpoint's owner may receive from it. */
int ipc_recv_for(uint32_t receiver_context_id, uint32_t endpoint, ipc_message_t* out_message);
/*
 * ipc_recv_blocking_for — like ipc_recv_for but blocks via sched_event_wait.
 * Use for callers that want to sleep until a message arrives (e.g. WASM host
 * ipc_recv, kernel_init_runtime).
 * On spurious wake returns IPC_EMPTY; caller should retry.
 * Waits without a timeout, so a caller that is never sent to never returns.
 * Also returns IPC_ERR_PEER_GONE if the endpoint was destroyed while parked --
 * distinct from IPC_ERR_NOENT, because the handle WAS valid at the block.
 */
int ipc_recv_blocking_for(uint32_t receiver_context_id, uint32_t endpoint,
                          ipc_message_t* out_message);
/* Raise a NOTIFICATION endpoint's counter by one and signal any select set
 * watching it. Unlike a message send it is permitted only to the endpoint's
 * owner, IPC_CONTEXT_KERNEL, or a context the owner granted with
 * ipc_notify_grant (IPC_ERR_PERM otherwise). The counter SATURATES at
 * UINT32_MAX rather than wrapping, so notifications past that point are
 * silently coalesced instead of being read as zero: a raise allocates nothing
 * and is never refused for room. Never blocks. IPC_ERR_NOENT for an unknown
 * endpoint, IPC_ERR_UNSUPPORTED for a message endpoint. */
int ipc_notify_from(uint32_t sender_context_id, uint32_t endpoint);
/* Grants a notification endpoint keeps besides its owner's: a quota against a
 * runaway owner, like IPC_ENDPOINT_PER_CONTEXT_MAX, not a table size -- the
 * grants live in a growable list_t. */
#define IPC_NOTIFY_GRANTS_PER_ENDPOINT_MAX 1024u
/* Notify grants (docs/architecture/09-process-and-ipc.md, "Notify Grants: Peer
 * Doorbells"). The owner of notification endpoint `endpoint` lets the context
 * that owns `grantee_endpoint` raise it with ipc_notify_from, until the owner
 * revokes it, `endpoint` is released, or that context is released. One grant
 * covers every object the two share; granting again changes nothing, and so
 * does granting the owner itself or the kernel, which may raise it already. A
 * grant records no contact and owes no hangup.
 *
 * Returns IPC_OK; IPC_ERR_PERM when the caller does not own `endpoint`;
 * IPC_ERR_UNSUPPORTED for a message endpoint; IPC_ERR_NOENT for an unknown
 * endpoint, or a grantee endpoint that is gone, also when it went during the
 * grant; IPC_ERR_FULL at IPC_NOTIFY_GRANTS_PER_ENDPOINT_MAX or when the list
 * cannot grow. Takes no two endpoint locks at once. */
int ipc_notify_grant(uint32_t owner_context_id, uint32_t endpoint, uint32_t grantee_endpoint);
/* Owner-only; idempotent. Ends the grant `grantee_context` holds on `endpoint`;
 * its later raises are refused with IPC_ERR_PERM. The grantee is named by
 * context (a hangup's arg1), because its endpoints may already be gone.
 * Returns IPC_OK, also when there was no grant; IPC_ERR_PERM, IPC_ERR_NOENT or
 * IPC_ERR_UNSUPPORTED for the endpoint. */
int ipc_notify_revoke(uint32_t owner_context_id, uint32_t endpoint, uint32_t grantee_context);
/* Owner-only (or the kernel), non-blocking: *out_count receives the counter,
 * which is zeroed, both under the endpoint's lock. A select set reports the
 * endpoint ready while the counter is non-zero, so a doorbell consumer waits,
 * takes, then scans what the doorbell covers; a raise after the take raises it
 * again. Returns IPC_OK (also for a count of 0); IPC_ERR_INVALID for a NULL
 * out pointer; IPC_ERR_NOENT, IPC_ERR_UNSUPPORTED or IPC_ERR_PERM for the
 * endpoint. */
int ipc_notification_take(uint32_t owner_context_id, uint32_t endpoint, uint32_t* out_count);
/* Consume one pending notification: the counter goes down by one. Despite the
 * name it does NOT block: IPC_OK when a notification was consumed, IPC_EMPTY
 * when the counter is zero. Owner-only; IPC_ERR_UNSUPPORTED on a message
 * endpoint. Kernel callers keep this meaning; a doorbell consumer takes the
 * whole counter with ipc_notification_take. */
int ipc_wait_for(uint32_t receiver_context_id, uint32_t endpoint);
/*
 * ipc_endpoint_wait_for — block until a MESSAGE endpoint is non-empty or
 * timeout_ms elapses (0 = forever), WITHOUT dequeuing. Lets native services
 * sleep at idle rather than yield-spinning; caller re-polls with ipc_recv_for.
 */
int ipc_endpoint_wait_for(uint32_t receiver_context_id, uint32_t endpoint, uint32_t timeout_ms);
/* Kernel-side shorthands: the *_for/_from variants with sender/receiver fixed to
 * IPC_CONTEXT_KERNEL, which bypasses the owner checks. Not for anything acting
 * on a guest's behalf -- pass that guest's context id explicitly instead. */
int ipc_send(uint32_t endpoint, const ipc_message_t* message);
int ipc_recv(uint32_t endpoint, ipc_message_t* out_message);
int ipc_notify(uint32_t endpoint);
int ipc_wait(uint32_t endpoint);
/* Destroy every select set and endpoint owned by owner_context_id: each set as
 * ipc_select_destroy would (its watchers removed, its waiters aborted, its id
 * and quota freed), each endpoint with its waiters aborted (SCHED_PEND_ABORT)
 * and its poll hub freed, so nothing is left parked on an object that no
 * longer exists. Called from process teardown; a
 * context id of 0 (the kernel) is ignored, since kernel endpoints outlive any
 * one process. */
void ipc_endpoints_release_owner(uint32_t owner_context_id);
/* Owe `destination` a WASMOS_IPC_HANGUP for `context_id`, delivered when
 * ipc_endpoints_release_owner(context_id) runs, whether or not the context ever
 * sends `destination` anything. The hangup carries IPC_ENDPOINT_NONE in arg0,
 * since no one endpoint of the context is meant, and the context in arg1.
 *
 * For state a service holds on a context's behalf at SOMEONE ELSE's request:
 * the process manager has fs-manager copy a child's working directory before
 * the child runs, and a child that never uses the filesystem would otherwise
 * never become fs-manager's peer and never be released.
 *
 * Kernel-internal; no guest reaches it. The record is allocated here, so
 * delivery cannot fail later for want of memory. Returns IPC_OK,
 * IPC_ERR_INVALID for context 0 or IPC_ENDPOINT_NONE, or IPC_ERR_FULL when the
 * record cannot be allocated -- in which case the caller must not create the
 * state the hangup would have released. */
int ipc_context_watch(uint32_t context_id, uint32_t destination);

/* A caller that is about to wait on `waiter` for an answer from `awaited` asks
 * to hear of awaited's end there: once the context that owns `awaited` now is
 * released, `waiter` receives WASMOS_IPC_HANGUP with arg0 = awaited and arg1 =
 * that context. Without it a server that dies before ever sending to `waiter`
 * owes it nothing -- a hangup goes only to endpoints the dead process had sent
 * to -- and a synchronous call waits forever.
 *
 * One record per (waiter, awaited) pair: a waiter awaits any number of
 * endpoints at once, each end reported as its own hangup naming that endpoint,
 * and registering a pair again changes nothing, so a caller may register before
 * every request and accumulates one record per live peer. The record goes when
 * either side is released. An `awaited` the kernel owns is never released and
 * needs none. caller_context must own `waiter`, a message endpoint.
 *
 * Returns IPC_OK; IPC_ERR_NOENT when `awaited` has no live owner -- the answer
 * will never come, so the caller should not wait for it; IPC_ERR_PERM for a
 * waiter the caller does not own; IPC_ERR_INVALID; or IPC_ERR_FULL when the
 * record cannot be allocated. */
int ipc_peer_await(uint32_t caller_context, uint32_t waiter, uint32_t awaited);

/* A kernel message reserved for one destination and delivered later with the
 * hangup guarantee: never refused by a full queue, never lost for want of
 * memory, and queued behind everything sent before it. The child lifecycle
 * events of a watched spawn (PROC_IPC_CHILD_READY / _EXITED), the process
 * manager's replies (ipc_reply_reserve) and borrow offers (ipc_offer_reserve)
 * travel this way. */
typedef struct ipc_owed ipc_owed_t;
/* Reserve a message of `type` from `source` to `destination`, recording the
 * context that owns `destination` now; delivery is dropped if it later belongs
 * to anyone else. `source` is not checked: the caller is kernel code naming an
 * endpoint it speaks for. *out_owed is NULL on every refusal. Returns IPC_OK
 * with *out_owed set, IPC_ERR_INVALID,
 * IPC_ERR_NOENT or IPC_ERR_UNSUPPORTED for a destination that is not a live
 * message endpoint, or IPC_ERR_FULL when the record cannot be allocated.
 * Kernel-internal. */
int ipc_owed_reserve(uint32_t destination, uint32_t source, uint32_t type, ipc_owed_t** out_owed);
/* Deliver a reserved message with these arguments and give up the record. Cannot
 * fail; a destination that is gone or changed owner drops it. Call with no IPC
 * lock held. A NULL record is ignored. */
void ipc_owed_post(ipc_owed_t* owed, uint32_t arg0, uint32_t arg1, uint32_t arg2, uint32_t arg3);
/* Give up a reserved message, reply or offer without delivering it. A cancelled
 * reply no longer counts toward its destination's IPC_REPLIES_OWED_MAX, a
 * cancelled offer no longer toward its lender's IPC_OFFERS_OWED_MAX. A NULL
 * record is ignored. Call with no IPC lock held. */
void ipc_owed_cancel(ipc_owed_t* owed);
/* Send a copy of *message, request_id included, to `destination` as an owed
 * message (docs/architecture/33-completion-ports.md, "The Process Manager"):
 * the record is allocated here and delivered as a hangup is, into the ring --
 * the slot past IPC_QUEUE_DEPTH included -- or onto the endpoint's pending
 * list, behind everything queued before it. It is never refused for a full
 * queue. The context that owns `destination` when it is sent is recorded, and
 * delivery is dropped if the endpoint belongs to anyone else by then (released
 * and its id issued again). message->source is not checked: the caller is
 * kernel code naming an endpoint it speaks for, and the destination it sends
 * to is remembered as that endpoint's contact as ipc_send_from remembers it.
 *
 * For the requests the kernel itself makes of a service: the process
 * manager's fs-manager requests and kernel init's mount wait. Kernel-internal;
 * no host call or system call reaches it, so a guest's sends stay bounded by
 * IPC_QUEUE_DEPTH. The records outstanding are bounded by the caller's own
 * outstanding requests (pm_fs_send_gate.h).
 *
 * Returns IPC_OK; IPC_ERR_INVALID for a NULL message or IPC_ENDPOINT_NONE;
 * IPC_ERR_NOENT for a destination that does not exist; IPC_ERR_UNSUPPORTED for
 * a notification endpoint; WASMOS_NOMEM when the record cannot be allocated.
 * Every refusal leaves nothing allocated and nothing queued. Call with no IPC
 * lock held. */
int ipc_kernel_send_owed(uint32_t destination, const ipc_message_t* message);

/* Borrow offers (docs/architecture/33-completion-ports.md, "Opening a
 * channel"): the WASMOS_IPC_BORROW_OFFER notice a BUFFER_BORROW_OFFER borrow
 * owes its grantee endpoint, an owed message like a hangup.
 *
 * Offers one lender context may have reserved toward one grantee endpoint that
 * have not entered its ring. The count rises at reservation and falls when the
 * offer enters the ring (delivered, or moved from the pending list), when it
 * is cancelled, and with the endpoint; the 33rd is refused with WASMOS_FULL.
 * Keyed by (lender, endpoint), not by endpoint, because an offer's destination
 * is a service every client shares: a per-destination count would let one
 * client block every other client's opens. */
#define IPC_OFFERS_OWED_MAX 32u
/* Reserve the offer notice `lender_context` owes `grantee_endpoint`, and ensure
 * the context watch on (lender_context, grantee_endpoint) that tells the
 * grantee of the lender's end (ipc_context_watch_once). *out_grantee_context
 * receives the endpoint's owner, which the borrow names as its borrower, and
 * which the notice must still reach at delivery (an endpoint that changed
 * owner by then drops it). Post it with ipc_owed_post(offer, buffer_id,
 * borrow_id, lender_context, rights), or give it up with ipc_offer_cancel.
 * Call with no lock held; the count is taken under the endpoint's lock, so two
 * CPUs reserving the 32nd serialise and exactly one passes.
 *
 * Returns IPC_OK with *out_offer set; IPC_ERR_INVALID for a NULL out pointer,
 * context 0 or IPC_ENDPOINT_NONE; IPC_ERR_NOENT for a grantee endpoint that is
 * gone (also when it went during the reservation) and IPC_ERR_UNSUPPORTED for
 * a notification endpoint, the two cases a borrow answers
 * WASMOS_ERR_XFER_BUFFER_OFFER_TARGET; WASMOS_FULL at IPC_OFFERS_OWED_MAX;
 * WASMOS_NOMEM when the record, the count entry or the watch cannot be
 * allocated; IPC_ERR_PEER_GONE when the lender owns no endpoint any more (its
 * release has run, so the watch could never be delivered). On every refusal
 * *out_offer is NULL and the count is as it was. Kernel-internal. */
int ipc_offer_reserve(uint32_t grantee_endpoint, uint32_t lender_context,
                      uint32_t* out_grantee_context, ipc_owed_t** out_offer);
/* Give up a reserved offer without delivering it; it stops counting toward its
 * lender's IPC_OFFERS_OWED_MAX. The same as ipc_owed_cancel. A NULL record is
 * ignored. Call with no IPC lock held. */
void ipc_offer_cancel(ipc_owed_t* offer);
/* ipc_context_watch, deduplicated: owe `destination` one WASMOS_IPC_HANGUP for
 * `context_id`, recording `destination_owner` as the context that must still
 * own `destination` at delivery. A watch already held for the pair is kept and
 * nothing is allocated. The check and the insertion run in one
 * g_endpoint_table_lock section, which also checks that `destination` exists
 * and that `context_id` still owns at least one endpoint:
 * ipc_endpoints_release_owner frees a context's endpoints and takes its
 * watches in one pass under that lock, so a watch is either inserted before
 * that pass, which then delivers it, or refused after it. The release of
 * `destination_owner` discards the watches recorded for it.
 *
 * Returns IPC_OK; IPC_ERR_INVALID for context 0 or IPC_ENDPOINT_NONE;
 * IPC_ERR_NOENT when `destination` is gone; IPC_ERR_PEER_GONE when
 * `context_id` owns no endpoint; IPC_ERR_FULL when the record cannot be
 * allocated. Kernel-internal. */
int ipc_context_watch_once(uint32_t context_id, uint32_t destination, uint32_t destination_owner);

/* Reserved replies (docs/architecture/09-process-and-ipc.md, "Reserved
 * Replies"): a kernel-resident server reserves the reply to a request when it
 * takes the request, and answers through the reservation, so a client whose
 * endpoint is full when the answer is ready still receives it.
 *
 * Whether a message of `type` sent to a reply-reserving endpoint is a request
 * its server answers with a reserved reply. Called by ipc_send_from under the
 * endpoint's lock: it must take no lock and not block. */
typedef int (*ipc_reply_request_fn)(uint32_t type);
/* Mark `endpoint`, which owner_context_id must own, as one whose requests --
 * the types `is_request` accepts -- are answered with reserved replies. From
 * then on ipc_send_from refuses a non-kernel request to it from a source
 * endpoint owed IPC_REPLIES_OWED_MAX replies; any other message (a reply or a
 * notice to the server) is admitted as before. Returns IPC_OK, IPC_ERR_INVALID
 * for a NULL `is_request`, IPC_ERR_NOENT, IPC_ERR_UNSUPPORTED for a
 * notification endpoint, or IPC_ERR_PERM. */
int ipc_endpoint_reserve_replies(uint32_t owner_context_id, uint32_t endpoint,
                                 ipc_reply_request_fn is_request);
/* Reserve the reply to request `request_id`, which `destination` sent to the
 * server endpoint `source`. Counts toward destination's IPC_REPLIES_OWED_MAX
 * until it enters destination's ring or is cancelled; the bound is enforced
 * when a request is admitted, never here. Records the context that owns
 * `destination` now, as ipc_owed_reserve does. *out_owed is NULL on every
 * refusal. Returns IPC_OK with *out_owed set; IPC_ERR_INVALID,
 * IPC_ERR_NOENT or IPC_ERR_UNSUPPORTED for a destination that is not a live
 * message endpoint (no one to answer); or IPC_ERR_FULL when the record cannot be
 * allocated, in which case the server must not perform the request.
 * Kernel-internal. */
int ipc_reply_reserve(uint32_t destination, uint32_t source, uint32_t request_id,
                      ipc_owed_t** out_owed);
/* Deliver a reserved reply of `type` with these arguments, carrying the
 * reserved request_id, and give up the record. Cannot fail; a destination that
 * is gone or changed owner drops it. Call with no IPC lock held. A NULL record is
 * ignored. */
void ipc_reply_post(ipc_owed_t* owed, uint32_t type, uint32_t arg0, uint32_t arg1, uint32_t arg2,
                    uint32_t arg3);

/*
 * Select-set API — multi-endpoint blocking wait.
 *
 * A select set watches up to IPC_SELECT_EPS_MAX endpoints simultaneously.
 * ipc_select_wait blocks until any of them has a message or notification
 * ready, then returns the ready endpoint ID.  The caller then calls
 * ipc_recv_for / ipc_wait_for to consume the payload.
 *
 * Readiness is level-triggered: it is a property of the watched queues, which
 * ipc_select_wait scans, not of the wake signal a send raises.  The signal only
 * decides WHEN a parked waiter runs.
 */
/* Select sets per kmem chunk. The select table, like the endpoint table, grows
 * on demand out of kmem, so this is a growth granularity and not a ceiling: the
 * number of parked services is bounded by memory and by the per-context quota
 * below. */
#define IPC_SELECT_TABLE_CHUNK 32u

/*
 * Per-context ceilings on the two shared IPC tables.
 *
 * Both tables are global and both grow out of kernel memory, so without a
 * per-context cap one context can consume all of either and starve every other
 * one: a service that cannot create a select set cannot park, and one that
 * cannot create an endpoint cannot be reached at all. The caps sit well above
 * what any component uses (the busiest has four endpoint-create sites and two
 * select-create sites); they bound a runaway rather than ration normal use.
 */
#define IPC_SELECT_PER_CONTEXT_MAX 8u
#define IPC_ENDPOINT_PER_CONTEXT_MAX 64u

/* Create an empty select set owned by owner_context_id. Returns IPC_OK,
 * IPC_ERR_INVALID for a NULL out pointer, or IPC_ERR_FULL at the per-context
 * quota. */
int ipc_select_create(uint32_t owner_context_id, uint32_t* out_select_id);
/* Watch endpoint_id with this set (either endpoint kind). Only the set's owner
 * may add, and the endpoint must resolve -- an unknown id is REFUSED with
 * IPC_ERR_NOENT rather than recorded, because a recorded-but-unwatchable
 * endpoint yields a set that blocks forever while the caller believes it is
 * watched. Adding an endpoint already in the set is a successful no-op, even
 * when the set is full. Otherwise IPC_ERR_PERM, or IPC_ERR_FULL at
 * IPC_SELECT_EPS_MAX or when the watcher cannot be allocated. */
int ipc_select_add(uint32_t select_id, uint32_t endpoint_id, uint32_t owner_context_id);
/* Block until a watched endpoint is ready, or timeout_ms elapses (0 = forever).
 * On timeout returns IPC_EMPTY.
 *
 * Readiness is LEVEL-triggered: the wait reports an endpoint that holds a
 * message or an unconsumed notification, whatever made it ready and whenever
 * that happened. A send that lands before the endpoint joins the set, and two
 * signals that collapse into one, are both still reported -- so a reactor that
 * does nothing but wait, consume the endpoint it is handed, and wait again is
 * correct, and does not have to re-poll its endpoints by hand.
 *
 * One endpoint is reported per wait, rotating, so a permanently readable
 * endpoint cannot starve the rest of the set. Readiness that a caller does not
 * consume is reported again rather than lost.
 *
 * IPC_EMPTY covers a timeout, a spurious wake and a set destroyed underneath
 * the waiter -- all three mean "loop". A returned endpoint whose message a
 * racing waiter took first reads back IPC_EMPTY, so the payload receive must
 * tolerate that too. Owner-only (IPC_ERR_PERM); IPC_ERR_NOENT for an unknown
 * set, IPC_ERR_INVALID for a NULL out pointer. */
int ipc_select_wait(uint32_t select_id, uint32_t owner_context_id, uint32_t* out_ready_ep,
                    uint32_t timeout_ms);
/* Create a select set watching endpoints[0..count). All-or-nothing: if any add
 * fails the partially built set is destroyed and that error is returned, so
 * *out_select_id is written only on IPC_OK. count 0 or a NULL pointer gives
 * IPC_ERR_INVALID. */
int ipc_select_listen(uint32_t owner_context_id, const uint32_t* endpoints, uint32_t count,
                      uint32_t* out_select_id);
/* Block until a watched endpoint has a message (or timeout_ms elapses; 0 =
 * forever), then dequeue it. Returns IPC_OK / IPC_EMPTY (spurious, timeout, or
 * lost race; loop) / error. */
int ipc_select_recv(uint32_t select_id, uint32_t owner_context_id, uint32_t* out_endpoint,
                    ipc_message_t* out_message, uint32_t timeout_ms);
/* Unregister the set's watchers from every endpoint it watches, abort its
 * waiters (they see IPC_EMPTY), and free it. Silent no-op for an unknown set or
 * a non-owner -- there is no return value, so a caller cannot tell the two
 * apart from a successful destroy. */
void ipc_select_destroy(uint32_t select_id, uint32_t owner_context_id);

struct ipc_select;
/* Called by poll_notify to signal a select set from the sender side.
 * Latches ep_id as the ready endpoint (overwriting any previous one) and wakes
 * one waiter, both under the set's event lock -- the single authority that
 * makes the check-then-block in ipc_select_wait lost-wakeup free. Runs with the
 * signalling endpoint's lock held, which the file-wide lock order permits. */
void ipc_select_signal(struct ipc_select* sel, uint32_t ep_id);

#ifdef WASMOS_IPC_TEST_SEAMS
/*
 * Host-test seams.  Not compiled into the kernel.  They exist because two
 * states are unreachable in a test otherwise: the endpoint-id counter wrapping
 * at IPC_ENDPOINT_NONE, and the notification counter saturating at UINT32_MAX,
 * both of which need ~2^32 operations to reach honestly.
 */
void ipc_test_set_next_endpoint_id(uint32_t next_id, int wrapped);
int ipc_test_set_notify_count(uint32_t endpoint, uint32_t value);
/* Destinations `endpoint` currently owes a hangup; 0 for an unknown endpoint. */
uint32_t ipc_test_contact_count(uint32_t endpoint);
/* Called by ipc_endpoint_note_contact after it has inserted a record and dropped
 * the source's lock, before it checks the destination still exists: the window
 * in which a concurrent release and send can run. NULL (the default) calls
 * nothing. */
extern void (*g_ipc_test_after_contact_insert)(uint32_t source, uint32_t destination);
/* Called by ipc_notify_grant after it has resolved the grantee endpoint's owner
 * and before it inserts the grant: the window in which the grantee's release
 * runs before the insertion, so that release has no grant to prune and the
 * re-check after the insertion has to drop it. NULL (the default) calls
 * nothing. */
extern void (*g_ipc_test_before_grant_insert)(uint32_t endpoint, uint32_t grantee_endpoint);
/* Called by ipc_notify_grant after it has inserted the grant and dropped the
 * endpoint's lock, before it looks the grantee endpoint up again: the window in
 * which the grantee's release can run. NULL (the default) calls nothing. */
extern void (*g_ipc_test_after_grant_insert)(uint32_t endpoint, uint32_t grantee_endpoint);
/* Grants `endpoint` holds; 0 for an unknown endpoint. */
uint32_t ipc_test_grant_count(uint32_t endpoint);
/* Offers `lender` has reserved toward `endpoint` that have not entered its
 * ring; 0 for an unknown endpoint or an untracked lender. */
uint32_t ipc_test_offers_in_flight(uint32_t endpoint, uint32_t lender);
/* Lenders `endpoint` keeps an offer count for; 0 for an unknown endpoint. */
uint32_t ipc_test_offer_lenders(uint32_t endpoint);
/* Context watches held for (`context_id`, `destination`). */
uint32_t ipc_test_context_watch_count(uint32_t context_id, uint32_t destination);
/* Called by ipc_context_watch_once after it has allocated a record outside the
 * table lock, before its second pass takes the lock again: the window in which
 * the destination's or the watched context's release can run. NULL (the
 * default) calls nothing. */
extern void (*g_ipc_test_before_watch_insert)(uint32_t context_id, uint32_t destination);
/* Called by ipc_kernel_send_owed after it has recorded the destination's owner
 * and allocated the record, before it delivers it: the window in which the
 * destination's owner can be released and its id issued again. NULL (the
 * default) calls nothing. */
extern void (*g_ipc_test_before_owed_deliver)(uint32_t destination);
#endif

#endif
