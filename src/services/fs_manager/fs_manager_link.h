/* fs_manager_link.h - fs-manager's completion channels to its backends
 *
 * fs-manager is the channel CLIENT of every filesystem backend
 * (docs/architecture/33-completion-ports.md, "The backend link"): every
 * request it sends a backend, its own and its clients', travels in an SQ
 * record and is answered in a CQ slot, so nothing on the link is refusable.
 * Per backend endpoint it holds:
 *  - control: the process manager's requests and fs-manager's own (mount
 *    points, BACKEND_INFO, the UNMOUNT quiesce) and at most
 *    FSMGR_RELEASE_CLOSES_MAX induced CLOSEs; the rest of those wait in the
 *    link's growable queue;
 *  - data: channel clients' requests, and the resolving STATs of the
 *    plain-IPC MOUNT and UNMOUNT requests of any other process;
 *  - stream: a pool of channels for READs on sysfs descriptors, which may wait
 *    without end, opened as the open ones fill, up to FSMGR_STREAM_CHANS_MAX.
 *
 * The channels are opened once per backend endpoint, at its first sighting
 * (the class lookup's result or a class ADD; a later sighting is ignored):
 * control first, then data when fs-manager asks (after BACKEND_INFO named the
 * mount). No open has a deadline; one still unanswered after
 * FSMGR_LINK_OPEN_LOG_MS is reported once and keeps waiting. A refused or
 * failed open fails the link: its open channels are closed and nothing is
 * routed to it again; a restart is a new endpoint and a new link.
 *
 * Every submission goes through fsmgr_link_submit and ends exactly once in its
 * callback, with the backend's completion or with WASMOS_ERR_CHAN_CANCELLED,
 * WASMOS_ERR_CHAN_CLOSED or WASMOS_PEER_GONE. A target in a client's buffer is
 * named by fs-manager's borrow (upstream_borrow): the library reborrows it to
 * the backend on the first reference, shares that one reborrow among every
 * request naming the buffer, and undoes it before the last one's callback
 * runs, so a client answered from the callback finds no grant of fs-manager's
 * beneath its buffer. fs-manager makes no attach or detach call.
 *
 * Host-buildable over any wasmos_sys_chan_kops_t:
 * tests/unit/test_fs_manager_link.c links it with the channel library and the
 * simulated kernel of chan_sim.c. */
#ifndef WASMOS_FS_MANAGER_LINK_H
#define WASMOS_FS_MANAGER_LINK_H

#include <stdint.h>

#include "wasmos/chan.h"

/* Induced CLOSEs (an ended client's release CLOSEs, discard CLOSEs) in flight
 * at once on one backend's control channel. Caused by other processes, so
 * their number is not fs-manager's to bound; the cap keeps the process
 * manager's requests from queuing behind more than this many of them. */
#define FSMGR_RELEASE_CLOSES_MAX 16u
/* Stream channels one sysfs backend's pool may hold (doc 33: 16 x 63 waiting
 * stream READs system-wide); the backend admits fs.vfs's holder 3 + 16. */
#define FSMGR_STREAM_CHANS_MAX 16u
/* The largest SQ record the control and data channels carry (doc 33,
 * "Params"): a WRITE's bytes travel in the record while 16 + length fits. */
#define FSMGR_LINK_MAX_REQUEST 4064u
/* An open still unanswered after this long is reported once. */
#define FSMGR_LINK_OPEN_LOG_MS 10000u

/* The channel a submission rides. */
typedef enum {
    FSMGR_LINK_CONTROL = 0,
    FSMGR_LINK_DATA = 2,
    FSMGR_LINK_STREAM = 3,
} fsmgr_link_kind_t;

/* Which channel carries a request that arrived as plain IPC (doc 33, "The
 * backend link"): a stream READ (a READ on a sysfs descriptor) the stream
 * pool; anything else from the process manager the control channel, whose
 * every request is the process manager's, fs-manager's own or a bounded
 * induced CLOSE; anything else from another process (the steps of its
 * FSMGR_IPC_* MOUNT or UNMOUNT) the data channel. A channel client's
 * requests ride the data channel too. */
