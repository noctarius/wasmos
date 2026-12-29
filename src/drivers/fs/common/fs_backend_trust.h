/* fs_backend_trust.h - what an fs backend believes, and from whom.
 *
 * A backend's endpoints are found through the public `fs.backend` class, so
 * any process can send it IPC or offer it a channel. The backend trusts by
 * client CONTEXT, and identifies fs-manager as the context holding the
 * service name `fs.vfs` (docs/architecture/33-completion-ports.md, "What a
 * backend believes, and from whom"). This unit is that rule, shared by every
 * C backend and bound for the Zig ones (driver.zig, `trust`):
 *
 *  - the resolution: subscribe to `fs.vfs` FIRST and look it up SECOND,
 *    either by hand on an endpoint the backend receives on (FAT, fs-init:
 *    fsbt_hand_*) or through the libsys service watch on its event loop
 *    (fsbt_watch_*). Whichever names a live endpoint first binds; a later
 *    binding to a different endpoint rebinds. A name bound to a dead endpoint
 *    (its owner query fails) binds nothing;
 *  - admission of channel offers (fsbt_on_open / fsbt_on_drop): deferred
 *    while the name is unbound; the holder's context up to the backend's
 *    reserve; every other context from one shared pool;
 *  - service of channel requests (fsbt_may_serve): every request but
 *    BACKEND_INFO is served only from the holder's context, so the shared
 *    pool carries BACKEND_INFO and refusals and nothing else;
 *  - BACKEND_INFO: one that arrives before the bind is held and answered at
 *    the bind; from the holder it names the mount owner and makes the backend
 *    ready;
 *  - the opener (fsbt_opener_of) and the UNMOUNT check (fsbt_may_unmount).
 *
 * Nothing here blocks: every request to the process manager is a plain send
 * whose answer arrives as a message, and a send the process manager refuses
 * is made again on the backend's next turn (fsbt_hand_turn), which the next
 * message to arrive provides. Single-threaded: every entry runs on the
 * backend's one loop. */
#ifndef WASMOS_FS_BACKEND_TRUST_H
#define WASMOS_FS_BACKEND_TRUST_H

#include <stdint.h>

#include "wasmos/chan.h"
#include "wasmos/libsys.h"

