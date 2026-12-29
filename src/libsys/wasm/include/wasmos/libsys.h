#ifndef WASMOS_LIBSYS_H
#define WASMOS_LIBSYS_H

#include <stdint.h>
/* printf is DECLARED here rather than pulled in from "stdio.h": the host unit
 * tests compile this header with the platform SDK on the include path, where
 * that name resolves to the system stdio and collides with the project's own
 * FILE (clang-diagnostic-error, caught by the lint gate). The signature matches
 * both declarations, so the wasm build still binds to libc's. */
int printf(const char* format, ...);

#include "string.h"
#include "wasmos/api.h"
#include "wasmos/ipc.h"
#include "wasmos/sha256.h"
#include "wasmos/libsys_string.h"
#include "wasmos/coroutine_wasm.h"
#include "wasmos_driver_abi.h"
#include "wasmos/chan.h"

#ifdef __cplusplus
extern "C" {
#endif

/* Fixed capacities of an event loop's two tables, both embedded by value in
 * wasmos_sys_event_loop_t so a guest needs no allocator. INTENT_MAX bounds the
 * replies that may be outstanding at once (intent_send fails once full);
 * HANDLER_MAX bounds the distinct message types that can carry a handler. */
#define WASMOS_SYS_INTENT_MAX 16
#define WASMOS_SYS_HANDLER_MAX 16
/* Endpoints a loop takes messages from besides its receiver endpoint
 * (wasmos_sys_event_loop_add_endpoint): a select set watches at most eight
 * endpoints (IPC_SELECT_EPS_MAX), the receiver being one. */
#define WASMOS_SYS_LOOP_EXTRA_ENDPOINTS 7

/* Doorbells a loop takes besides its message endpoints
 * (wasmos_sys_event_loop_add_doorbell). A process owns at most one client and
 * one service doorbell for all its completion channels
 * (docs/architecture/33-completion-ports.md, "Event-Loop Support").
 * TODO(#1085): the slots are a fixed array; a third doorbell is refused with
 * WASMOS_FULL. */
#define WASMOS_SYS_LOOP_DOORBELLS 2

/* Random-helper statuses are the packed hrng domain in abi/errors.yaml:
 * WASMOS_ERR_NONE (0) on success, else a negative WASMOS_ERR_HRNG_*. */

/* The callback of a doorbell, a timer or a pre-park hook. It runs on the
 * poller's stack and must not block. */
typedef void (*wasmos_sys_loop_fn)(void* user);

/* One doorbell slot: a notification endpoint the loop's owner owns, which
 * every poll takes (ipc_notification_take) and answers by running on_ring when
 * it was raised. endpoint is -1 for a free slot. */
typedef struct {
    int32_t endpoint;
    wasmos_sys_loop_fn on_ring;
    void* user;
} wasmos_sys_doorbell_t;

/* Caller-owned one-shot timer (wasmos_sys_event_loop_add_timer). While armed
 * it is linked into the loop's deadline-sorted list and must stay live; it is
 * unlinked before on_expire runs, so the callback may arm it again.
 * deadline_tick is a sched_ticks value, compared wrap-safe. */
typedef struct wasmos_sys_timer {
    struct wasmos_sys_timer* next;
    uint32_t deadline_tick;
    int32_t armed;
    wasmos_sys_loop_fn on_expire;
    void* user;
} wasmos_sys_timer_t;

/* Caller-owned hangup hook (wasmos_sys_event_loop_add_hangup_hook): on_hangup
 * runs for every WASMOS_IPC_HANGUP the loop delivers, after the intents are
 * released and before the type or default handler. The caller sets on_hangup
 * and user; `next` is the loop's. */
typedef struct wasmos_sys_hangup_hook {
    struct wasmos_sys_hangup_hook* next;
    void (*on_hangup)(void* user, const wasmos_ipc_message_t* msg);
    void* user;
} wasmos_sys_hangup_hook_t;

/* Caller-owned pre-park hook (wasmos_sys_event_loop_add_park_hook): on_park
 * runs immediately before every park of the loop. The caller sets on_park and
 * user; `next` is the loop's. */
typedef struct wasmos_sys_park_hook {
    struct wasmos_sys_park_hook* next;
    wasmos_sys_loop_fn on_park;
    void* user;
} wasmos_sys_park_hook_t;

/* One outstanding request awaiting the reply that carries `request_id`. The
 * slot is freed and cleared before on_resolve runs, so the callback may issue a
 * new intent through the same table. */
typedef struct {
    int32_t in_use;
    int32_t request_id;
    void (*on_resolve)(void* user, const wasmos_ipc_message_t* msg);
    void* user;
} wasmos_sys_intent_t;

/* Runs instead of on_resolve when an intent's reply can no longer come: the
 * kernel reported the end of the endpoint its request was sent to
 * (WASMOS_IPC_HANGUP naming it in arg0), and `status` is WASMOS_PEER_GONE. The
 * slot is freed before it runs, as for on_resolve. Registered per intent with
 * wasmos_sys_intent_on_reject. */
typedef void (*wasmos_sys_intent_reject_fn)(void* user, int32_t status);

/* Dispatch entry for unsolicited messages of one `msg_type`; unlike an intent
 * it stays registered across deliveries. */
typedef struct {
    int32_t in_use;
    int32_t msg_type;
    void (*on_message)(void* user, const wasmos_ipc_message_t* msg);
    void* user;
} wasmos_sys_handler_t;

/* Caller-owned reactor state for a receive endpoint and up to
 * WASMOS_SYS_LOOP_EXTRA_ENDPOINTS more (wasmos_sys_event_loop_add_endpoint), all
 * watched by the loop's one select set: a poll takes the next message from
 * whichever of them has one, and msg->destination says which. A delivered message is
 * matched against the intent table first -- by request_id AND by its source
 * being the endpoint that intent's request was sent to -- then against the
 * handler table by type, and otherwise goes to the default handler. Matching
 * the source matters because request ids are only unique per sender: another
 * peer's request that happens to carry the same id (its own counter, a fixed
 * id) is a message for a handler, never the answer this loop is waiting for
 * (#554).
 * A WASMOS_IPC_HANGUP releases every intent whose request went to the endpoint
 * it names in arg0 -- running the intent's reject callback, if it has one,
 * with WASMOS_PEER_GONE -- and then goes to the HANGUP handler or the default
 * handler like any message: no hangup is discarded (docs/architecture/09,
 * "Peer Hangup").
 * next_request_id is a per-loop counter handed out by intent_send(), which
 * keeps every id positive.
 *
 * poll_timeout_ms and on_timeout bound a park: with a positive poll_timeout_ms
 * a poll with nothing queued parks at most that long and runs on_timeout when
 * the wait itself times out on that bound. Zero (the default) parks until one of
 * the loop's endpoints is ready or a timer is due.
 *
 * The loop also keeps (docs/architecture/33-completion-ports.md, "Event-Loop
 * Support"):
 *  - doorbells: up to WASMOS_SYS_LOOP_DOORBELLS notification endpoints in its
 *    select set, outside the message rotation. Every poll takes each of them
 *    and runs the slot's callback for a raised one, whether or not the poll
 *    also received a message, so steady message traffic cannot starve them;
 *  - timers: caller-owned one-shot records on a deadline-sorted list. A park
 *    is bounded by the earliest one, and every poll runs the expired ones after
 *    its wait and before it dispatches;
 *  - hangup hooks: caller-owned records, each run on every WASMOS_IPC_HANGUP;
 *  - pre-park hooks: caller-owned records, each run immediately before every
 *    park, ahead of the park's bound, so a timer a hook arms bounds that park.
 *
 * Every callback runs on the poller's stack, like the message handlers, so it
 * must not block; the useful thing for it to do is settle a promise. Fields are
 * appended after the tables so a binding that mirrors this layout only grows at
 * the end -- src/libc/{go/coroutine.go,rust/coroutine.rs,zig/coroutine.zig} do,
 * and tests/unit/test_go_abi_sizes.c asserts the Go blob still matches. The
 * native loop (wasmos_sys_native_event_loop_t) keeps the same four. */
typedef struct {
    int32_t receiver_endpoint;
    int32_t select_id; /* select-set watching receiver_endpoint; -1 if not created */
    int32_t next_request_id;
    void (*default_on_message)(void* user, const wasmos_ipc_message_t* msg);
    void* default_user;
    wasmos_sys_intent_t intents[WASMOS_SYS_INTENT_MAX];
    wasmos_sys_handler_t handlers[WASMOS_SYS_HANDLER_MAX];
    int32_t poll_timeout_ms; /* 0 = park until a message arrives */
    void (*on_timeout)(void* user);
    void* timeout_user;
    /* The endpoint each intent's request was sent to, which its reply must come
     * from; parallel to `intents` and appended after the fields above so the
     * mirrored layouts only grow at the end. */
    int32_t intent_destination[WASMOS_SYS_INTENT_MAX];
    /* Endpoints added with wasmos_sys_event_loop_add_endpoint, extra_count of
     * them, and where the next take starts (round robin, so one busy endpoint
     * cannot starve the others). Appended last, like intent_destination. */
    int32_t extra_endpoints[WASMOS_SYS_LOOP_EXTRA_ENDPOINTS];
    int32_t extra_count;
    int32_t take_cursor;
    /* Each intent's reject callback (wasmos_sys_intent_on_reject), NULL for
     * none; parallel to `intents` and appended last, like intent_destination. */
    wasmos_sys_intent_reject_fn intent_on_reject[WASMOS_SYS_INTENT_MAX];
    /* Doorbell slots, doorbell_count of them in use; armed timers, earliest
     * deadline first; hangup and pre-park hooks in registration order. All
     * appended last, like intent_destination. */
    wasmos_sys_doorbell_t doorbells[WASMOS_SYS_LOOP_DOORBELLS];
    int32_t doorbell_count;
    wasmos_sys_timer_t* timers;
    wasmos_sys_hangup_hook_t* hangup_hooks;
    wasmos_sys_park_hook_t* park_hooks;
} wasmos_sys_event_loop_t;

/* Caller-owned bridge between one non-blocking IPC intent and a local future.
 * The reply is copied into the record before settlement, so the pointer the
 * future resolves with stays valid for the record's lifetime. reply_status
 * returns zero to resolve, a negative status to reject with it, or
 * WASMOS_SYS_IPC_FUTURE_RESENT when it has sent a request on the same record
 * (wasmos_sys_wasm_ipc_future_send) -- the same one again, or the next of an
 * exchange the record carries from start to end: that reply settles nothing
 * and the future waits for the next one. Any other value -- RESENT with no request in
 * flight included -- rejects.
 * Cancellation only stops local reply tracking; transport work may still
 * complete, and a late reply then falls through to the loop's type handler or
 * default handler like any unsolicited message.
 *
 * The bridge follows the server it sends to: every send first awaits the
 * destination (wasmos_ipc_peer_await on the source endpoint), so the kernel
 * reports the server's end on the source endpoint even if it never answered,
 * and that hangup rejects every future addressed to it with WASMOS_PEER_GONE.
 * A destination with no owner left rejects the future with WASMOS_PEER_GONE
 * and nothing is sent. The source endpoint must be one of the loop's
 * endpoints, as for any intent whose reply the loop is to deliver. */
typedef int32_t (*wasmos_sys_wasm_ipc_future_reply_status_fn)(void* user,
                                                              const wasmos_ipc_message_t* reply);
#define WASMOS_SYS_IPC_FUTURE_RESENT 1

/* `active` is set between a successful send and the reply (or a cancel);
 * `reply` holds the last delivered message and is the value the future
 * resolves with. */
typedef struct {
    wasmos_future_t future;
    wasmos_promise_t promise;
    wasmos_sys_event_loop_t* loop;
    wasmos_ipc_message_t reply;
    wasmos_sys_wasm_ipc_future_reply_status_fn reply_status;
    void* user;
    int32_t request_id;
    uint8_t active;
} wasmos_sys_wasm_ipc_future_t;

/* The libsys fs layer (src/libsys/wasm/fs_wasm.c): filesystem requests on the
 * fs channel of an event loop (docs/architecture/33-completion-ports.md,
 * "First User: fs-manager"). Each loop that makes a file request has one fs
 * channel of its own, opened to fs-manager at the loop's first request with
 * libc's params (WASMOS_SYS_FS_CHAN_*); requests made before the open
 * completes wait for it and are submitted when it does. A channel that has
 * ended (fs-manager's hangup), or a request naming another fs-manager
 * endpoint than the channel's (fs-manager restarted, #817), opens a new
 * channel at the next request. A request's future settles only while its own
 * loop runs.
 *
 * Result targets: a result of at most WASMOS_SYS_FS_CHAN_INLINE_BYTES rides
 * inline in its completion, one of at most WASMOS_SYS_FS_SLICE_MAX takes a
 * slice of the channel's result buffer, and a larger one goes to the loop's
 * read buffer, a transfer buffer the layer acquires (never maps) and attaches
 * WRITE once. Write data rides in the request up to
 * WASMOS_SYS_FS_WRITE_INLINE_MAX bytes; more goes through the loop's write
 * buffer, attached READ once. Each I/O buffer is sized at its first use, a
 * power of two from WASMOS_SYS_FS_IO_MIN to WASMOS_SYS_FS_IO_MAX, grown only
 * while no request holds it, and held by one request at a time: a READ or
 * READDIR finding the read buffer held, or a WRITE finding the write buffer
 * held, asks for less (a READ or READDIR at most WASMOS_SYS_FS_SLICE_MAX
 * bytes, a WRITE at most WASMOS_SYS_FS_WRITE_INLINE_MAX), so its answer is a
 * short count, and so does one whose buffer cannot be had (the acquire or the
 * attachment refused); any other request needing the read buffer waits for
 * it, and rejects with the acquire's or the attachment's code when it cannot
 * be had. A buffer given back is released once fs-manager's borrow of it is
 * undone (an unborrow the kernel refuses while it is DMA mapped is retried at
 * later polls of the loop's channel client). No
 * request carries a deadline: one ends by its completion, by the fd's CLOSE,
 * by its caller's cancel (wasmos_sys_wasm_fs_request_cancel), or by
 * fs-manager's end (doc 33 "No deadline on fd I/O"). */
#define WASMOS_SYS_FS_CHAN_SQ_BYTES 4096u
#define WASMOS_SYS_FS_CHAN_CQ_ENTRIES 32u
#define WASMOS_SYS_FS_CHAN_INLINE_BYTES 256u
#define WASMOS_SYS_FS_CHAN_MAX_REQUEST 4064u
#define WASMOS_SYS_FS_CHAN_RESULT_BYTES 16384u
/* The largest result a slice carries: a quarter of the result buffer, so a
 * READ held by a stream that waits for input leaves room for other slices. */
#define WASMOS_SYS_FS_SLICE_MAX 4096u
/* The most write data a WRITE carries in its request: max_request less the
 * wasmos_fs_write_req_t header. */
#define WASMOS_SYS_FS_WRITE_INLINE_MAX (WASMOS_SYS_FS_CHAN_MAX_REQUEST - 16u)
/* The I/O buffers' sizes, and the most one READ or WRITE moves: a backend
 * clamps a transfer to 2 MiB in any case (doc 33 "Completion encoding"). */
#define WASMOS_SYS_FS_IO_MIN 65536u
#define WASMOS_SYS_FS_IO_MAX 2097152u

typedef struct wasmos_sys_wasm_fs_request wasmos_sys_wasm_fs_request_t;

/* A callback-form request's end (wasmos_sys_wasm_fs_request_send_cb): run
 * once, from a later poll of the request's loop or from the cancel that ended
 * it, with 0 when the request completed (its reply words in request->reply)
 * or the packed code it ended with. The record is idle when it runs, so the
 * callback may send it again or free it. */
typedef void (*wasmos_sys_wasm_fs_done_fn)(void* user, wasmos_sys_wasm_fs_request_t* request,
                                           int32_t status);

/* One filesystem request, caller-owned and live until it settles: its future
 * settles, or, in the callback form, its callback runs.
 * The future resolves with (uintptr_t)&reply once the request completes with
 * status 0: `reply` holds the completion's four reply words in arg0..arg3
 * (abi/opcodes.yaml, the FS_IPC_* completions: OPEN's fd, READ's and WRITE's
 * byte count, STAT's size and mode, READDIR's bytes, entries and cursor in
 * arg1..arg3), with type FS_IPC_RESP. It rejects with the completion's packed
 * code, or with the channel's: WASMOS_PEER_GONE when fs-manager ends first,
 * the open's code when the loop's fs channel cannot be opened, WASMOS_NOMEM,
 * WASMOS_ERR_CHAN_CANCELLED when its caller cancelled it.
 * The fields after `reply` are the layer's. */
struct wasmos_sys_wasm_fs_request {
    wasmos_future_t future;
    wasmos_promise_t promise;
    wasmos_ipc_message_t reply;
    /* ---- */
    wasmos_sys_wasm_fs_request_t* next; /* the channel's waiting list, or the ended list */
    void* link;                         /* the loop's fs channel */
    void* op;                           /* SUBMITTED: the layer's record of the submission */
    uint8_t* payload;                   /* the request record, library heap, until submitted */
    const void* src;                    /* WRITE: the data */
    void* dst;                          /* where the result is copied */
    wasmos_sys_wasm_fs_done_fn done;    /* the callback form's callback; NULL: the future */
    void* user;                         /* done's argument */
    uint32_t opcode;
    uint32_t length;     /* payload bytes; WRITE: data bytes */
    uint32_t result_max; /* the result's capacity at dst */
    uint32_t fd;         /* WRITE */
    uint8_t state;       /* WASMOS_SYS_FS_REQUEST_* */
    uint8_t may_shorten; /* READ, READDIR, WRITE: asks for less when its buffer is held */
    uint8_t reserved[2];
};

/* wasmos_sys_wasm_fs_request_t.state. */
#define WASMOS_SYS_FS_REQUEST_IDLE 0u      /* settled, or never sent */
#define WASMOS_SYS_FS_REQUEST_WAITING 1u   /* on its channel's waiting list */
#define WASMOS_SYS_FS_REQUEST_SUBMITTED 2u /* on the channel */
#define WASMOS_SYS_FS_REQUEST_ENDED 3u     /* ended; its callback has not run yet */

typedef struct wasmos_sys_random_request wasmos_sys_random_request_t;
/* Runs once per entropy request, with the packed hrng status (0 on success).
 * The request record and its destination buffer are the caller's again once it
 * returns. */
typedef void (*wasmos_sys_random_complete_fn)(void* user, int32_t status);

/* Caller-owned state of one entropy request. The hrng service caps a single
 * reply at HRNG_MAX_BYTES_PER_REQ and the transfer buffer caps it further, so
 * `len` bytes are gathered as a chain of `chunk_max`-sized intents, with `done`
 * counting the bytes already copied to `out`. float_out is set only by
 * random_float_async(), which draws into float_word and converts on completion.
 * Fields are runtime state: initialise via one of the *_async starters, not by
 * hand. */
struct wasmos_sys_random_request {
    wasmos_sys_event_loop_t* loop;
    int32_t hrng_endpoint;
    int32_t buffer_id;
    int32_t chunk_max;
    int32_t len;
    int32_t done;
    uint8_t* out;
    uint32_t float_word;
    float* float_out;
    wasmos_sys_random_complete_fn on_complete;
    void* user;
};

/*
 * The three outcomes of a timed select wait, which its int32_t return conflates.
 *
 * Ready and timeout are both ordinary: the caller loops and re-polls either way.
 * A FAILURE is not, and is the reason this exists -- a failed wait returns
 * IMMEDIATELY, so a loop that cannot tell it from a timeout stops parking and
 * spins at full speed. Callers must not discard the return.
 */
typedef enum {
    WASMOS_SYS_WAIT_READY = 0,   /* an endpoint became ready; its id was returned */
    WASMOS_SYS_WAIT_TIMEOUT = 1, /* the window elapsed with nothing ready */
    WASMOS_SYS_WAIT_FAILED = 2,  /* the wait could not be performed at all */
} wasmos_sys_wait_result_t;

/* Classify the return of wasmos_ipc_select_wait_timeout() (or any wait sharing
 * that convention): a non-negative value is the ready endpoint id, WASMOS_TIMEOUT
 * (-5) is an elapsed window, and every other negative value is a failure. */
static inline wasmos_sys_wait_result_t wasmos_sys_wait_classify(int32_t rc) {
    if (rc >= 0) {
        return WASMOS_SYS_WAIT_READY; /* endpoint 0 is an endpoint, not an error */
    }
    return rc == WASMOS_TIMEOUT ? WASMOS_SYS_WAIT_TIMEOUT : WASMOS_SYS_WAIT_FAILED;
}

/* True while the wait actually blocked. The question a polling loop needs to
 * ask, because the answer decides whether continuing is a park or a spin. */
static inline int wasmos_sys_wait_parked(int32_t rc) {
    return wasmos_sys_wait_classify(rc) != WASMOS_SYS_WAIT_FAILED;
}

/* Block on `reply_endpoint` until a message carrying `request_id` arrives, copy
 * it to out_reply (optional) and return 0; returns the receive's negative code
 * (abi/hostcalls.yaml ipc_recv_messages) as soon as the blocking receive fails.
 * Messages with any other request_id are consumed and
 * DISCARDED, so this belongs on a private reply endpoint, never on a live
 * service endpoint where it would silently drop incoming requests. It does not
 * check the sender, so a request_id must be unique per reply endpoint. */
/* TODO(#139): a synchronous wait: the caller's loop serves nothing until it ends,
 * so a peer that needs the caller to answer first deadlocks both. */
static inline int32_t wasmos_sys_ipc_recv_matching(int32_t reply_endpoint, int32_t request_id,
                                                   wasmos_ipc_message_t* out_reply) {
    for (;;) {
        wasmos_ipc_message_t msg;
        int32_t rc = wasmos_ipc_recv_message(reply_endpoint, &msg);
        if (rc < 0) {
            return rc;
        }
        if (msg.request_id != request_id) {
            continue;
        }
        if (out_reply) {
            *out_reply = msg;
        }
        return 0;
    }
}

/* The event loop's functions below are defined by
 * src/shared/libsys/event_loop.c, the one source of both runtimes' loops,
 * which libc.a and libc.wlp carry (docs/architecture/14-libsys-and-service-runtime.md,
 * "Shared Sources"). */

/* Bind a caller-owned loop to `receiver_endpoint` and clear both tables.
 * `request_id_base` seeds the counter intent_send() draws from, so concurrent
 * loops in one process must use disjoint ranges. Ignores a NULL loop; a
 * negative receiver_endpoint is accepted but leaves the loop with no select-set
 * and nothing to drain. */
void wasmos_sys_event_loop_init(wasmos_sys_event_loop_t* loop, int32_t receiver_endpoint,
                                int32_t request_id_base);

/* Install the fallback handler for messages that match no intent and no typed
 * handler. Returns 0 on success, WASMOS_ERR_LIBSYS_BAD_ARGS for a NULL loop or
 * callback. Replaces any previous default. */
int32_t wasmos_sys_event_set_default(wasmos_sys_event_loop_t* loop,
                                     void (*on_message)(void* user,
                                                        const wasmos_ipc_message_t* msg),
                                     void* user);

/* Take messages from `endpoint` as well as from the receiver endpoint: it joins
 * the loop's select set, poll() parks until any of the loop's endpoints has a
 * message, and poll()/drain() deliver from each in turn. A handler tells them
 * apart by msg->destination; an intent's reply is matched as always, by request
 * id and by coming from the endpoint its request went to, whichever of the
 * loop's endpoints the request was sent from. A select set has no removal, so
 * an endpoint stays with the loop for the loop's life (destroying the endpoint
 * just leaves nothing to take from it). Returns WASMOS_ERR_NONE;
 * WASMOS_INVAL for a NULL loop, a negative endpoint or one the loop already
 * takes from (its receiver, an added endpoint or a doorbell); WASMOS_FULL past
 * WASMOS_SYS_LOOP_EXTRA_ENDPOINTS; WASMOS_NOENT
 * when the loop has no select set (init could not create one); or the
 * select_add failure. */
int32_t wasmos_sys_event_loop_add_endpoint(wasmos_sys_event_loop_t* loop, int32_t endpoint);

/* Take the doorbell `endpoint` as well: it joins the loop's select set, so a
 * park returns when it is raised, and every poll()/drain() takes it
 * (ipc_notification_take) and runs on_ring(user) when it was raised. It is
 * never received from and is not in the message rotation. `endpoint` is a
 * notification endpoint the caller owns (ipc_notification_create). A select set
 * has no removal, so a doorbell stays with the loop for the loop's life.
 * Returns WASMOS_ERR_NONE; WASMOS_INVAL for a NULL loop or callback, a negative
 * endpoint, or one the loop already takes from; WASMOS_FULL past
 * WASMOS_SYS_LOOP_DOORBELLS; WASMOS_NOENT when the loop has no select set; or
 * the select_add failure. */
int32_t wasmos_sys_event_loop_add_doorbell(wasmos_sys_event_loop_t* loop, int32_t endpoint,
                                           wasmos_sys_loop_fn on_ring, void* user);

/* Unlink `timer` from the loop's list if it is armed there. A timer that is not
 * armed is left alone, so cancelling twice, or cancelling a timer that has
 * already expired, is harmless. */
void wasmos_sys_event_loop_cancel_timer(wasmos_sys_event_loop_t* loop, wasmos_sys_timer_t* timer);

/* Arm the caller-owned `timer` to run on_expire(user) once, deadline_ms
 * milliseconds from now, converted to scheduler ticks (WASMOS_SCHED_TICK_HZ)
 * rounding up. A timer that is already armed is re-armed. A park of the loop
 * is bounded by its earliest timer, and a poll runs every expired timer after
 * its wait, before it dispatches. The record must stay live until it expires
 * or is cancelled (wasmos_sys_event_loop_cancel_timer). Returns WASMOS_ERR_NONE,
 * or WASMOS_ERR_LIBSYS_BAD_ARGS for a NULL loop, timer or callback, or a
 * negative deadline_ms. */
int32_t wasmos_sys_event_loop_add_timer(wasmos_sys_event_loop_t* loop, wasmos_sys_timer_t* timer,
                                        int32_t deadline_ms, wasmos_sys_loop_fn on_expire,
                                        void* user);

/* Add the caller-owned `hook`, whose on_hangup and user the caller has set, to
 * the loop's hangup hooks: on_hangup runs for every WASMOS_IPC_HANGUP the loop
 * delivers, after the intents addressed to the ended endpoint are released and
 * before the type or default handler. Hooks run in the order they were added;
 * the list has no size limit. Adding a hook that is already on the list changes
 * nothing. Returns WASMOS_ERR_NONE, or WASMOS_ERR_LIBSYS_BAD_ARGS for a NULL
 * loop, hook or callback. */
int32_t wasmos_sys_event_loop_add_hangup_hook(wasmos_sys_event_loop_t* loop,
                                              wasmos_sys_hangup_hook_t* hook);

/* Remove `hook` from the loop's hangup hooks; a hook not on the list is left
 * alone. */
void wasmos_sys_event_loop_remove_hangup_hook(wasmos_sys_event_loop_t* loop,
                                              wasmos_sys_hangup_hook_t* hook);

/* Add the caller-owned `hook`, whose on_park and user the caller has set, to
 * the loop's pre-park hooks: on_park runs immediately before every park of the
 * loop, ahead of the park's bound, in the order the hooks were added. A hook may
 * remove itself from its callback, never another hook: the pass reads the next
 * hook before it runs one, so removing (or freeing) a later hook from a callback
 * cuts the pass short or runs a freed record. Adding a hook that is already on
 * the list changes nothing. Returns WASMOS_ERR_NONE, or
 * WASMOS_ERR_LIBSYS_BAD_ARGS for a NULL loop, hook or callback. */
int32_t wasmos_sys_event_loop_add_park_hook(wasmos_sys_event_loop_t* loop,
                                            wasmos_sys_park_hook_t* hook);

/* Remove `hook` from the loop's pre-park hooks; a hook not on the list is left
 * alone. */
void wasmos_sys_event_loop_remove_park_hook(wasmos_sys_event_loop_t* loop,
                                            wasmos_sys_park_hook_t* hook);

/* Register (or replace) the handler for `msg_type`. Returns 0 on success,
 * WASMOS_ERR_LIBSYS_BAD_ARGS for a NULL loop or callback, or
 * WASMOS_ERR_LIBSYS_HANDLER_TABLE_FULL when all WASMOS_SYS_HANDLER_MAX slots are
 * taken by other types. Registering the same type again rewrites its callback
 * and user pointer rather than consuming a second slot. */
int32_t wasmos_sys_event_register(wasmos_sys_event_loop_t* loop, int32_t msg_type,
                                  void (*on_message)(void* user, const wasmos_ipc_message_t* msg),
                                  void* user);

/* Send a request and register `on_resolve` for the reply that carries the
 * allocated request_id and comes from `destination_endpoint`; the id is
 * reported through out_request_id (optional).
 * Non-blocking: the reply is delivered from wasmos_sys_event_loop_poll().
 * Returns 0 on success; WASMOS_ERR_LIBSYS_BAD_ARGS for a NULL loop or callback,
 * WASMOS_ERR_LIBSYS_INTENT_TABLE_FULL when every intent slot is pending, or the
 * status of a send that failed. On any failure no slot is held and no callback
 * will run. The request_id counter advances even on a failed send. Ids are
 * positive, as wasmos_sys_intent_cancel requires: the id after INT32_MAX is 1,
 * and a counter at 0 or below (a base of 0) hands out 1. */
int32_t wasmos_sys_intent_send(wasmos_sys_event_loop_t* loop, int32_t destination_endpoint,
                               int32_t source_endpoint, int32_t type, int32_t arg0, int32_t arg1,
                               int32_t arg2, int32_t arg3,
                               void (*on_resolve)(void* user, const wasmos_ipc_message_t* msg),
                               void* user, int32_t* out_request_id);

/* intent_send() with a caller-chosen `request_id`, for protocols where the id
 * is derived rather than allocated. It must be positive and must not already be
 * pending on this loop; the loop's own counter is left untouched, so a caller
 * mixing both forms is responsible for keeping the ranges disjoint. Returns 0
 * on success; WASMOS_ERR_LIBSYS_BAD_ARGS for a NULL loop or callback or a
 * non-positive id, WASMOS_ERR_LIBSYS_DUPLICATE_REQUEST_ID for an id already
 * pending, WASMOS_ERR_LIBSYS_INTENT_TABLE_FULL, or the status of a send that
 * failed. */
int32_t wasmos_sys_intent_send_with_request_id(
    wasmos_sys_event_loop_t* loop, int32_t destination_endpoint, int32_t source_endpoint,
    int32_t request_id, int32_t type, int32_t arg0, int32_t arg1, int32_t arg2, int32_t arg3,
    void (*on_resolve)(void* user, const wasmos_ipc_message_t* msg), void* user);

/* Drop local tracking of a pending request so its callback can no longer run.
 * The request itself is not recalled: a reply that arrives afterwards matches
 * no intent and falls through to the type handler or the default handler.
 * Silently does nothing for a NULL loop, a non-positive id, or an id that is
 * not pending. */
void wasmos_sys_intent_cancel(wasmos_sys_event_loop_t* loop, int32_t request_id);

/* Give the pending intent `request_id` a reject callback: it runs, with
 * WASMOS_PEER_GONE, instead of on_resolve when the kernel reports the end of
 * the endpoint the request was sent to, and receives the intent's user
 * pointer. An intent without one is released by that hangup with no callback.
 * Call it right after the send, before the loop is polled again. Returns 0;
 * WASMOS_ERR_LIBSYS_BAD_ARGS for a NULL loop or a non-positive id; WASMOS_NOENT
 * for an id that is not pending. */
int32_t wasmos_sys_intent_on_reject(wasmos_sys_event_loop_t* loop, int32_t request_id,
                                    wasmos_sys_intent_reject_fn on_reject);

/* ---------------------------------------------------- service-name watches
 *
 * A watch follows the binding of one service NAME: it reports the endpoint the
 * name is bound to now, if any, and again every time the name is bound anew --
 * a provider that restarts and registers its name again is reported without the
 * client asking. It is the persistent form; an await (below) is the one-shot
 * form, a future that resolves with the first endpoint.
 *
 * Mechanism (docs/architecture/09-process-and-ipc.md, "Service Registry"): a
 * watch SUBSCRIBES to the name first and LOOKS IT UP second, so a registration
 * that lands between the two is not lost. The lookup's hit and every
 * SVC_IPC_NAME_EVENT go through one path, which reports an endpoint only when it
 * differs from the last one reported. Every request is a loop intent: nothing
 * blocks, and replies and events are delivered from wasmos_sys_event_loop_poll().
 *
 * A bound name only says a provider registered it. Names are never removed, so
 * a provider that died leaves its name bound to a dead endpoint until another
 * registers it; a client learns of the death from WASMOS_IPC_HANGUP on the
 * endpoint it was using, not from the watch. */

typedef struct wasmos_sys_svc_watch wasmos_sys_svc_watch_t;
/* Runs each time the watched name is bound to an endpoint different from the
 * last one reported. */
typedef void (*wasmos_sys_svc_bind_fn)(void* user, wasmos_sys_svc_watch_t* watch, int32_t endpoint);
/* Runs once when a watch ends on its own: its deadline passed before a bind
 * (WASMOS_ERR_PROC_PM_SVC_AWAIT_TIMEOUT), a request to the process manager
 * failed, or the process manager ended with one outstanding
 * (WASMOS_PEER_GONE). The watch is already stopped when this runs, so the record is the
 * caller's again and may be restarted from inside the callback. */
typedef void (*wasmos_sys_svc_fail_fn)(void* user, wasmos_sys_svc_watch_t* watch, int32_t status);

/* The watches of one event loop. It owns the loop's SVC_IPC_NAME_EVENT handler
 * slot and routes each event to its watch by cookie, so a loop carries at most
 * one set. Caller-owned; must outlive every watch started on it. */
typedef struct {
    wasmos_sys_event_loop_t* loop;
    int32_t proc_endpoint;
    uint32_t next_cookie;
    wasmos_sys_svc_watch_t* head; /* active watches, next-linked */
} wasmos_sys_svc_watch_set_t;

/* Caller-owned record of one watch. Runtime state; set up by
 * wasmos_sys_svc_watch_start(), not by hand -- but ZERO it before its first
 * start, because start refuses a record whose `active` byte is set. `endpoint`
 * is the last endpoint reported, -1 until the first bind. */
struct wasmos_sys_svc_watch {
    wasmos_sys_svc_watch_set_t* set;
    wasmos_sys_svc_watch_t* next;
    wasmos_sys_svc_bind_fn on_bind;
    wasmos_sys_svc_fail_fn on_fail;
    void* user;
    int32_t endpoint;
    int32_t buffer_id;         /* subscription descriptor; held until the reply */
    int32_t subscribe_request; /* pending intent ids, 0 when none */
    int32_t lookup_request;
    uint32_t cookie;
    uint32_t deadline_tick; /* sched_ticks value; meaningful iff has_deadline */
    uint8_t has_deadline;
    uint8_t active;
    char name[WASMOS_SVC_NAME_MAX];
};

/* One-shot form: a future resolved with the first endpoint the name is bound
 * to (as a uintptr_t), or rejected with the failure status of its watch.
 * Caller-owned; set up by wasmos_sys_svc_await_start(). */
typedef struct {
    wasmos_sys_svc_watch_t watch;
    wasmos_future_t future;
    wasmos_promise_t promise;
} wasmos_sys_svc_await_t;

/* Bind a set to `loop`, which must already be initialised, and install the
 * SVC_IPC_NAME_EVENT handler on it. Returns 0, WASMOS_ERR_LIBSYS_BAD_ARGS for a
 * NULL argument, or WASMOS_ERR_LIBSYS_HANDLER_TABLE_FULL. */
int32_t wasmos_sys_svc_watch_set_init(wasmos_sys_svc_watch_set_t* set,
                                      wasmos_sys_event_loop_t* loop, int32_t proc_endpoint);

/* Start following `name`. A positive timeout_ms gives the watch a deadline that
 * a first bind must beat, enforced by wasmos_sys_svc_watch_set_expire(); 0
 * waits indefinitely. Once bound, a watch has no deadline. on_fail may be NULL.
 *
 * The name is limited to 16 characters, the packed SVC_IPC_LOOKUP_REQ's
 * capacity.
 * TODO: a longer name is refused rather than watched by events alone; a
 * descriptor-based lookup would lift the limit.
 *
 * Returns 0 once the subscription is on its way, WASMOS_ERR_LIBSYS_BAD_ARGS for
 * invalid arguments or a watch that is already active,
 * WASMOS_ERR_PROC_PM_SVC_WATCH_NO_BUFFER when the
 * descriptor could not be staged, or WASMOS_ERR_PROC_PM_SVC_WATCH_SEND when the
 * request could not be sent. On any non-zero return the record is inactive. */
int32_t wasmos_sys_svc_watch_start(wasmos_sys_svc_watch_set_t* set, wasmos_sys_svc_watch_t* watch,
                                   const char* name, int32_t timeout_ms,
                                   wasmos_sys_svc_bind_fn on_bind, wasmos_sys_svc_fail_fn on_fail,
                                   void* user);

/* Stop a watch: drop its subscription and its local tracking. No callback runs
 * for it afterwards, and the record is the caller's again. A reply to a request
 * it had in flight then matches no intent and reaches the loop's type or default
 * handler, like any cancelled intent. A NULL or inactive watch is ignored. */
void wasmos_sys_svc_watch_stop(wasmos_sys_svc_watch_t* watch);

/* Forget the endpoint last reported, so the next bind is reported even when it
 * names the SAME endpoint. Call it when that endpoint's provider is known to be
 * gone (WASMOS_IPC_HANGUP): endpoint ids are reused, so a restarted provider can
 * come back on the id its predecessor had, and the dedupe would hide it. The
 * watch stays active. A NULL or inactive watch is ignored. */
void wasmos_sys_svc_watch_forget(wasmos_sys_svc_watch_t* watch);

/* Fail every watch of the set whose deadline has passed, with
 * WASMOS_ERR_PROC_PM_SVC_AWAIT_TIMEOUT. The set has no clock of its own (a
 * loop has one timeout hook, and it belongs to the loop's owner): call this from
 * the loop's on_timeout, with poll_timeout_ms set no longer than the precision
 * the deadlines need, and after each poll when traffic may keep the loop from
 * ever timing out. */
void wasmos_sys_svc_watch_set_expire(wasmos_sys_svc_watch_set_t* set);

/* Start an await for `name` and return its future, or NULL for invalid
 * arguments. A start that fails after validation returns the future ALREADY
 * REJECTED with the start's status, as wasmos_sys_wasm_ipc_future_send does.
 * timeout_ms is as for wasmos_sys_svc_watch_start. */
wasmos_future_t* wasmos_sys_svc_await_start(wasmos_sys_svc_watch_set_t* set,
                                            wasmos_sys_svc_await_t* await, const char* name,
                                            int32_t timeout_ms);

/* ---- sysfs owners (docs/architecture/40-sysfs.md) ----
 *
 * The owner side of the sysfs protocol for a service that registers nodes in
 * /sys and renders their values: it finds sysfs through the `sysfs` class,
 * sends the owner's registrations and unregistrations, registers everything
 * again whenever a sysfs appears, and answers SYSFS_RENDER_REQ by calling the
 * owner's render function with the node's token.
 *
 * Mechanism. The helper subscribes to the class first and enumerates it
 * second, so a sysfs that registers between the two is still seen. Every
 * request is a loop intent or a handler on the owner's event loop: nothing
 * blocks, and answers and renders are served from wasmos_sys_event_loop_poll().
 * One request to sysfs is in flight at a time, so they are applied in the
 * order they were made; requests made meanwhile wait in a queue held in a
 * transfer buffer the helper owns, which grows as needed, so the helper needs
 * no allocator. Each REGISTER descriptor is a buffer the owner owns and lends
 * READ, released when sysfs answers (docs/architecture/12-dma-transfers.md).
 *
 * Batching. One REGISTER carries one subtree: a queued add and the adds after
 * it whose parent is a node of that request. An add attached anywhere else
 * starts the next request. sysfs applies a request whole or not at all, so a
 * refusal costs the subtree it was for -- typically one record and its
 * attributes -- and the requests after it are still sent.
 *
 * Replay. A sysfs starts empty (40-sysfs.md, "Lifetimes"): when one appears,
 * through the class lookup or an SVC_CLASS_EVENT_ADD, the queue is dropped and
 * on_replay runs, in which the owner adds its whole tree again from its own
 * tables. While no sysfs is known, adds and unregisters are dropped: the next
 * replay restates the tree. When the sysfs goes (SVC_CLASS_EVENT_REMOVE, or
 * its hangup while a request to it is in flight), what was lent to it is
 * released and the queue dropped. The process manager's end while the class
 * subscription or lookup is outstanding releases the class name staged for it
 * and is reported through on_refused; no sysfs is found after that.
 *
 * The helper serves LEAF renders and, once wasmos_sys_sysfs_owner_serve_streams
 * is called, STREAM requests (40-sysfs.md, "Owner Streams"). It answers
 * SYSFS_LIST_REQ and SYSFS_LOOKUP_REQ with WASMOS_ERR_SYSFS_BAD_REQUEST, so an
 * owner using it registers no LISTED_DIR. A render or stream request whose
 * buffer is not the requesting sysfs's own lend -- READ|WRITE for a render,
 * READ for a stream request -- is refused WASMOS_ERR_SYSFS_BAD_REQUEST without
 * being read (wasmos_xfer_buffer_lent_by). Native services use its native
 * counterpart, wasmos_sys_native_sysfs_owner_* in wasmos/libsys_native.h,
 * which serves LEAF renders only; one source implements both
 * (src/shared/libsys/sysfs_owner.c). */

/* The most bytes one render writes; on_render gets a buffer of at most this
 * many, on the stack of the loop's poll. */
#define WASMOS_SYS_SYSFS_RENDER_MAX 512u

typedef struct wasmos_sys_sysfs_owner wasmos_sys_sysfs_owner_t;
/* Write the value of the node `token` names, newline-terminated, into `out`
 * (`cap` bytes) and return its length; or return a negative packed code,
 * WASMOS_ERR_SYSFS_NODE_GONE for a token the owner no longer knows. */
typedef int32_t (*wasmos_sys_sysfs_render_fn)(void* user, uint64_t token, char* out, uint32_t cap);
/* A sysfs appeared: add the whole tree (wasmos_sys_sysfs_owner_add). The
 * helper flushes when this returns. */
typedef void (*wasmos_sys_sysfs_replay_fn)(void* user, wasmos_sys_sysfs_owner_t* owner);
/* A request was not applied: sysfs refused it (`status` its packed code,
 * `index` the entry it refused for a REGISTER, 0 for an UNREGISTER), it could
 * not be sent (WASMOS_ERR_SYSFS_BAD_REQUEST, index 0), or the peer it went to
 * ended before answering (WASMOS_PEER_GONE, index 0: sysfs for a REGISTER or
 * UNREGISTER, the process manager for the class subscription or lookup). None
 * of the request's entries are registered. The requests after it are still sent;
 * after a WASMOS_TIMEOUT -- sysfs could not settle the owner's entitlement in
 * time -- the queue is dropped and on_replay runs again instead. */
typedef void (*wasmos_sys_sysfs_refused_fn)(void* user, int32_t status, int32_t index);

/* One stream request (SYSFS_STREAM_{OPEN,READ,WRITE,CLOSE}_REQ) as the owner
 * is handed it: the message's reply route and the fields of its
 * wasmos_sysfs_stream_request_t. A plain value: the owner may copy it and
 * answer later, which a READ with nothing to read does. For a READ the owner
 * writes at most `len` bytes at offset 0 of `data_buffer`; for a WRITE it
 * reads `len` bytes from there. Its access to `data_buffer` ends when the
 * request is answered or the descriptor is closed. */
typedef struct {
    int32_t type;            /* the SYSFS_STREAM_*_REQ opcode */
    int32_t source;          /* the sysfs that sent it, which the answer goes to */
    int32_t request_id;      /* the request the answer names */
    uint64_t token;          /* the node's token */
    uint32_t stream;         /* sysfs's id for the open descriptor */
    uint32_t opener_context; /* OPEN: the opener's context, 0 when unknown */
    uint32_t flags;          /* OPEN: the O_* open flags */
    int32_t data_buffer;     /* READ and WRITE: the reader's buffer */
    uint32_t len;            /* READ and WRITE: the byte count */
} wasmos_sys_sysfs_stream_t;

/* A stream request arrived. The owner answers it, now or later, with
 * wasmos_sys_sysfs_stream_answer. Every request is answered, a CLOSE
 * included: sysfs has already ended the descriptor but holds the CLOSE to the
 * owner deadline. A READ waiting on a descriptor that is closed is dropped
 * unanswered: sysfs has failed it. Called only for requests from the sysfs in
 * use. */
typedef void (*wasmos_sys_sysfs_stream_fn)(void* user, const wasmos_sys_sysfs_stream_t* req);

/* Caller-owned state of one owner. Runtime state; set up by
 * wasmos_sys_sysfs_owner_init(), not by hand. */
struct wasmos_sys_sysfs_owner {
    wasmos_sys_event_loop_t* loop;
    int32_t proc_endpoint;
    int32_t sysfs_endpoint; /* the sysfs registrations go to; -1 when none is known */
    wasmos_sys_sysfs_render_fn on_render;
    wasmos_sys_sysfs_replay_fn on_replay;
    wasmos_sys_sysfs_refused_fn on_refused;
    void* user;
    int32_t subscribe_bid; /* class-name buffers, each held until its answer */
    int32_t lookup_bid;
    /* Requests not yet sent, in order, in a buffer the helper owns and never
     * lends: [queue_head, queue_len) of queue_cap bytes. -1 when empty. */
    int32_t queue_bid;
    uint32_t queue_cap;
    uint32_t queue_len;
    uint32_t queue_head;
    int32_t sent_bid;     /* the REGISTER descriptor in flight, -1 when none */
    int32_t sent_request; /* the intent of the request in flight, 0 when none */
    /* wasmos_sys_sysfs_owner_serve_streams's callback; NULL until it is set. */
    wasmos_sys_sysfs_stream_fn on_stream;
};

/* Bind an owner to `loop`, which must already be initialised and whose
 * endpoint serves nothing but this owner, install its handlers, and start
 * finding sysfs. on_refused may be NULL. Returns 0; WASMOS_ERR_LIBSYS_BAD_ARGS
 * for a NULL owner, loop or callback (on_refused aside) or a negative
 * proc_endpoint; WASMOS_ERR_LIBSYS_HANDLER_TABLE_FULL; WASMOS_NOMEM when the
 * class name could not be staged; or the status of a subscription that could
 * not be sent. */
int32_t wasmos_sys_sysfs_owner_init(wasmos_sys_sysfs_owner_t* owner, wasmos_sys_event_loop_t* loop,
                                    int32_t proc_endpoint, wasmos_sys_sysfs_render_fn on_render,
                                    wasmos_sys_sysfs_replay_fn on_replay,
                                    wasmos_sys_sysfs_refused_fn on_refused, void* user);

/* Queue one node for registration (the wasmos_sysfs_entry_t fields; `target`
 * is the LINK target, NULL otherwise). parent_token 0 makes `name` a path from
 * /sys. Sent at the next flush. Returns 0, also when no sysfs is known and the
 * node is dropped; WASMOS_ERR_LIBSYS_BAD_ARGS for a NULL or uninitialised
 * owner or a malformed entry (token 0, an empty or over-long name, a target on
 * anything but a LINK or a LINK without one); WASMOS_NOMEM when the queue
 * could not grow, or the code of a queue buffer that could not be written. */
int32_t wasmos_sys_sysfs_owner_add(wasmos_sys_sysfs_owner_t* owner, uint64_t parent_token,
                                   uint64_t token, uint8_t kind, const char* name,
                                   const char* target);

/* Queue the removal of the node `token` names and everything below it. Sent at
 * the next flush, after every request queued before it. Returns as _add;
 * token 0 is WASMOS_ERR_LIBSYS_BAD_ARGS. */
int32_t wasmos_sys_sysfs_owner_unregister(wasmos_sys_sysfs_owner_t* owner, uint64_t token);

/* Send the next queued request if none is in flight; the rest follow, one
 * per answer, in the order they were made (Batching above). */
void wasmos_sys_sysfs_owner_flush(wasmos_sys_sysfs_owner_t* owner);

/* Serve the owner's STREAM nodes: install on_stream for the four
 * SYSFS_STREAM_*_REQ opcodes, called with the owner's `user`. A request whose
 * descriptor cannot be read is answered WASMOS_ERR_SYSFS_BAD_REQUEST without
 * calling on_stream. Returns 0; WASMOS_ERR_LIBSYS_BAD_ARGS for a NULL argument
 * or an owner not initialised, or WASMOS_ERR_LIBSYS_HANDLER_TABLE_FULL, in
 * which case no stream is served. */
int32_t wasmos_sys_sysfs_owner_serve_streams(wasmos_sys_sysfs_owner_t* owner,
                                             wasmos_sys_sysfs_stream_fn on_stream);

/* Answer a stream request: `code` 0 accepts it, with `len` the bytes read or
 * written for a READ or WRITE (0 for a READ is end of file); a negative packed
 * code refuses it. Returns 0 when the answer was sent, otherwise the send's
 * status or WASMOS_ERR_LIBSYS_BAD_ARGS. A READ has no deadline at sysfs, so an
 * owner keeps one whose answer was not sent and answers it again later. */
int32_t wasmos_sys_sysfs_stream_answer(const wasmos_sys_sysfs_owner_t* owner,
                                       const wasmos_sys_sysfs_stream_t* req, int32_t code,
                                       uint32_t len);

/* The event loop's exports for language bindings (ipc_future_wasm.c), named
 * as bindings expect. Each forwards to the function of the same name without
 * `_wasm_` and has exactly its contract. */
void wasmos_sys_wasm_event_loop_init(wasmos_sys_event_loop_t* loop, int32_t endpoint,
                                     int32_t request_id_base);
int32_t wasmos_sys_wasm_event_loop_poll(wasmos_sys_event_loop_t* loop, int32_t budget);
int32_t wasmos_sys_wasm_event_loop_drain(wasmos_sys_event_loop_t* loop, int32_t budget);
int32_t wasmos_sys_wasm_event_register(wasmos_sys_event_loop_t* loop, int32_t msg_type,
                                       void (*on_message)(void* user,
                                                          const wasmos_ipc_message_t* msg),
                                       void* user);
int32_t wasmos_sys_wasm_intent_send(wasmos_sys_event_loop_t* loop, int32_t destination_endpoint,
                                    int32_t source_endpoint, int32_t type, int32_t arg0,
                                    int32_t arg1, int32_t arg2, int32_t arg3,
                                    void (*on_resolve)(void* user, const wasmos_ipc_message_t* msg),
                                    void* user, int32_t* out_request_id);
void wasmos_sys_wasm_intent_cancel(wasmos_sys_event_loop_t* loop, int32_t request_id);
int32_t wasmos_sys_wasm_intent_on_reject(wasmos_sys_event_loop_t* loop, int32_t request_id,
                                         wasmos_sys_intent_reject_fn on_reject);

/* Zero the record and put its future back in the pending state, with
 * `reply_status` (optional; NULL accepts every reply) as the resolve/reject
 * decision. Required before the first send and before every reuse. */
void wasmos_sys_wasm_ipc_future_init(wasmos_sys_wasm_ipc_future_t* operation,
                                     wasmos_sys_wasm_ipc_future_reply_status_fn reply_status,
                                     void* user);
/* Issue the request as a loop intent and return the record's future, or NULL
 * when loop/operation is NULL, the record is already in flight, or its future
 * has already settled (call init() again to reuse it). A failed send returns
 * the future ALREADY REJECTED rather than NULL, so a non-NULL return does not
 * imply the request is on the wire. out_request_id (optional) receives the
 * allocated id, or 0 when nothing was sent. */
wasmos_future_t* wasmos_sys_wasm_ipc_future_send(wasmos_sys_event_loop_t* loop,
                                                 wasmos_sys_wasm_ipc_future_t* operation,
                                                 int32_t destination_endpoint,
                                                 int32_t source_endpoint, int32_t msg_type,
                                                 int32_t arg0, int32_t arg1, int32_t arg2,
                                                 int32_t arg3, int32_t* out_request_id);
/* Stop tracking the reply and reject the future with `status` (a non-negative
 * status becomes WASMOS_ERR_LIBSYS_BAD_FUTURE_STATUS). Does nothing when the record is not in
 * flight. The transport request is not recalled - see the type comment above. */
void wasmos_sys_wasm_ipc_future_cancel(wasmos_sys_wasm_ipc_future_t* operation, int32_t status);
/* The record's stored reply, valid for the record's lifetime, or NULL for a
 * NULL record. It is zeroed until a reply lands, so read it only after the
 * future has settled READY. */
const wasmos_ipc_message_t*
wasmos_sys_wasm_ipc_future_reply(const wasmos_sys_wasm_ipc_future_t* operation);

/* Reset a request record to idle. The senders below re-run it themselves, so
 * an explicit call is only needed to zero a fresh record. */
void wasmos_sys_wasm_fs_request_init(wasmos_sys_wasm_fs_request_t* request);
/* Send one fs request on `loop`'s fs channel to fs-manager at `fs_endpoint`
 * (wasmos_fs_endpoint(), resolved by the caller) and return its future, or
 * NULL for a NULL record, a record not idle (in flight, or a callback-form
 * request whose callback has not run), a NULL loop or a negative endpoint. `payload` is the request record of `opcode` with what follows it
 * (doc 33 "Request payloads": a wasmos_fs_path_req_t and the path, a
 * wasmos_fs_fd_req_t, a wasmos_fs_readdir_req_t), at most
 * WASMOS_SYS_FS_CHAN_MAX_REQUEST bytes, copied before the call returns. The
 * result, at most `result_max` bytes, is copied to `dst`, which stays live
 * until the future settles (result_max 0: none). A READ's count is its
 * result_max. A request the layer cannot take rejects the future at once:
 * WASMOS_ERR_FS_BAD_ARGS for a payload too long or a result without a dst,
 * WASMOS_NOMEM, or the open's code. A WRITE goes through
 * wasmos_sys_wasm_fs_write_async. */
wasmos_future_t* wasmos_sys_wasm_fs_request_send(wasmos_sys_event_loop_t* loop,
                                                 wasmos_sys_wasm_fs_request_t* request,
                                                 int32_t fs_endpoint, uint32_t opcode,
                                                 const void* payload, uint32_t length, void* dst,
                                                 uint32_t result_max);
/* The reply stored in the record, or NULL for a NULL record. It is zeroed
 * until the request completes, so read it only after the future resolved. */
const wasmos_ipc_message_t*
wasmos_sys_wasm_fs_request_reply(const wasmos_sys_wasm_fs_request_t* request);
/* The request's result once its future has settled: the reply's arg0 (OPEN's
 * fd, a READ's or WRITE's byte count, STAT's size, 0 for CLOSE) when it
 * resolved, else the negative packed code it rejected with;
 * WASMOS_ERR_FS_BAD_ARGS for a NULL record, WASMOS_AGAIN for one not
 * settled. `out_reply`, when non-NULL, receives the reply. */
int32_t wasmos_sys_wasm_fs_request_result(const wasmos_sys_wasm_fs_request_t* request,
                                          wasmos_ipc_message_t* out_reply);

/* The typed senders: wasmos_sys_wasm_fs_request_send with each request's
 * record built from the arguments. A path is copied before the call returns
 * (WASMOS_ERR_FS_BAD_ARGS for a NULL or empty one,
 * WASMOS_ERR_FS_PATH_TOO_LONG for one the request cannot carry). A read's
 * `dst` receives up to `len` bytes and stays live until the future settles;
 * so does a write's `src`, which is read when the request is submitted (a
 * request made before the loop's channel is open is submitted when it opens).
 * A READ or WRITE moves at most WASMOS_SYS_FS_IO_MAX bytes, and less while
 * another request of the loop holds its I/O buffer: its result is the count
 * moved. STAT's reply carries the size in arg0 and the mode in arg1; `flags`
 * is 0 or FS_PATH_NOFOLLOW. */
wasmos_future_t* wasmos_sys_wasm_fs_open_async(wasmos_sys_event_loop_t* loop,
                                               wasmos_sys_wasm_fs_request_t* request,
                                               int32_t fs_endpoint, const char* path,
                                               int32_t flags);
wasmos_future_t* wasmos_sys_wasm_fs_read_async(wasmos_sys_event_loop_t* loop,
                                               wasmos_sys_wasm_fs_request_t* request,
                                               int32_t fs_endpoint, int32_t fd, void* dst,
                                               int32_t len);
wasmos_future_t* wasmos_sys_wasm_fs_write_async(wasmos_sys_event_loop_t* loop,
                                                wasmos_sys_wasm_fs_request_t* request,
                                                int32_t fs_endpoint, int32_t fd, const void* src,
                                                int32_t len);
wasmos_future_t* wasmos_sys_wasm_fs_close_async(wasmos_sys_event_loop_t* loop,
                                                wasmos_sys_wasm_fs_request_t* request,
                                                int32_t fs_endpoint, int32_t fd);
wasmos_future_t* wasmos_sys_wasm_fs_unlink_async(wasmos_sys_event_loop_t* loop,
                                                 wasmos_sys_wasm_fs_request_t* request,
                                                 int32_t fs_endpoint, const char* path);
wasmos_future_t* wasmos_sys_wasm_fs_stat_async(wasmos_sys_event_loop_t* loop,
                                               wasmos_sys_wasm_fs_request_t* request,
                                               int32_t fs_endpoint, const char* path,
                                               int32_t flags);

/* The callback form, for a loop with no coroutine runtime to run a future's
 * continuation: as wasmos_sys_wasm_fs_request_send, wasmos_sys_wasm_fs_write_async
 * and a path request, with `done` (non-NULL) run once with the request's end
 * (wasmos_sys_wasm_fs_done_fn) in place of a future the caller polls. The
 * future is settled as well, before `done` runs. Each returns 0 once the
 * request is taken, and `done` then runs from a later poll of `loop` -- never
 * inside the send -- or from the request's cancel. A request the layer cannot
 * take returns its code and `done` does not run: WASMOS_ERR_FS_BAD_ARGS for a
 * NULL loop, record or callback, a negative endpoint, a record not idle, a
 * payload too long or a result without a dst; WASMOS_ERR_FS_PATH_TOO_LONG;
 * WASMOS_NOMEM; the open's code; WASMOS_PEER_GONE.
 * wasmos_sys_wasm_fs_path_send_cb sends `opcode` with a wasmos_fs_path_req_t
 * of `flags` and `path` (OPEN, STAT, UNLINK, READ_PATH, READLINK, CHDIR, ...),
 * the result to `dst` as in wasmos_sys_wasm_fs_request_send. */
int32_t wasmos_sys_wasm_fs_request_send_cb(wasmos_sys_event_loop_t* loop,
                                           wasmos_sys_wasm_fs_request_t* request,
                                           int32_t fs_endpoint, uint32_t opcode,
                                           const void* payload, uint32_t length, void* dst,
                                           uint32_t result_max, wasmos_sys_wasm_fs_done_fn done,
                                           void* user);
int32_t wasmos_sys_wasm_fs_path_send_cb(wasmos_sys_event_loop_t* loop,
                                        wasmos_sys_wasm_fs_request_t* request, int32_t fs_endpoint,
                                        uint32_t opcode, const char* path, int32_t flags,
                                        void* dst, uint32_t result_max,
                                        wasmos_sys_wasm_fs_done_fn done, void* user);
int32_t wasmos_sys_wasm_fs_write_cb(wasmos_sys_event_loop_t* loop,
                                    wasmos_sys_wasm_fs_request_t* request, int32_t fs_endpoint,
                                    int32_t fd, const void* src, int32_t len,
                                    wasmos_sys_wasm_fs_done_fn done, void* user);

/* End a request early with WASMOS_ERR_CHAN_CANCELLED: one waiting for its
 * channel is removed, one on the channel is cancelled there
 * (wasmos_sys_chan_cancel). The record settles before the call returns -- its
 * future rejects, and a callback-form request's callback runs -- and is the
 * caller's again, with its dst and src: a late completion of a request that
 * held one of the loop's I/O buffers reaches only that buffer, which the
 * layer keeps until fs-manager can no longer touch it. A request that has
 * already ended, an idle record and NULL change nothing. A cancelled request
 * fs-manager already took may still take effect there (an OPEN's fd stays
 * open, a WRITE's data may be written). */
void wasmos_sys_wasm_fs_request_cancel(wasmos_sys_wasm_fs_request_t* request);

/* The synchronous fs client: one request of the layer at a time on the
 * process's synchronous fs loop, waited for before the call returns. The loop
 * is a wasmos_sys_event_loop_t over an endpoint the layer creates at the first
 * call, with its own select set; it receives only its fs channel's messages
 * and the kernel's hangups, so a call never takes a message meant for the
 * caller. libc's file calls (doc 14, "libc File Calls") and the synchronous
 * file calls of the Rust, Go and Zig ports are its callers, so a process holds
 * one synchronous fs channel whichever of them it uses (doc 33, "Futures and
 * the Library": libc's private loop). Each call names fs-manager's endpoint
 * (wasmos_fs_endpoint) when it starts, delivers what arrived since the last
 * call (a hangup), and waits by polling the loop, which parks on its select
 * set; the caller's thread runs nothing else meanwhile.
 *
 * wasmos_sys_wasm_fs_call is wasmos_sys_wasm_fs_request_send on that loop;
 * wasmos_sys_wasm_fs_call_write is wasmos_sys_wasm_fs_write_async there.
 * Each returns 0 with the completion's reply words in *out_reply (may be
 * NULL), or the request's packed code: fs-manager's answer, WASMOS_PEER_GONE,
 * the channel open's code, WASMOS_NOMEM, WASMOS_ERR_FS_BAD_ARGS for arguments
 * the sender refuses or a call made while another waits, and
 * WASMOS_ERR_FS_NOT_READY when there is no fs-manager or the endpoint or the
 * loop's select set cannot be created (without the set the loop could not
 * park; a later call tries again). */
int32_t wasmos_sys_wasm_fs_call(uint32_t opcode, const void* payload, uint32_t length, void* dst,
                                uint32_t result_max, wasmos_ipc_message_t* out_reply);
int32_t wasmos_sys_wasm_fs_call_write(int32_t fd, const void* src, uint32_t len,
                                      wasmos_ipc_message_t* out_reply);

/* Deliver one received message: a WASMOS_IPC_HEALTH_REQ liveness probe is
 * answered here, with WASMOS_IPC_HEALTH_RESP from the loop's endpoint, and
 * reaches no intent or handler (the answer means this loop is turning). A
 * WASMOS_IPC_HANGUP first releases the intents addressed to the endpoint it
 * names, running each one's reject callback with WASMOS_PEER_GONE, and then
 * runs every hangup hook.
 * Every message other than a probe then goes to the intent waiting for its
 * request_id from its source, else the handler for its type, else the default
 * handler; a message matching none of those is dropped. */
void wasmos_sys_event_loop_dispatch(wasmos_sys_event_loop_t* loop, const wasmos_ipc_message_t* msg);

/* Deliver up to `budget` messages (0 is treated as 1) and return how many were
 * dispatched, or WASMOS_ERR_LIBSYS_BAD_ARGS for a NULL loop. Each is delivered by
 * wasmos_sys_event_loop_dispatch(). When the loop owns a select-set, the first
 * message comes from a PARK on that set (ipc_select_wait_recv), bounded by the
 * earliest timer or poll_timeout_ms, whichever is sooner, and returning at once when one of the
 * loop's endpoints already has a message or a doorbell is raised, so a caller
 * that loops on poll() sleeps rather than spins; the rest of the budget takes
 * only what is already queued. When a timer is already due the poll does not
 * park and takes only what is queued. A poll that is to park runs the pre-park
 * hooks first and then bounds the park again, so a timer a hook arms bounds
 * that park, and one already due means it does not park. After the wait and before any dispatch,
 * every expired timer runs and every doorbell is taken. on_timeout runs when
 * the wait timed out on poll_timeout_ms with nothing delivered; a wake for a
 * doorbell or a timer never runs it. Without a select-set (init() could not
 * create one, or its owner gave it up) poll is a non-blocking drain and returns
 * 0 immediately when nothing is queued - a bare `while (1) poll()` then
 * busy-spins. */
int32_t wasmos_sys_event_loop_poll(wasmos_sys_event_loop_t* loop, int32_t budget);

/* Deliver up to `budget` messages that are already queued (0 is treated as 1)
 * and return how many were dispatched, or WASMOS_ERR_LIBSYS_BAD_ARGS for a NULL
 * loop; never parks and runs no pre-park hook.
 * Like poll() it first runs every expired timer and takes every doorbell. For
 * a caller that owns its own outer wait -- a select-set over several endpoints,
 * a periodic tick -- and only needs this loop's work handled after waking. */
int32_t wasmos_sys_event_loop_drain(wasmos_sys_event_loop_t* loop, int32_t budget);

/* Pack up to 16 bytes of a NUL-terminated name into four IPC args (4 bytes
 * each, little-endian); a longer name is truncated and the args are zero-filled
 * first, so a shorter name is NOT NUL-terminated when it exactly fills a slot.
 * Verbatim forwarder to wasmos_ipc_pack_name16() (src/libc/include/wasmos/ipc.h). */
static inline void wasmos_sys_ipc_pack_name16(const char* name, int32_t out_args[4]) {
    wasmos_ipc_pack_name16(name, out_args);
}

/* Inverse of pack_name16(): writes at most out_len-1 bytes plus a NUL, stopping
 * early at the first zero byte. Does nothing for a NULL `out` or out_len 0. */
static inline void wasmos_sys_ipc_unpack_name16(uint32_t arg0, uint32_t arg1, uint32_t arg2,
                                                uint32_t arg3, char* out, uint32_t out_len) {
    uint32_t args[4] = {arg0, arg1, arg2, arg3};
    uint32_t pos = 0;
    if (!out || out_len == 0) {
        return;
    }
    for (uint32_t i = 0; i < 4 && pos + 1 < out_len; ++i) {
        uint32_t v = args[i];
        for (uint32_t b = 0; b < 4 && pos + 1 < out_len; ++b) {
            char c = (char)(v & 0xFFu);
            if (c == '\0') {
                out[pos] = '\0';
                return;
            }
            out[pos++] = c;
            v >>= 8u;
        }
    }
    out[pos] = '\0';
}

/* Park a process that has reached a terminal state: block forever on a fresh
 * endpoint nobody knows about, discarding whatever arrives. Never returns.
 * FIXME: when endpoint creation fails this degrades into a bare spin loop that
 * burns the CPU instead of parking. */
static inline void wasmos_sys_ipc_recv_loop(void) {
    int32_t endpoint = wasmos_ipc_create_endpoint();
    wasmos_ipc_message_t ignored;
    for (;;) {
        if (endpoint >= 0) {
            (void)wasmos_ipc_recv_message(endpoint, &ignored);
        }
    }
}

/* Send PROC_IPC_NOTIFY_READY to the process manager and block until PM acks.
 *
 * The ack is awaited on a process-private endpoint, created on the first call
 * and cached in a function-static; the `source_endpoint` argument is unused.
 * The PM identifies the notifier by the owner context of the message source and
 * marks readiness per process, so any endpoint owned by this process is
 * equivalent for readiness while a private one isolates the ack from real
 * request traffic.
 *
 * Two constraints make this shape mandatory:
 *  - The wait is load-bearing. A one-shot service (pci-bus, acpi-bus) exits
 *    right after this and must stay alive until PM has marked it ready and
 *    completed the parent's sync spawn, so it cannot fire-and-forget.
 *  - The wait must not run on the *service* endpoint. A request-id-matching
 *    receive there drains and DROPS any request that races in right after
 *    registration (e.g. a driver client's first request), silently breaking
 *    that client's request/response contract. */
static inline void wasmos_sys_notify_ready(int32_t proc_endpoint, int32_t source_endpoint) {
    static int32_t s_ready_reply_ep = -1;
    wasmos_ipc_message_t reply;
    (void)source_endpoint;
    if (s_ready_reply_ep < 0) {
        s_ready_reply_ep = wasmos_ipc_create_endpoint();
    }
    if (s_ready_reply_ep < 0) {
        return;
    }
    /* TODO(#139): a synchronous exchange; the caller serves nothing until it ends. */
    (void)wasmos_ipc_call(
        proc_endpoint, s_ready_reply_ep, PROC_IPC_NOTIFY_READY, 0, 0, 0, 0, 0, &reply);
}

/* Send PROC_IPC_NOTIFY_READY WITHOUT waiting for the PM's ack: for a
 * long-lived service, which keeps running whether or not the ack has come and
 * so has nothing to wait for. Returns 0, or the send's error.
 *
 * Waiting can close a cycle. The PM reads every module it spawns THROUGH
 * fs-manager and waits for the answer; fs-manager calls a filesystem backend
 * synchronously the moment it registers (to create mount points in it); a
 * backend in wasmos_sys_notify_ready waits for the PM. Each waits on the next
 * until the PM's read times out. A one-shot service that exits after READY
 * still needs wasmos_sys_notify_ready.
 *
 * The ack is sent to a process-private endpoint created here and never read,
 * so it can collide with nothing; one ack fits its queue. */
static inline int32_t wasmos_sys_notify_ready_nowait(int32_t proc_endpoint) {
    int32_t ep = wasmos_ipc_create_endpoint();
    if (ep < 0) {
        return ep;
    }
    return wasmos_ipc_send(proc_endpoint, ep, PROC_IPC_NOTIFY_READY, 0, 0, 0, 0, 0);
}

/* The outcome of a sync spawn: the child PID from PROC_IPC_RESP, the value a
 * PROC_IPC_ERROR carries in arg1 (arg0 names the request), or
 * WASMOS_ERR_LIBSYS_UNEXPECTED_REPLY for any other reply.
 * TODO(#664): the PM's sync-spawn timeout and its child-died-before-READY
 * answer carry a bare -1 / -2 in arg1 (pm_poll_sync_spawn), which this passes
 * on and which decode as WASMOS_INVAL / WASMOS_DENIED. */
static inline int32_t wasmos_sys_spawn_reply_status(const wasmos_ipc_message_t* reply) {
    if (reply->type == PROC_IPC_RESP) {
        return (int32_t)reply->arg0;
    }
    if (reply->type == PROC_IPC_ERROR && (int32_t)reply->arg1 < 0) {
        return (int32_t)reply->arg1;
    }
    return WASMOS_ERR_LIBSYS_UNEXPECTED_REPLY;
}

/* Spawn a module by index and block until the child signals ready or until
 * timeout_ms milliseconds have elapsed (0 = wait forever). Returns the child
 * PID, the status of a wasmos_ipc_call that failed, or the PM's verdict as
 * wasmos_sys_spawn_reply_status() reads it. */
static inline int32_t wasmos_sys_spawn_sync(int32_t proc_endpoint, int32_t reply_endpoint,
                                            int32_t module_index, int32_t timeout_ms,
                                            int32_t request_id) {
    wasmos_ipc_message_t reply;
    /* TODO(#139): a synchronous exchange; the caller serves nothing until it ends. */
    const int32_t rc = wasmos_ipc_call(proc_endpoint,
                                       reply_endpoint,
                                       PROC_IPC_SPAWN_SYNC,
                                       request_id,
                                       module_index,
                                       timeout_ms,
                                       0,
                                       0,
                                       &reply);
    return rc != 0 ? rc : wasmos_sys_spawn_reply_status(&reply);
}

/* Spawn by path and block until the child signals ready or until timeout_ms
 * milliseconds have elapsed (0 = wait forever). The caller must write the path
 * bytes to the xfer buffer before calling. Returns as wasmos_sys_spawn_sync
 * does.
 * FIXME(#667): no buffer id reaches the PM, which reads it from arg1's high
 * bits, so the PM refuses every call (WASMOS_ERR_PROC_SPAWN_CALLER_FSBUF). */
static inline int32_t wasmos_sys_spawn_path_sync(int32_t proc_endpoint, int32_t reply_endpoint,
                                                 int32_t path_len, int32_t timeout_ms,
                                                 int32_t request_id) {
    wasmos_ipc_message_t reply;
    /* TODO(#139): a synchronous exchange; the caller serves nothing until it ends. */
    const int32_t rc = wasmos_ipc_call(proc_endpoint,
                                       reply_endpoint,
                                       PROC_IPC_SPAWN_PATH_SYNC,
                                       request_id,
                                       0,
                                       path_len,
                                       0,
                                       timeout_ms,
                                       &reply);
    return rc != 0 ? rc : wasmos_sys_spawn_reply_status(&reply);
}

/* Resolve `service_name` through the process manager, retrying up to `attempts`
 * times (values <= 0 mean one attempt) and yielding between tries so a service
 * that has not registered yet gets a chance to run. Each attempt consumes one
 * request id from request_id_base upwards. Returns the endpoint id (>= 0), or
 * WASMOS_ERR_LIBSYS_NOT_REGISTERED once the attempts are exhausted
 * (wasmos_svc_lookup reports an unknown name and a failed call alike). Blocks on `reply_endpoint`
 * inside every attempt, which must therefore be a private reply endpoint. */
/* TODO(#139): a synchronous wait: the caller's loop serves nothing until it ends,
 * so a peer that needs the caller to answer first deadlocks both. */
static inline int32_t wasmos_sys_svc_lookup_retry(int32_t proc_endpoint, int32_t reply_endpoint,
                                                  const char* service_name, int32_t request_id_base,
                                                  int32_t attempts) {
    if (attempts <= 0) {
        attempts = 1;
    }
    for (int32_t i = 0; i < attempts; ++i) {
        int32_t endpoint =
            wasmos_svc_lookup(proc_endpoint, reply_endpoint, service_name, request_id_base + i);
        if (endpoint >= 0) {
            return endpoint;
        }
        (void)wasmos_sched_yield();
    }
    return WASMOS_ERR_LIBSYS_NOT_REGISTERED;
}

/* Send, retrying up to `retries` times (values <= 0 mean one attempt) with a
 * yield between tries. Returns 0 on success, the send's status unchanged for
 * any failure other than a full destination queue, and WASMOS_FULL once the
 * retries are used up. Does not wait for a reply. */
static inline int32_t wasmos_sys_ipc_send_retry(int32_t destination_endpoint,
                                                int32_t source_endpoint, int32_t type,
                                                int32_t request_id, int32_t arg0, int32_t arg1,
                                                int32_t arg2, int32_t arg3, int32_t retries) {
    /* WASMOS_FULL (IPC_ERR_FULL in the kernel's include/ipc.h) is the only send
     * failure worth retrying: the destination queue is momentarily full rather
     * than misnamed or forbidden. */
    int32_t tries = 0;
    if (retries <= 0) {
        retries = 1;
    }
    for (;;) {
        int32_t rc = wasmos_ipc_send(
            destination_endpoint, source_endpoint, type, request_id, arg0, arg1, arg2, arg3);
        if (rc != WASMOS_FULL) {
            return rc;
        }
        if (++tries >= retries) {
            return WASMOS_FULL;
        }
        (void)wasmos_sched_yield();
    }
}

/* Callback for a message that arrived while awaiting a reply but is not it.
 * Return non-zero if the message was handled (the wait continues silently),
 * zero to have it reported as a discard. `user` is passed through untouched. */
typedef int32_t (*wasmos_sys_ipc_other_fn)(const wasmos_ipc_message_t* message, void* user);

/* Blocking wait for the reply carrying `request_id` on `endpoint`.
 *
 * This exists to make one thing visible. The hand-written form of this loop --
 * receive, compare the request id, `continue` on a mismatch -- CONSUMES the
 * message it rejects. When that message was a reply somebody else was waiting
 * for, the loss is silent and the other side blocks forever; that is how typed
 * characters went missing in the CLI before its VT path became a pump, and it
 * is a live suspect in the intermittent whole-session wedge (#166).
 * Every discard is therefore reported, with enough identity to say whose reply
 * it was: the endpoint, the id awaited, and the type/id/source of what arrived.
 *
 * Reporting is bounded rather than unconditional: the first
 * WASMOS_IPC_DISCARD_REPORT_MAX discards per process print in full and later
 * ones only every 64th, because the console is a slow serial line and a storm
 * of reports would itself change the timing of the bug being chased.
 *
 * `on_other` gets first refusal on every non-matching message, so a caller that
 * legitimately handles other traffic (a relay forwarding stream chunks, say)
 * stays correct and silent; pass NULL when any other message really is a
 * discard. `who` is the caller's name, printed in the report.
 *
 * Returns 0 with `out` filled; WASMOS_ERR_LIBSYS_BAD_ARGS for a negative
 * endpoint or a NULL `out`, the receive's negative code when the receive fails
 * (abi/hostcalls.yaml ipc_recv_messages), or WASMOS_ERR_LIBSYS_NO_REPLY once `retries` other
 * messages pass without the reply (values <= 0 wait forever). It does not validate the reply's type
 * -- callers check that themselves, since the type that is legal varies per request. */
#ifndef WASMOS_IPC_DISCARD_REPORT_MAX
#define WASMOS_IPC_DISCARD_REPORT_MAX 8
#endif

/* Report one consumed-but-unwanted message.  Split out of the await loop below
 * so a caller that polls with a try-receive instead of blocking -- several do,
 * deliberately, at init before their event pump exists -- can report the same
 * loss without changing its wait into a blocking one. */
static inline void wasmos_sys_ipc_report_discard(const char* who, int32_t endpoint,
                                                 int32_t awaiting,
                                                 const wasmos_ipc_message_t* got) {
    static int32_t discarded_total;
    discarded_total++;
    if (discarded_total <= WASMOS_IPC_DISCARD_REPORT_MAX || (discarded_total % 64) == 0) {
        printf("[ipc-discard] %s ep=%d awaiting=%d dropped type=0x%x req=%d src=%d (total %d)\n",
               who ? who : "?",
               (int)endpoint,
               (int)awaiting,
               (unsigned)(got ? got->type : 0u),
               (int)(got ? got->request_id : 0),
               (int)(got ? got->source : 0),
               (int)discarded_total);
    }
}

/* TODO(#139): a synchronous wait: the caller's loop serves nothing until it ends,
 * so a peer that needs the caller to answer first deadlocks both. */
static inline int32_t wasmos_sys_ipc_await_reply(int32_t endpoint, int32_t request_id,
                                                 wasmos_ipc_message_t* out,
                                                 wasmos_sys_ipc_other_fn on_other, void* user,
                                                 const char* who, int32_t retries) {
    int32_t empty_polls = 0;
    if (endpoint < 0 || !out) {
        return WASMOS_ERR_LIBSYS_BAD_ARGS;
    }
    for (;;) {
        int32_t rc = wasmos_ipc_recv_message(endpoint, out);
        if (rc < 0) {
            return rc;
        }
        if (out->request_id == request_id) {
            return 0;
        }
        if (on_other && on_other(out, user)) {
            continue;
        }
        wasmos_sys_ipc_report_discard(who, endpoint, request_id, out);
        if (retries > 0 && ++empty_polls >= retries) {
            return WASMOS_ERR_LIBSYS_NO_REPLY;
        }
    }
}

/* Grantee-side read of a transfer buffer object named by `buffer_id`. The owner
 * must already have granted this context READ (via borrow/reborrow) before
 * sending buffer_id; the kernel enforces access. No borrow is taken here.
 * Copies `len` bytes from `offset` in the object into `dst`. Returns 0 on
 * success, WASMOS_ERR_LIBSYS_BAD_ARGS for a NULL dst, a non-positive buffer_id
 * or a negative len/offset, or the host call's WASMOS_ERR_XFER_BUFFER_* code. */
static inline int32_t wasmos_sys_buffer_read(int32_t buffer_id, void* dst, int32_t len,
                                             int32_t offset) {
    if (!dst || buffer_id <= 0 || len < 0 || offset < 0) {
        return WASMOS_ERR_LIBSYS_BAD_ARGS;
    }
    return wasmos_xfer_buffer_read(buffer_id, dst, len, offset);
}

/* Grantee-side write of a transfer buffer object named by `buffer_id`. The owner
 * must already have granted this context WRITE before sending buffer_id.
 * Copies `len` bytes from `src` to `offset` in the object. Returns 0 on
 * success, WASMOS_ERR_LIBSYS_BAD_ARGS for a NULL src, a non-positive buffer_id
 * or a negative len/offset, or the host call's WASMOS_ERR_XFER_BUFFER_* code. */
static inline int32_t wasmos_sys_buffer_write(int32_t buffer_id, const void* src, int32_t len,
                                              int32_t offset) {
    if (!src || buffer_id <= 0 || len < 0 || offset < 0) {
        return WASMOS_ERR_LIBSYS_BAD_ARGS;
    }
    return wasmos_xfer_buffer_write(buffer_id, src, len, offset);
}

/* Terminate an entropy request with `status`: release the transfer buffer,
 * convert the drawn word for a float request when status is 0, and run the
 * completion callback. Called by the machinery below; a caller only invokes it
 * to abandon a request it started, and must not do so from inside the
 * completion callback. */
static inline void wasmos_sys_random_finish(wasmos_sys_random_request_t* request, int32_t status) {
    if (!request) {
        return;
    }
    if (request->buffer_id >= 0) {
        (void)wasmos_xfer_buffer_release(request->buffer_id);
        request->buffer_id = -1;
    }
    if (status == 0 && request->float_out) {
        *request->float_out = (float)(request->float_word >> 8u) * (1.0f / 16777216.0f);
    }
    if (request->on_complete) {
        request->on_complete(request->user, status);
    }
}

static inline int32_t wasmos_sys_random_issue(wasmos_sys_random_request_t* request);

/* Intent callback for one HRNG_IPC_GET_BYTES_REQ chunk: copies the delivered
 * bytes out of the transfer buffer, then either issues the next chunk or
 * finishes the request. A malformed reply, an over-long byte count, or a failed
 * copy finishes the request with a packed WASMOS_ERR_HRNG_* status. Registered
 * by wasmos_sys_random_issue(); not called directly. */
static inline void wasmos_sys_random_reply(void* user, const wasmos_ipc_message_t* reply) {
    wasmos_sys_random_request_t* request = (wasmos_sys_random_request_t*)user;
    int32_t wrote;
    if (!request || !reply) {
        return;
    }
    if (reply->type == HRNG_IPC_ERROR) {
        wasmos_sys_random_finish(request, reply->arg0 < 0 ? reply->arg0 : WASMOS_ERR_HRNG_IO_ERROR);
        return;
    }
    if (reply->type != HRNG_IPC_RESP) {
        wasmos_sys_random_finish(request, WASMOS_ERR_HRNG_PROTOCOL);
        return;
    }
    wrote = reply->arg0;
    if (wrote <= 0 || wrote > request->chunk_max || wrote > request->len - request->done ||
        wasmos_xfer_buffer_read(request->buffer_id, request->out + request->done, wrote, 0) != 0) {
        wasmos_sys_random_finish(request, WASMOS_ERR_HRNG_IO_ERROR);
        return;
    }
    request->done += wrote;
    if (request->done == request->len) {
        wasmos_sys_random_finish(request, 0);
        return;
    }
    if (wasmos_sys_random_issue(request) != 0) {
        wasmos_sys_random_finish(request, WASMOS_ERR_HRNG_IO_ERROR);
    }
}

/* Reject callback of an outstanding chunk: the provider ended, so the request
 * finishes with `status` (WASMOS_PEER_GONE). Registered by
 * wasmos_sys_random_issue(); not called directly. */
static inline void wasmos_sys_random_rejected(void* user, int32_t status) {
    wasmos_sys_random_finish((wasmos_sys_random_request_t*)user, status);
}

/* Send the next chunk of an entropy request as a loop intent, capped at
 * chunk_max, whose provider's end finishes the request with WASMOS_PEER_GONE.
 * Returns 0 on success, WASMOS_ERR_HRNG_INVALID for a request that has no loop
 * or is already complete, or wasmos_sys_intent_send's status when the intent
 * could not be sent.
 * Internal to the random helpers. */
static inline int32_t wasmos_sys_random_issue(wasmos_sys_random_request_t* request) {
    int32_t chunk;
    int32_t request_id = 0;
    int32_t rc;
    if (!request || !request->loop || request->done >= request->len) {
        return WASMOS_ERR_HRNG_INVALID;
    }
    chunk = request->len - request->done;
    if (chunk > request->chunk_max) {
        chunk = request->chunk_max;
    }
    rc = wasmos_sys_intent_send(request->loop,
                                request->hrng_endpoint,
                                request->loop->receiver_endpoint,
                                HRNG_IPC_GET_BYTES_REQ,
                                request->buffer_id,
                                chunk,
                                0,
                                0,
                                wasmos_sys_random_reply,
                                request,
                                &request_id);
    if (rc == 0) {
        (void)wasmos_sys_intent_on_reject(request->loop, request_id, wasmos_sys_random_rejected);
    }
    return rc;
}

/* Start a non-blocking entropy request. Callers retain `request` and `out`
 * until `on_complete` runs, and drive completion through event_loop_poll().
 * Gathers `len` bytes into `out` as one or more chunks of at most
 * min(xfer_buffer_size, HRNG_MAX_BYTES_PER_REQ) bytes. Returns 0 once the first
 * chunk is on the wire, after which the outcome is reported only through
 * on_complete, which a provider that ends first finishes with WASMOS_PEER_GONE;
 * a negative packed WASMOS_ERR_HRNG_* means nothing was started and
 * on_complete will NOT run: INVALID for a rejected argument, NOT_READY when no
 * usable transfer buffer could be acquired or granted, IO_ERROR when the first
 * intent could not be sent. */
static inline int32_t
wasmos_sys_random_bytes_async(wasmos_sys_event_loop_t* loop, int32_t hrng_endpoint, uint8_t* out,
                              int32_t len, wasmos_sys_random_request_t* request,
                              wasmos_sys_random_complete_fn on_complete, void* user) {
    int32_t buffer_size;
    if (!loop || !request || !out || len <= 0 || hrng_endpoint < 0 || loop->receiver_endpoint < 0 ||
        !on_complete) {
        return WASMOS_ERR_HRNG_INVALID;
    }
    request->loop = loop;
    request->hrng_endpoint = hrng_endpoint;
    request->buffer_id = -1;
    request->len = len;
    request->done = 0;
    request->out = out;
    request->float_out = 0;
    request->on_complete = on_complete;
    request->user = user;
    buffer_size = wasmos_xfer_buffer_size();
    request->chunk_max = buffer_size < (int32_t)HRNG_MAX_BYTES_PER_REQ
                             ? buffer_size
                             : (int32_t)HRNG_MAX_BYTES_PER_REQ;
    if (request->chunk_max <= 0) {
        return WASMOS_ERR_HRNG_NOT_READY;
    }
    request->buffer_id = wasmos_xfer_buffer_acquire(request->chunk_max);
    if (request->buffer_id < 0 ||
        wasmos_xfer_buffer_borrow(hrng_endpoint, request->buffer_id, WASMOS_BUFFER_GRANT_WRITE) <
            0) {
        if (request->buffer_id >= 0) {
            (void)wasmos_xfer_buffer_release(request->buffer_id);
            request->buffer_id = -1;
        }
        return WASMOS_ERR_HRNG_NOT_READY;
    }
    if (wasmos_sys_random_issue(request) != 0) {
        (void)wasmos_xfer_buffer_release(request->buffer_id);
        request->buffer_id = -1;
        return WASMOS_ERR_HRNG_IO_ERROR;
    }
    return 0;
}

/* random_bytes_async() for a single uint32: draws sizeof(uint32_t) bytes
 * straight into *out_value, whose byte order is whatever the entropy source
 * produced. Same return convention as random_bytes_async(). */
static inline int32_t wasmos_sys_random_int_async(wasmos_sys_event_loop_t* loop,
                                                  int32_t hrng_endpoint, uint32_t* out_value,
                                                  wasmos_sys_random_request_t* request,
                                                  wasmos_sys_random_complete_fn on_complete,
                                                  void* user) {
    if (!request) {
        return WASMOS_ERR_HRNG_INVALID;
    }
    request->float_out = 0;
    return wasmos_sys_random_bytes_async(loop,
                                         hrng_endpoint,
                                         (uint8_t*)out_value,
                                         (int32_t)sizeof(*out_value),
                                         request,
                                         on_complete,
                                         user);
}

/* random_bytes_async() for a float uniformly distributed in [0, 1): the drawn
 * word is buffered in the request and its top 24 bits are converted into
 * *out_value only when the request completes successfully. Same return
 * convention as random_bytes_async(); *out_value is untouched on failure. */
static inline int32_t wasmos_sys_random_float_async(wasmos_sys_event_loop_t* loop,
                                                    int32_t hrng_endpoint, float* out_value,
                                                    wasmos_sys_random_request_t* request,
                                                    wasmos_sys_random_complete_fn on_complete,
                                                    void* user) {
    int32_t status;
    if (!request || !out_value) {
        return WASMOS_ERR_HRNG_INVALID;
    }
    status = wasmos_sys_random_bytes_async(loop,
                                           hrng_endpoint,
                                           (uint8_t*)&request->float_word,
                                           (int32_t)sizeof(request->float_word),
                                           request,
                                           on_complete,
                                           user);
    if (status != WASMOS_ERR_NONE) {
        return status;
    }
    request->float_out = out_value;
    return 0;
}

/* Read the file at `path` via FS_IPC_READ_PATH_REQ into `out_text`.
 * Owner-push: acquires a per-call buffer, writes the path in, GRANTS the FS
 * endpoint R|W over it (borrow -> b1), and ships buffer_id (arg2) + b1 (arg3).
 * fs-manager reborrows to the backend, which writes the blob straight back into
 * this buffer, then fs-manager unborrows b1 before replying so release()
 * succeeds.
 *
 * Blocking: waits for the reply on `reply_endpoint` via
 * wasmos_sys_ipc_recv_matching(), so that must be a private reply endpoint.
 * `out_text` needs room for at least 2 bytes and is always NUL-terminated on
 * success; a blob longer than out_text_len-1 is silently TRUNCATED and the
 * truncated length is what is returned.
 *
 * Returns the bytes read, or a negative code: WASMOS_ERR_LIBSYS_BAD_ARGS for a
 * NULL argument, an empty path or out_text_len below 2;
 * WASMOS_ERR_LIBSYS_PATH_TOO_LONG for a path that does not fit the transfer
 * buffer; the host call's code for a refused acquire, write, grant or read; the
 * send's status; the receive's code; the filesystem's code from
 * FS_IPC_ERROR or from a negative FS_IPC_RESP length; or
 * WASMOS_ERR_LIBSYS_UNEXPECTED_REPLY for any other reply. The transfer buffer
 * is released on every exit path that acquired it. */
static inline int32_t wasmos_sys_fs_read_path(int32_t fs_endpoint, int32_t reply_endpoint,
                                              int32_t request_id, const char* path, char* out_text,
                                              int32_t out_text_len) {
    wasmos_ipc_message_t resp;
    int32_t path_len = 0;
    int32_t read_len = 0;
    int32_t buf_size = 0;
    int32_t bid = -1;
    int32_t b1 = -1;
    int32_t rc = 0;
    if (!path || !out_text || out_text_len < 2) {
        return WASMOS_ERR_LIBSYS_BAD_ARGS;
    }
    path_len = (int32_t)strlen(path);
    if (path_len <= 0) {
        return WASMOS_ERR_LIBSYS_BAD_ARGS;
    }
    if (path_len >= wasmos_xfer_buffer_size()) {
        return WASMOS_ERR_LIBSYS_PATH_TOO_LONG;
    }
    /* The one object holds the path (in) then the blob (out): size for both. */
    buf_size = out_text_len > path_len ? out_text_len : path_len;
    bid = wasmos_xfer_buffer_acquire(buf_size);
    if (bid < 0) {
        return bid;
    }
    rc = wasmos_xfer_buffer_write(bid, path, path_len, 0);
    if (rc != 0) {
        (void)wasmos_xfer_buffer_release(bid);
        return rc;
    }
    b1 = wasmos_xfer_buffer_borrow(
        fs_endpoint, bid, WASMOS_BUFFER_GRANT_READ | WASMOS_BUFFER_GRANT_WRITE);
    if (b1 < 0) {
        (void)wasmos_xfer_buffer_release(bid);
        return b1;
    }
    rc = wasmos_ipc_send(
        fs_endpoint, reply_endpoint, FS_IPC_READ_PATH_REQ, request_id, path_len, buf_size, bid, b1);
    if (rc == 0) {
        /* TODO(#139): a synchronous exchange; the caller serves nothing until it ends. */
        rc = wasmos_sys_ipc_recv_matching(reply_endpoint, request_id, &resp);
    }
    if (rc == 0) {
        if (resp.type == FS_IPC_RESP) {
            read_len = (int32_t)resp.arg0;
            rc = read_len < 0 ? read_len : 0;
        } else if (resp.type == FS_IPC_ERROR && (int32_t)resp.arg0 < 0) {
            rc = (int32_t)resp.arg0;
        } else {
            rc = WASMOS_ERR_LIBSYS_UNEXPECTED_REPLY;
        }
    }
    if (rc == 0) {
        if (read_len >= out_text_len) {
            read_len = out_text_len - 1;
        }
        if (read_len > 0) {
            rc = wasmos_xfer_buffer_read(bid, out_text, read_len, 0);
        }
    }
    (void)wasmos_xfer_buffer_release(bid);
    if (rc != 0) {
        return rc;
    }
    out_text[read_len] = '\0';
    return read_len;
}

/* --- completion channels (wasmos/chan.h; docs/architecture/33-completion-ports.md) ---
 *
 * The loop-less cores of wasmos/chan.h over the wasmos host calls
 * (src/libsys/common/chan.c, glue src/libsys/wasm/chan_wasm.c), and the loop
 * form on this event loop (src/libsys/wasm/chan_loop_wasm.c). */

/* The kernel ops over the host calls, for the *_init_ops cores. */
extern const wasmos_sys_chan_kops_t wasmos_sys_chan_kops_wasm;

/* wasmos_sys_chan_client_init_ops over the host calls: `hangup_endpoint` is a
 * message endpoint the caller receives on, where a service's end arrives as a
 * WASMOS_IPC_HANGUP for wasmos_sys_chan_client_on_message. */
int32_t wasmos_sys_chan_client_init(wasmos_sys_chan_client_t* cl, uint32_t hangup_endpoint);
/* wasmos_sys_chan_service_init_ops over the host calls. */
int32_t wasmos_sys_chan_service_init(wasmos_sys_chan_service_t* svc,
                                     const wasmos_sys_chan_limits_t* limits,
                                     const wasmos_sys_chan_service_ops_t* ops, void* user);

/* A caller-owned future for an open, a close or a detach: it resolves with 0
 * or rejects with the negative status the callback form reports. */
typedef struct {
    wasmos_future_t future;
    wasmos_promise_t promise;
} wasmos_sys_chan_wait_t;

/* A caller-owned request record: `op` holds the result once the future
 * resolves, with (uintptr_t)&op as its value; a request that ends without a
 * completion, or whose completion carries a negative status, rejects it with
 * that status. A resolved SLICE result stays readable until
 * wasmos_sys_chan_release_result(chan, &call->op). The record stays live until
 * the future settles. */
typedef struct {
    wasmos_sys_chan_op_t op;
    wasmos_future_t future;
    wasmos_promise_t promise;
} wasmos_sys_chan_call_t;

/* The loop form of the client (src/libsys/wasm/chan_loop_wasm.c). Each event
 * loop that opens a channel has a client of its own, created by its first
 * open: its doorbell takes a slot of that loop, a hangup hook on that loop
 * takes the service's end, a pre-park hook publishes every channel's stored
 * submissions before every park (the doorbell slot, not the hook, takes the
 * doorbell, so a ring that came before the park ends it at once), and a timer
 * of that loop runs at its earliest deadline. A channel belongs to the loop it
 * was opened on, and its futures settle only while that loop runs; another
 * loop's park, hangup or deadline never touches them.
 * Lifetime: a client is bound to its loop through the loop's own tables, and
 * every loop-form call first checks that the loop still holds its doorbell.
 * wasmos_sys_event_loop_init on a loop that has a client (re-initialising it in
 * place, or initialising a new loop at the address of one that ended) clears
 * the doorbell slots, timers and hooks; the next loop-form call puts the
 * client's back. A loop re-initialised over the same receiver endpoint keeps
 * its client and channels; over another receiver it is a new loop: the next
 * open creates a new client, and the old client's channels, which belonged to
 * the loop that ended, never settle again. A channel is not used after its
 * loop's memory is freed. Each
 * call returns the caller's future (NULL only for a NULL record); a call
 * refused at once rejects it with the code the callback form returns, or, for
 * an open, WASMOS_NOMEM or the loop's refusal of the client's doorbell
 * (wasmos_sys_event_loop_add_doorbell). */
wasmos_future_t* wasmos_sys_chan_open(wasmos_sys_event_loop_t* loop, wasmos_sys_chan_t* chan,
                                      wasmos_sys_chan_wait_t* wait, uint32_t service_endpoint,
                                      uint32_t protocol, const wasmos_sys_chan_params_t* params,
                                      int32_t timeout_ms);
wasmos_future_t* wasmos_sys_chan_submit(wasmos_sys_chan_t* chan, wasmos_sys_chan_call_t* call,
                                        uint32_t opcode, const void* payload, uint32_t length,
                                        uint32_t result_max, int32_t timeout_ms, uint32_t flags);
wasmos_future_t* wasmos_sys_chan_submit_to(wasmos_sys_chan_t* chan, wasmos_sys_chan_call_t* call,
                                           uint32_t opcode, const void* payload, uint32_t length,
                                           const wasmos_sys_chan_target_t* target,
                                           int32_t timeout_ms, uint32_t flags);
wasmos_future_t* wasmos_sys_chan_close(wasmos_sys_chan_t* chan, wasmos_sys_chan_wait_t* wait,
                                       int32_t timeout_ms);
/* Drop the caller's reference on an attachment; the future resolves once the
 * last reference is gone and the borrow undone, with the unborrow's status. */
wasmos_future_t* wasmos_sys_chan_detach_buffer(wasmos_sys_chan_t* chan, uint32_t buffer_id,
                                               wasmos_sys_chan_wait_t* wait);
/* The callback form of wasmos_sys_chan_open, for a caller with no future to
 * wait on (the libsys fs layer opening its loop's channel): `on_open` runs
 * once, from a poll of `loop`, as wasmos_sys_chan_open_cb's does. Returns 0,
 * or with nothing started and on_open not run: WASMOS_INVAL, WASMOS_NOMEM,
 * the loop's refusal of the client's doorbell, or wasmos_sys_chan_open_cb's
 * code. */
int32_t wasmos_sys_chan_open_loop_cb(wasmos_sys_event_loop_t* loop, wasmos_sys_chan_t* chan,
                                     uint32_t service_endpoint, uint32_t protocol,
                                     const wasmos_sys_chan_params_t* params, int32_t timeout_ms,
                                     wasmos_sys_chan_status_cb on_open, void* user);
/* Bind the loop-form client of `chan` to its loop again if the loop was
 * re-initialised since (see "Lifetime" above), as every loop-form call does
 * first. A caller that drives a loop-form channel through the callback cores
 * (wasmos_sys_chan_submit_cb, wasmos_sys_chan_submit_to_cb) calls it before
 * each. Returns 0, WASMOS_INVAL for a channel of no loop-form client, or
 * WASMOS_ERR_CHAN_CLOSED for one whose loop has gone. */
int32_t wasmos_sys_chan_loop_bind(wasmos_sys_chan_t* chan);

/* The loop form of the service: initialise `svc` and serve it on `loop` -- its
 * doorbell in a slot, WASMOS_IPC_BORROW_OFFER through a type handler (which
 * replaces any other handler of that type), its hangups through a hangup hook,
 * and a pre-park hook that publishes completions made between scans. A process
 * serves one loop-form service. Returns 0, WASMOS_INVAL, WASMOS_FULL for a
 * second, or the failing step's code. */
int32_t wasmos_sys_chan_serve(wasmos_sys_event_loop_t* loop, wasmos_sys_chan_service_t* svc,
                              const wasmos_sys_chan_limits_t* limits,
                              const wasmos_sys_chan_service_ops_t* ops, void* user);

#ifdef __cplusplus
}
#endif

#endif