fsmgr_link_kind_t fsmgr_link_choose(int from_process_manager, int stream_read);

/* Whether a request's source belongs to the process manager: its endpoint's
 * owner is the owner of the process manager's endpoint (`proc_owner`). A
 * source naming an endpoint the sender does not own is refused by the kernel,
 * so the test cannot be forged; anything the request's arguments say about a
 * context is not part of it. An unknown owner (negative) is never the process
 * manager. */
int fsmgr_link_is_process_manager(int32_t source_owner, int32_t proc_owner);

/* A link's state. */
typedef enum {
    FSMGR_LINK_OPENING = 1,  /* the control channel's open is outstanding */
    FSMGR_LINK_CONTROL_UP,   /* control is open; data not yet asked for */
    FSMGR_LINK_REST_OPENING, /* the data channel's open is outstanding */
    FSMGR_LINK_UP,           /* control and data open */
    FSMGR_LINK_FAILED,       /* an open was refused or failed */
    FSMGR_LINK_DOWN,         /* the backend ended, left its class, or was unmounted */
} fsmgr_link_state_t;

/* What a link reports to fs-manager. */
typedef enum {
    FSMGR_LINK_EV_CONTROL_UP = 1, /* control opened: send BACKEND_INFO */
    FSMGR_LINK_EV_UP,             /* data opened too: the link carries everything */
    FSMGR_LINK_EV_FAILED,         /* an open failed with `status`; the link is FAILED */
    FSMGR_LINK_EV_IDLE,           /* nothing but a quiesce is in flight on the link */
    FSMGR_LINK_EV_SLOW_OPEN,      /* an open is still unanswered after FSMGR_LINK_OPEN_LOG_MS */
} fsmgr_link_event_t;

typedef struct fsmgr_link fsmgr_link_t;
typedef struct fsmgr_links fsmgr_links_t;
typedef struct fsmgr_sub fsmgr_sub_t;
typedef struct fsmgr_stream fsmgr_stream_t;
typedef struct fsmgr_induced fsmgr_induced_t;

typedef struct {
    void (*on_event)(void* user, fsmgr_link_t* link, fsmgr_link_event_t event, int32_t status);
    /* The clock deadlines are read from, in milliseconds. */
    uint32_t (*now_ms)(void* user);
    /* An induced CLOSE the backend refused (diagnostic). */
    void (*on_close_refused)(void* user, fsmgr_link_t* link, uint32_t backend_fd, int32_t status);
} fsmgr_link_ops_t;

/* A submission's end: `status` 0 or the completion's packed code
 * (WASMOS_ERR_FS_SYMLINK_REDIRECT carries a result), or the library's
 * CANCELLED / CLOSED / PEER_GONE. `result` holds the result bytes for a
 * submission without a target (at most FSMGR_LINK_RESULT_MAX); it is valid
 * for the call. */
typedef void (*fsmgr_sub_cb)(void* user, int32_t status, const uint32_t reply[4],
                             const uint8_t* result, uint32_t result_length);

/* Largest result a submission without a target receives: one result chunk. */
#define FSMGR_LINK_RESULT_MAX 1024u
/* Largest result a stream READ without a target receives: a stream channel's
 * inline_bytes (doc 33, "Params"), at least fs-manager's limit_inline_bytes. */
#define FSMGR_LINK_STREAM_INLINE 256u

/* Submission flags. */
#define FSMGR_SUB_QUIESCE 0x1u /* an UNMOUNT quiesce: does not count as in flight */