#ifdef __cplusplus
extern "C" {
#endif

/* The service name whose holder is fs-manager. */
#define FSBT_HOLDER_NAME "fs.vfs"

/* Channels the holder's context may hold: control, ipc, data and one spare;
 * sysfs adds its 16 stream channels (doc 33, "The backend link"). */
#define FSBT_RESERVE_DEFAULT 4u
#define FSBT_RESERVE_SYSFS 20u
/* Channels every other context shares (the test probe, diagnostics). */
#define FSBT_POOL 2u

/* The channel sizes a backend accepts (doc 33, "The backend link",
 * "Params"): fs-manager's control, ipc and data channels ask for exactly
 * these; a stream channel (sysfs) asks for a 4 KiB SQ and no result buffer.
 * At most 40 KiB of windows per channel, which each backend's `max_memory`
 * is sized for (doc 33, "Memory budget"). */
#define FSBT_LIMIT_SQ_BYTES 16384u
#define FSBT_LIMIT_CQ_ENTRIES 64u
#define FSBT_LIMIT_INLINE_BYTES 256u
#define FSBT_LIMIT_MAX_REQUEST 4064u

/* The delay before a failed service watch starts again (fsbt_watch_*): a
 * failure is a refused send or an error answer, which an immediate restart
 * would only repeat. */
#define FSBT_WATCH_RETRY_MS 100

/* The cookie of the by-hand `fs.vfs` subscription, echoed in every
 * SVC_IPC_NAME_EVENT; the key (notify endpoint, cookie) is the backend's. */
#define FSBT_HAND_COOKIE 0x66737666u /* "fsvf" */

/* Request ids of the by-hand resolution's requests to the process manager:
 * a range of their own, so an answer is told apart from the backend's other
 * traffic on the same endpoint by (type, request id). */
#define FSBT_HAND_REQUEST_BASE 0x46540000

/* TODO(#1182): fs-manager asks BACKEND_INFO on its control channel only, and
 * nothing sends it as a message; the IPC form stays served, so any process
 * that finds a backend through the `fs.backend` class can still have it write
 * the mount name into a buffer it lends. */
typedef enum {
    FSBT_INFO_IPC = 1,  /* FSMGR_IPC_BACKEND_INFO_REQ as a message */
    FSBT_INFO_CHAN = 2, /* FSMGR_IPC_BACKEND_INFO_REQ as a channel request */
} fsbt_info_kind_t;

/* One BACKEND_INFO the backend owes an answer: the message as received (IPC)
 * or the request's handle reference (channel), and the asker's context. */
typedef struct {
    uint32_t kind;
    uint32_t context;
    wasmos_ipc_message_t msg;      /* FSBT_INFO_IPC */
    wasmos_sys_chan_req_ref_t ref; /* FSBT_INFO_CHAN */
} fsbt_info_t;

/* The backend's side of the rule:
 *  - answer_info: answer `info`; from_holder says whether it came from the
 *    `fs.vfs` holder (the answer then names the mount owner) or not (it names
 *    nobody). Runs at once for a BACKEND_INFO received while the name is
 *    bound, and at the bind for one held before it;
 *  - ready: the first BACKEND_INFO from the holder was answered; runs once
 *    per backend lifetime, after that answer_info. */
typedef struct {
    void (*answer_info)(void* user, const fsbt_info_t* info, int from_holder);
    void (*ready)(void* user);
} fsbt_ops_t;

/* One admitted channel: whether it holds a place of the reserve or the pool. */
typedef struct {
    const wasmos_sys_chan_svc_chan_t* chan;
    uint32_t context;
    uint8_t reserve;
} fsbt_chan_rec_t;

typedef enum {
    FSBT_RESOLVE_NONE = 0,
    FSBT_RESOLVE_HAND = 1,
    FSBT_RESOLVE_WATCH = 2,
} fsbt_resolve_t;

typedef struct {
    const fsbt_ops_t* ops;
    void* user;
    /* The channel service whose deferred offers re-run at the bind and when a
     * former holder's last channel drops; NULL for a backend without one. */
    wasmos_sys_chan_service_t* svc;
    uint32_t reserve;
    uint32_t pool;

    /* The binding: the endpoint `fs.vfs` names and its owner, -1 / 0 while
     * unbound. */
    int32_t holder_endpoint;
    uint32_t holder_context;
    /* The context the holder's BACKEND_INFO came from: the only one whose
     * UNMOUNT is honoured. 0 until then. */
    uint32_t mount_owner;
    uint8_t ready;

    /* Admission: the context whose channels hold the reserve (the holder's,
     * or a former holder's until its channels drop) and the places taken. */
    uint32_t reserve_context;
    uint32_t reserve_used;
    uint32_t pool_used;
    fsbt_chan_rec_t* chans;
    uint32_t chan_count;
    uint32_t chan_cap;

    /* BACKEND_INFOs held until the bind, one per context, in arrival order. */
    fsbt_info_t* held;
    uint32_t held_count;
    uint32_t held_cap;

    uint8_t resolve;

    /* By hand: requests on `reply_endpoint` to the process manager. A request
     * is owed until a send of it succeeds; the lookup only after the
     * subscription was accepted. */
    int32_t proc_endpoint;
    int32_t reply_endpoint;
    int32_t next_request;
    int32_t subscribe_request; /* in flight, 0 when none */
    int32_t lookup_request;
    int32_t subscribe_buffer; /* the descriptor, held until the answer; -1 */
    uint8_t subscribe_owed;
    uint8_t lookup_owed;
    /* An error answer is not resent from the turn it arrived in, so a request
     * the process manager keeps refusing does not ping-pong with it. */
    uint8_t hold_turn;

    /* Through the libsys service watch: the caller's set, or own_set. */
    wasmos_sys_svc_watch_set_t* watch_set;
    wasmos_sys_svc_watch_set_t own_set;
    wasmos_sys_svc_watch_t watch;
    wasmos_sys_timer_t watch_retry;
} fs_backend_trust_t;

/* Set `t` up unbound. `reserve` 0 takes FSBT_RESERVE_DEFAULT; `svc` may be
 * NULL. Nothing is sent. */
void fsbt_init(fs_backend_trust_t* t, const fsbt_ops_t* ops, void* user,
               wasmos_sys_chan_service_t* svc, uint32_t reserve);

/* The limits a backend serves its channel with: the fs protocol
 * (CHAN_PROTOCOL_FS), the FSBT_LIMIT_* sizes, a result buffer of the library's
 * default bound (it is written, never mapped), and `reserve` channels per
 * context -- the holder's reserve; every other context is held to the shared
 * pool by fsbt_on_open. */
void fsbt_limits(wasmos_sys_chan_limits_t* out, uint32_t reserve);

/* --- by hand (a backend with its own select loop) --- */

/* Start resolving `fs.vfs` with requests to `proc_endpoint` answered on
 * `reply_endpoint`, an endpoint the backend owns and receives on: the
 * subscription now, the lookup once it is accepted. A send the process
 * manager refuses is owed and made by fsbt_hand_turn. */
void fsbt_hand_start(fs_backend_trust_t* t, int32_t proc_endpoint, int32_t reply_endpoint);

/* Make the owed sends. Call once per loop turn, after receiving. */
void fsbt_hand_turn(fs_backend_trust_t* t);

/* Take a message received on the reply endpoint: the subscription's and the
 * lookup's answers and SVC_IPC_NAME_EVENT, each only from the process manager
 * (source == proc_endpoint). Returns 1 when consumed, 0 for a message that is
 * not the resolution's, a stranger's included. */
int fsbt_hand_on_message(fs_backend_trust_t* t, const wasmos_ipc_message_t* msg);

/* --- through the libsys service watch (a backend with an event loop) --- */

/* Start watching `fs.vfs` on `set` (initialised on the backend's loop). A
 * start that fails, and a watch that fails later, start again from the
 * loop's timer after FSBT_WATCH_RETRY_MS. Returns 0, or
 * WASMOS_ERR_LIBSYS_BAD_ARGS for a NULL argument. */
int32_t fsbt_watch_start(fs_backend_trust_t* t, wasmos_sys_svc_watch_set_t* set);

/* Start watching `fs.vfs` on a set of the unit's own, bound to `loop` and the
 * process manager at `proc_endpoint`, for a backend whose loop has no watch
 * set yet (a loop carries at most one: libsys.h). Returns 0, or the set
 * initialisation's code. */
int32_t fsbt_watch_start_loop(fs_backend_trust_t* t, wasmos_sys_event_loop_t* loop,
                              int32_t proc_endpoint);

/* --- the binding --- */

/* The name was found bound to `endpoint` (a lookup or an event). A live
 * endpoint different from the current one binds: held BACKEND_INFOs are
 * answered and deferred offers re-run. A dead endpoint, or the current one,
 * changes nothing. */
void fsbt_bind(fs_backend_trust_t* t, int32_t endpoint);

/* A WASMOS_IPC_HANGUP the backend received, by its arguments. One naming the
 * current holder's context (the offer's context watch: arg0
 * WASMOS_SYS_CHAN_NO_ENDPOINT, arg1 the context) or its endpoint (arg0)
 * unbinds: the mount owner is cleared and the resolution subscribes and looks
 * up again. Any other hangup changes nothing; the message is the caller's to
 * pass on (the channel service takes it too). */
void fsbt_on_hangup(fs_backend_trust_t* t, uint32_t arg0, uint32_t arg1);

/* 1 while `fs.vfs` is bound to a live holder. */
int fsbt_bound(const fs_backend_trust_t* t);

/* 1 once the holder's first BACKEND_INFO was answered (ops->ready ran). */
int fsbt_is_ready(const fs_backend_trust_t* t);

/* A unit allocated with malloc and set up as by fsbt_init, for a caller that
 * does not mirror fs_backend_trust_t (the Zig binding, driver.zig `trust`);
 * NULL when the allocation fails. It lives as long as the backend. */
fs_backend_trust_t* fsbt_create(const fsbt_ops_t* ops, void* user, wasmos_sys_chan_service_t* svc,
                                uint32_t reserve);

/* --- channels --- */

/* The service's on_open for `chan` from `context`: 0 admits it,
 * WASMOS_SYS_CHAN_DEFER keeps the offer unanswered (the name is unbound, or a
 * former holder's channels still hold the reserve), WASMOS_NOMEM refuses it
 * (the holder past its reserve, any other context past the shared pool, or
 * no memory to track it). */
int32_t fsbt_on_open(fs_backend_trust_t* t, const wasmos_sys_chan_svc_chan_t* chan,
                     uint32_t context);

/* The service's on_drop for `chan`: its place is freed. The last channel of a
 * former holder re-runs the offers deferred behind it. */
void fsbt_on_drop(fs_backend_trust_t* t, const wasmos_sys_chan_svc_chan_t* chan);

/* --- what is believed --- */

/* A BACKEND_INFO from `info->context`: answered now (ops->answer_info) while
 * the name is bound, else held until the bind -- one per context, the newest;
 * the one it replaces is answered at once as not from the holder. Returns 0,
 * or WASMOS_NOMEM when it could not be held (it is then answered at once as
 * not from the holder). */
int32_t fsbt_backend_info(fs_backend_trust_t* t, const fsbt_info_t* info);

/* OPEN's opener_context as believed: `claimed` on a request from the holder's
 * context, else 0. */
uint32_t fsbt_opener_of(const fs_backend_trust_t* t, uint32_t context, uint32_t claimed);

/* 1 when an UNMOUNT from `context` is honoured: it is the mount owner's. */
int fsbt_may_unmount(const fs_backend_trust_t* t, uint32_t context);

/* Whether a channel request other than BACKEND_INFO from `context` is served
 * (docs/architecture/33-completion-ports.md, "What a backend believes, and
 * from whom"): 0 from the holder's context; WASMOS_SYS_CHAN_DEFER while
 * `fs.vfs` is unbound, which on_request returns so the record waits in its SQ
 * until the bind resumes the service; WASMOS_ERR_FS_NOT_AUTHORIZED from any
 * other context, which the request completes with. */
int32_t fsbt_may_serve(const fs_backend_trust_t* t, uint32_t context);

#ifdef __cplusplus
}
#endif

#endif /* WASMOS_FS_BACKEND_TRUST_H */