struct fsmgr_sub {
    wasmos_sys_chan_op_t view; /* the caller-owned record the library fills */
    fsmgr_sub_t* next;         /* the stream wait FIFO, or the reap list */
    fsmgr_links_t* set;
    fsmgr_link_t* link;
    wasmos_sys_chan_t* chan;
    fsmgr_stream_t* stream;
    fsmgr_sub_cb cb;
    void* user;
    uint8_t state; /* FSMGR_SUB_* (fs_manager_link.c) */
    uint8_t kind;
    uint8_t flags;
    uint8_t induced;
    uint32_t induced_fd;
    /* A stream READ waiting for a pool channel: what it submits -- into
     * `target`, or with has_target 0 inline, at most `result_max` bytes. */
    uint32_t opcode;
    uint8_t* payload;
    uint32_t length;
    uint32_t result_max;
    uint8_t has_target;
    wasmos_sys_chan_target_t target;
};

struct fsmgr_stream {
    fsmgr_stream_t* next;
    fsmgr_link_t* link;
    wasmos_sys_chan_t chan;
    uint32_t subs; /* stream READs submitted on it, not yet ended */
    uint8_t closing;
};

struct fsmgr_induced {
    fsmgr_induced_t* next;
    uint32_t backend_fd;
};

struct fsmgr_link {
    fsmgr_link_t* next;
    fsmgr_links_t* set;
    uint32_t endpoint;
    int32_t pid;
    uint8_t state; /* fsmgr_link_state_t */
    uint8_t slow_logged;
    uint32_t open_since_ms;
    wasmos_sys_chan_t control;
    wasmos_sys_chan_t data;
    fsmgr_stream_t* streams;
    uint32_t stream_count;
    fsmgr_sub_t *stream_wait_head, *stream_wait_tail;
    /* Induced CLOSEs waiting for a place among FSMGR_RELEASE_CLOSES_MAX. */
    fsmgr_induced_t *induced_head, *induced_tail;
    uint32_t induced_queued;
    uint32_t induced_inflight;
    /* Submissions not yet ended, quiesces excluded; and all of them. */
    uint32_t inflight;
    uint32_t subs;
    void* user; /* fs-manager's (its backend identity while BACKEND_INFO runs) */
};

struct fsmgr_links {
    wasmos_sys_chan_client_t* cl;
    const fsmgr_link_ops_t* ops;
    void* user;
    fsmgr_link_t* links;
    fsmgr_sub_t* reap;
    uint8_t result[FSMGR_LINK_RESULT_MAX];
};

/* Set up an empty link set over the client core `cl` (its doorbell watched by
 * the caller, its hangups handed to it by the caller). */
void fsmgr_links_init(fsmgr_links_t* set, wasmos_sys_chan_client_t* cl, const fsmgr_link_ops_t* ops,
                      void* user);

/* The link to `endpoint` that is not DOWN, or NULL: a DOWN link is only
 * waiting for its channels and submissions to end, and a later sighting of its
 * endpoint (a reused id) is a new backend. */
fsmgr_link_t* fsmgr_link_find(fsmgr_links_t* set, uint32_t endpoint);

/* A backend was seen at `endpoint` (process `pid`, 0 when unknown). The first
 * sighting creates its link and starts the control channel's open; a later
 * one only updates pid and returns NULL. *out_status is 0, or the code of an
 * open that could not even start, which leaves the link FAILED (and reported
 * through EV_FAILED). Returns the new link, or NULL. */
fsmgr_link_t* fsmgr_link_sight(fsmgr_links_t* set, uint32_t endpoint, int32_t pid,
                               int32_t* out_status);

/* Open the data channel of a link whose control channel is up. EV_UP follows
 * when it is open, EV_FAILED when it fails. Returns 0 or the code of an open
 * that could not start (the link is then FAILED). */
int32_t fsmgr_link_open_rest(fsmgr_link_t* link);

/* Submit `opcode` with `payload` on `kind` of `link`. With `target` NULL the
 * result (at most `result_max` bytes, at most FSMGR_LINK_RESULT_MAX) goes
 * inline or into a result slice and reaches the callback; with a target it
 * goes into that range (submit_to). A stream READ without a target is inline
 * (result_max at most FSMGR_LINK_STREAM_INLINE; WASMOS_INVAL past it, as stream
 * channels have no result buffer). A stream READ that finds every pool
 * channel full waits in the link's FIFO, behind earlier ones, while the pool
 * opens another channel (up to FSMGR_STREAM_CHANS_MAX). Returns the
 * submission, whose callback runs exactly once; or NULL with *out_status the
 * refusal (the callback does not run): WASMOS_ERR_FS_BACKEND_IPC for a link or
 * channel that is not open, WASMOS_ERR_CHAN_NOT_ATTACHED for a target range
 * overlapping one an outstanding request holds, WASMOS_NOMEM, or the library's
 * other refusals. */
fsmgr_sub_t* fsmgr_link_submit(fsmgr_link_t* link, fsmgr_link_kind_t kind, uint32_t opcode,
                               const void* payload, uint32_t length, uint32_t result_max,
                               const wasmos_sys_chan_target_t* target, uint32_t flags,
                               fsmgr_sub_cb cb, void* user, int32_t* out_status);

/* End a submission early with WASMOS_ERR_CHAN_CANCELLED. One waiting in the
 * stream FIFO or the channel's backlog, and one admitted without a target
 * range, ends inside this call, so its callback may already have freed what
 * `user` names when it returns; one admitted with a target range ends when the
 * backend can no longer write it (its late completion, the close
 * acknowledgement or the hangup). Returns 1 when the backend never received
 * the request (it was still waiting), 0 when it did or the submission had
 * ended. Cancelling a submission that ended changes nothing. */
int fsmgr_link_cancel(fsmgr_sub_t* sub);

/* 1 while the backend has not received the submission (it waits in the stream
 * FIFO or the channel's backlog), so a cancel ends it inside the call; else 0. */
int fsmgr_link_waiting(const fsmgr_sub_t* sub);

/* Close `backend_fd` at the backend for nobody (an ended client's file, or the
 * file of an OPEN nobody will hear of): sent on the control channel while
 * fewer than FSMGR_RELEASE_CLOSES_MAX induced CLOSEs are in flight there,
 * otherwise queued and sent as those complete. A link that is not up drops
 * it: the backend's files went with it. */
void fsmgr_link_close_fd(fsmgr_link_t* link, uint32_t backend_fd);

/* Induced CLOSEs queued or in flight: files still open at the backend. */
uint32_t fsmgr_link_closes_owed(const fsmgr_link_t* link);

/* Submissions in flight on the link, quiesces excluded. */
uint32_t fsmgr_link_inflight(const fsmgr_link_t* link);

/* Fail the link as a refused open does: close every channel, drop the
 * induced CLOSEs, and report EV_FAILED with `status`. A FAILED link routes
 * nothing and stays, so a later sighting of its endpoint is ignored. */
void fsmgr_link_fail(fsmgr_link_t* link, int32_t status);

/* Take the link down: close every channel (its submissions end with
 * WASMOS_ERR_CHAN_CLOSED, a target range's at the backend's acknowledgement or
 * end), drop the induced CLOSEs, and free the link once nothing refers to it.
 * For a class REMOVE, an unmount's end, and a failed link. */
void fsmgr_link_down(fsmgr_link_t* link);

/* The caller handed the client core a WASMOS_IPC_HANGUP naming `endpoint`
 * (wasmos_sys_chan_client_on_message), which ended every channel to it: each
 * submission the backend completed before it ended ran with that completion,
 * every other with WASMOS_PEER_GONE. The link is DOWN. */
void fsmgr_link_on_hangup(fsmgr_links_t* set, uint32_t endpoint);

/* Once per turn, after wasmos_sys_chan_client_poll and outside every callback:
 * report slow opens, close idle extra stream channels, give back the result
 * of every ended submission and free it, and free DOWN links nothing refers
 * to. */
void fsmgr_links_poll(fsmgr_links_t* set);

/* Milliseconds until a slow open is due for its report, or -1 when none is.
 * The caller bounds its park with it. */
int32_t fsmgr_links_next_deadline_ms(fsmgr_links_t* set);

#endif
