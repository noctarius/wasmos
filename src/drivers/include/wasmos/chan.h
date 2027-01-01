#ifndef WASMOS_CHAN_H
#define WASMOS_CHAN_H

/* Completion channels: the libsys channel library, shared by the WASM and
 * native builds (docs/architecture/33-completion-ports.md).
 *
 * A channel is three client-owned transfer buffers lent to one service: a
 * submission ring (SQ) of variable-length request records, a completion ring
 * (CQ) of fixed-size slots, and an optional result buffer the client carves
 * into result slices. Each side owns one notification endpoint (its doorbell)
 * and grants the peer a ring on it. Nothing on a channel is refused: every
 * admitted request holds its CQ slot and its result space before it goes out,
 * a request that cannot be admitted waits in the client's local backlog, and
 * the service takes records only as fast as it serves them.
 *
 * This header holds:
 *  - the ABI records both sides read and write in shared memory
 *    (wasmos_chan_request_t, wasmos_chan_completion_t, wasmos_chan_open_t),
 *    mirrored in src/libc/{rust,zig,go} and ported to AssemblyScript;
 *  - the loop-less cores, src/libsys/common/chan.c: a client driven by
 *    wasmos_sys_chan_client_poll and completion callbacks, and a service
 *    driven by wasmos_sys_chan_service_poll and its ops. A caller with its
 *    own select loop (fs-manager, FAT, fs-init) uses them directly; the loop
 *    form and the futures of each runtime are built on them (libsys.h,
 *    libsys_native.h);
 *  - the kernel ops table through which the cores reach transfer buffers and
 *    doorbells, filled per runtime by its glue (chan_wasm.c, chan_native.c)
 *    and by the host tests' simulated kernel.
 *
 * Every call runs on the caller's thread and never blocks. Every callback runs
 * on the caller's stack, from inside the call that ended the request. Neither
 * side trusts the other's half of a buffer: each keeps its own ring indices
 * privately (wasmos/ringbuf.h), copies a record out before it checks it, and
 * never fetches a shared field twice. */

#include <stddef.h>
#include <stdint.h>

#include "../../../../abi/generated/c/wasmos_status.h"
#include "wasmos/ringbuf.h"

#ifdef __cplusplus
extern "C" {
#endif

/* --- ABI records (wasm32 and native, little-endian, no padding) --- */

/* The open descriptor's magic: 'CHAN' read as a little-endian u32. */
#define WASMOS_CHAN_OPEN_MAGIC 0x4E414843u
#define WASMOS_CHAN_OPEN_VERSION 1u
#define WASMOS_CHAN_OPEN_BYTES 80u

/* The close record's opcode (token 0, no payload) and the close
 * acknowledgement's (token 0). A library constant, not an IPC opcode: it lives
 * only inside a channel's rings. */
#define WASMOS_CHAN_CLOSE 0xFFFFFFFFu

/* Where a request's result goes (wasmos_chan_request_t.result_target). */
#define WASMOS_CHAN_RESULT_INLINE 0u   /* the completion slot's inline bytes */
#define WASMOS_CHAN_RESULT_SLICE 1u    /* a slice of the channel's result buffer */
#define WASMOS_CHAN_RESULT_ATTACHED 2u /* a range of an attached application buffer */

/* Bytes of the slot header and of the SQ record header. */
#define WASMOS_CHAN_COMPLETION_BYTES 32u
#define WASMOS_CHAN_REQUEST_BYTES 28u

/* One SQ record's header: the record is one length-prefixed ring record
 * (wasmos_ringbuf_write_record) of this header and `length` payload bytes. */
typedef struct __attribute__((packed)) {
    uint32_t token;            /* the client's; non-zero, unique among its outstanding */
    uint32_t opcode;           /* the protocol's request opcode (abi/opcodes.yaml) */
    uint32_t length;           /* payload bytes after this header; <= max_request */
    uint32_t result_target;    /* WASMOS_CHAN_RESULT_* */
    uint32_t result_max;       /* the largest result accepted; the range's capacity */
    uint32_t result_buffer_id; /* ATTACHED: the application buffer; else 0 */
    uint32_t result_offset;    /* SLICE / ATTACHED: where the result goes; INLINE: 0 */
} wasmos_chan_request_t;

_Static_assert(sizeof(wasmos_chan_request_t) == WASMOS_CHAN_REQUEST_BYTES,
               "wasmos_chan_request_t is 28 bytes");

/* One CQ slot's header, followed in the slot by inline_bytes of inline result.
 * A slot is never split at the wrap: slot i lies at the CQ data region plus
 * (i mod cq_entries) * (32 + inline_bytes). */
typedef struct __attribute__((packed)) {
    uint32_t token;         /* the request's, echoed */
    uint32_t opcode;        /* the request's, echoed */
    int32_t status;         /* 0, or a negative packed error code */
    uint32_t result_length; /* bytes written, inline or at the request's range; <= result_max */
    uint32_t reply[4];      /* the protocol's reply words */
} wasmos_chan_completion_t;

_Static_assert(sizeof(wasmos_chan_completion_t) == WASMOS_CHAN_COMPLETION_BYTES,
               "wasmos_chan_completion_t is 32 bytes");

/* The open descriptor, in a client-owned buffer lent READ | WRITE | OFFER. The
 * client fills the request half; the service fills the response half and
 * stores `status` last. */
typedef struct __attribute__((packed)) {
    uint32_t magic;            /* WASMOS_CHAN_OPEN_MAGIC */
    uint16_t version;          /* WASMOS_CHAN_OPEN_VERSION */
    uint16_t bytes;            /* WASMOS_CHAN_OPEN_BYTES */
    uint32_t protocol;         /* the service protocol carried */
    uint32_t sq_buffer_id;     /* lent READ | WRITE */
    uint32_t cq_buffer_id;     /* lent READ | WRITE */
    uint32_t result_buffer_id; /* lent WRITE; 0 with result_bytes 0 */
    uint32_t sq_bytes;         /* SQ data capacity, a power of two */
    uint32_t cq_entries;       /* CQ slots, a power of two */
    uint32_t inline_bytes;     /* inline result bytes per CQ slot, a multiple of 4 */
    uint32_t max_request;      /* the largest request payload */
    uint32_t result_bytes;     /* the result buffer's size */
    uint32_t client_doorbell;  /* the client's notification endpoint */
    /* response */
    int32_t status;            /* WASMOS_ERR_CHAN_PENDING until answered */
    uint32_t service_doorbell; /* the service's notification endpoint */
    uint32_t limit_sq_bytes;   /* the service's limits, written on BAD_OPEN */
    uint32_t limit_cq_entries;
    uint32_t limit_inline_bytes;
    uint32_t limit_max_request;
    uint32_t limit_result_bytes;
    uint32_t limit_channels; /* channels per client context the service accepts */
} wasmos_chan_open_t;

_Static_assert(sizeof(wasmos_chan_open_t) == WASMOS_CHAN_OPEN_BYTES,
               "wasmos_chan_open_t is 80 bytes");
_Static_assert(offsetof(wasmos_chan_open_t, status) == 48, "status follows the request half");
_Static_assert(offsetof(wasmos_chan_open_t, limit_channels) == 76, "limits end the descriptor");

/* --- sizes --- */

/* The library's default for a wasmos_sys_chan_params_t field left 0. A
 * protocol's client library overrides them for its protocol. */
#define WASMOS_CHAN_DEFAULT_SQ_BYTES 4096u
#define WASMOS_CHAN_DEFAULT_CQ_ENTRIES 64u
#define WASMOS_CHAN_DEFAULT_INLINE_BYTES 256u
#define WASMOS_CHAN_DEFAULT_MAX_REQUEST 1024u

/* The service's default for a wasmos_sys_chan_limits_t field left 0. */
#define WASMOS_CHAN_LIMIT_DEFAULT_SQ_BYTES 65536u
#define WASMOS_CHAN_LIMIT_DEFAULT_CQ_ENTRIES 256u
#define WASMOS_CHAN_LIMIT_DEFAULT_INLINE_BYTES 4096u
#define WASMOS_CHAN_LIMIT_DEFAULT_MAX_REQUEST 16384u
#define WASMOS_CHAN_LIMIT_DEFAULT_RESULT_BYTES (16u * 1024u * 1024u)
#define WASMOS_CHAN_LIMIT_DEFAULT_CHANNELS 16u
#define WASMOS_CHAN_LIMIT_DEFAULT_DEFERRED_OFFERS 4u

/* A channel's sizes, chosen by the client at open; a field left 0 takes its
 * WASMOS_CHAN_DEFAULT_*. inline_bytes 0 is taken as the default too: a
 * status-only channel sets WASMOS_SYS_CHAN_STATUS_ONLY. result_chunk 0 carves
 * variable slices first-fit; a non-zero value carves result_bytes into fixed
 * chunks of that size. */
typedef struct {
    uint32_t sq_bytes;     /* power of two */
    uint32_t cq_entries;   /* power of two, >= 2 (one slot is the close acknowledgement's) */
    uint32_t inline_bytes; /* multiple of 4, or WASMOS_SYS_CHAN_STATUS_ONLY */
    uint32_t max_request;  /* 32 + max_request <= sq_bytes */
    uint32_t result_bytes; /* 0: no result buffer */
    uint32_t result_chunk; /* 0: variable slices */
} wasmos_sys_chan_params_t;

#define WASMOS_SYS_CHAN_STATUS_ONLY 0xFFFFFFFFu

/* What a service accepts: the most of each size, the protocol it serves, the
 * channels it keeps per client context, and the offers it keeps deferred per
 * lender context (on_open answering WASMOS_SYS_CHAN_DEFER). A field left 0
 * takes its WASMOS_CHAN_LIMIT_DEFAULT_*; protocol is matched as given. */
typedef struct {
    uint32_t protocol;
    uint32_t sq_bytes;
    uint32_t cq_entries;
    uint32_t inline_bytes;
    uint32_t max_request;
    uint32_t result_bytes;
    uint32_t channels;
    uint32_t max_deferred_offers;
} wasmos_sys_chan_limits_t;

/* --- kernel ops --- */

/* How the cores reach the kernel. Every entry returns a non-negative value on
 * success or a negative packed code, the code of the host call or hook behind
 * it; `k` is the table's context. The runtimes' glue fills one table each
 * (wasmos_sys_chan_kops_wasm, wasmos_sys_chan_kops_native); the host tests
 * fill one over a simulated kernel.
 *  - acquire: a new transfer object of at least `size` bytes, owned by the
 *    caller and mapped into its memory: its id in *out_id, its bytes at
 *    *out_base (zeroed, page-aligned: a mapping of the object's whole pages),
 *    its real size in *out_size;
 *  - release: unmap and release an owned object (revoking its borrows);
 *  - borrow: lend an owned object to the owner of `grantee_ep` with `flags`
 *    (READ / WRITE, OFFER); the borrow id;
 *  - reborrow: sub-grant a borrow the caller holds; the downstream borrow id;
 *  - unborrow: end a borrow the caller lent; 0;
 *  - lent_borrow: the borrow through which context `lender` lent the caller
 *    object `buffer_id` with at least `flags`;
 *  - borrow_size: the object size behind a borrow the caller holds;
 *  - map_borrowed / unmap_borrowed: map a borrowed object into the caller's
 *    memory (READ | WRITE) at *out_base (page-aligned, the object's first
 *    byte), and unmap it. The rings sit at offset 0 of their objects, so
 *    both bases meet wasmos_ringbuf_hdr_t's 64-byte alignment; no offset a
 *    peer names places a ring;
 *  - read / write: copy `n` bytes out of / into object `buffer_id` at `off`,
 *    which the caller owns (borrow_id 0) or holds through borrow `borrow_id`;
 *  - notification_create: a new notification endpoint the caller owns;
 *  - notify: raise a notification endpoint the caller owns or is granted;
 *  - take: read and clear one the caller owns; how often it was raised;
 *  - grant / revoke: let the owner of `grantee_ep` ring the caller's
 *    notification endpoint `bell`, and end the grant held by `context`;
 *  - peer_await: report the end of the owner of `awaited` on `waiter` as a
 *    WASMOS_IPC_HANGUP naming `awaited` in arg0;
 *  - endpoint_owner: the context owning an endpoint;
 *  - ticks: the scheduler clock (wasmos_sched_ticks), for deadlines. */
typedef struct {
    int32_t (*acquire)(void* k, uint32_t size, uint32_t* out_id, void** out_base,
                       uint32_t* out_size);
    void (*release)(void* k, uint32_t buffer_id);
    int32_t (*borrow)(void* k, uint32_t grantee_ep, uint32_t buffer_id, uint32_t flags);
    int32_t (*reborrow)(void* k, uint32_t upstream_borrow, uint32_t grantee_ep, uint32_t flags);
    int32_t (*unborrow)(void* k, uint32_t borrow_id);
    int32_t (*lent_borrow)(void* k, uint32_t buffer_id, uint32_t lender, uint32_t flags);
    int32_t (*borrow_size)(void* k, uint32_t borrow_id);
    int32_t (*map_borrowed)(void* k, uint32_t buffer_id, uint32_t borrow_id, void** out_base);
    void (*unmap_borrowed)(void* k, uint32_t borrow_id);
    int32_t (*read)(void* k, uint32_t buffer_id, uint32_t borrow_id, uint32_t off, void* dst,
                    uint32_t n);
    int32_t (*write)(void* k, uint32_t buffer_id, uint32_t borrow_id, uint32_t off, const void* src,
                     uint32_t n);
    int32_t (*notification_create)(void* k);
    int32_t (*notify)(void* k, uint32_t endpoint);
    int32_t (*take)(void* k, uint32_t endpoint);
    int32_t (*grant)(void* k, uint32_t bell, uint32_t grantee_ep);
    int32_t (*revoke)(void* k, uint32_t bell, uint32_t context);
    int32_t (*peer_await)(void* k, uint32_t waiter, uint32_t awaited);
    int32_t (*endpoint_owner)(void* k, uint32_t endpoint);
    uint32_t (*ticks)(void* k);
} wasmos_sys_chan_kops_t;

/* The borrow flags the ops take (wasmos/api.h WASMOS_BUFFER_GRANT_*). */
#define WASMOS_SYS_CHAN_READ 0x1u
#define WASMOS_SYS_CHAN_WRITE 0x2u
#define WASMOS_SYS_CHAN_OFFER 0x4u

/* The kernel's WASMOS_IPC_HANGUP and WASMOS_IPC_BORROW_OFFER, as the cores
 * read them from a message (abi/opcodes.yaml). */
typedef struct {
    uint32_t type;
    uint32_t source;
    uint32_t arg0;
    uint32_t arg1;
    uint32_t arg2;
    uint32_t arg3;
} wasmos_sys_chan_msg_t;

/* A hangup's arg0 for a watched context (IPC_ENDPOINT_NONE). */
#define WASMOS_SYS_CHAN_NO_ENDPOINT 0xFFFFFFFFu

/* --- client --- */

typedef struct wasmos_sys_chan_client wasmos_sys_chan_client_t;
typedef struct wasmos_sys_chan wasmos_sys_chan_t;
typedef struct wasmos_sys_chan_op wasmos_sys_chan_op_t;
typedef struct wasmos_sys_chan_att wasmos_sys_chan_att_t;

/* A request's end, run exactly once per submission: with its completion, or
 * with WASMOS_ERR_CHAN_CLOSED, WASMOS_PEER_GONE, WASMOS_ERR_CHAN_CANCELLED,
 * WASMOS_TIMEOUT or WASMOS_ERR_CHAN_PROTOCOL in op->status when it ends
 * without one. It runs after the request's attached range is released and the
 * submission's attachment reference dropped. `op` is the caller's record when
 * the submission passed one; otherwise the library's, valid for the call --
 * and, when op->holds_slice, until wasmos_sys_chan_release_result. */
typedef void (*wasmos_sys_chan_cb)(void* user, wasmos_sys_chan_op_t* op);

/* An open's or a detach's end: 0 or a negative code. */
typedef void (*wasmos_sys_chan_status_cb)(void* user, int32_t status);

/* A request's target in an attached application buffer (submit_to): the
 * buffer, the borrow it is held through when the caller is a borrower
 * (0 when it owns it) and the context that lent it, the range, and the rights
 * the service needs. With a non-zero upstream_borrow the submission attaches
 * the buffer itself, by reborrowing that grant on the first reference, once
 * the kernel confirms that upstream_borrow is the grant through which `lender`
 * lent the caller `buffer_id` with at least `rights` (lent_borrow): a borrow
 * id alone may name another lender's object, so a relay never forwards a
 * (buffer, borrow) pair it has not had confirmed. The reborrow carries exactly
 * the rights of the target that made it. While it is held, a target needing a
 * right it lacks (a READ input target meeting a WRITE reborrow, or the
 * reverse) is refused WASMOS_ERR_CHAN_RIGHTS_BUSY and is admitted once the
 * reborrow is undone: the kernel holds one borrow per (object, borrower) and
 * cannot widen one (TODO(#1177)). WASMOS_ERR_CHAN_NOT_LENT means the lender
 * never lent those rights.
 *  - rights containing WASMOS_SYS_CHAN_WRITE: a RESULT target, which receives
 *    the request's result (capacity = result_max);
 *  - rights WASMOS_SYS_CHAN_READ alone: an INPUT target, request input the
 *    service reads (such as a WRITE's data): the service is lent the range
 *    whatever its size, the request carries no result (result_max 0), and the
 *    range stays held until the service can no longer read it. */
typedef struct {
    uint32_t buffer_id;
    uint32_t upstream_borrow;
    uint32_t offset;
    uint32_t capacity;
    uint32_t rights;
    uint32_t lender; /* upstream_borrow != 0: the context that lent buffer_id */
} wasmos_sys_chan_target_t;

/* Submission flags. NO_RING stores the record without publishing it: a
 * wasmos_sys_chan_flush (or the loop's pre-park hook, or the next poll)
 * publishes everything stored and rings once. */
#define WASMOS_SYS_CHAN_NO_RING 0x1u

/* A request's state (wasmos_sys_chan_op_t.state). */
#define WASMOS_SYS_CHAN_OP_WAIT_SLICE 1u /* the slice queue; holds nothing */
#define WASMOS_SYS_CHAN_OP_WAIT 2u       /* the general queue; holds nothing */
#define WASMOS_SYS_CHAN_OP_ADMITTED 3u   /* holds its CQ slot, token and slice or range */
#define WASMOS_SYS_CHAN_OP_DONE 4u       /* completion consumed; holds its slice until released */
#define WASMOS_SYS_CHAN_OP_FREE 5u       /* holds nothing */

/* One request. The fields above the line are its result, valid once it has
 * ended: status, the echoed opcode, the four reply words, and the result --
 * `result` points to the inline bytes (a library copy) or, for a SLICE, into
 * the channel's result buffer, which stays readable until
 * wasmos_sys_chan_release_result; an ATTACHED result is in the caller's range
 * (`result` NULL). Below the line is the library's. The library allocates the
 * op of every submission; a futures-form submission passes a caller-owned
 * record as well, which receives the result (the view, `is_view`). */
struct wasmos_sys_chan_op {
    int32_t status;
    uint32_t opcode;
    uint32_t reply[4];
    uint32_t result_length;
    const uint8_t* result;
    /* ---- */
    wasmos_sys_chan_op_t* next;
    wasmos_sys_chan_op_t* prev;
    wasmos_sys_chan_t* chan;
    wasmos_sys_chan_cb cb;
    void* user;
    uint8_t* payload;
    uint32_t length;
    uint32_t token;
    uint32_t target;
    uint32_t result_max;
    uint32_t result_buffer_id;
    uint32_t result_offset;
    wasmos_sys_chan_att_t* att; /* ATTACHED: the attachment it holds a reference on */
    uint32_t copy_to_range;     /* submit_to sent INLINE: copy the result into the range */
    uint32_t input_range;       /* an INPUT target: the service reads the range */
    uint32_t range_offset;      /* the attached range (ATTACHED, copy_to_range or input) */
    uint32_t range_capacity;
    uint8_t* inline_copy;   /* the inline result, library heap */
    uint32_t deadline_tick; /* with has_deadline: when it ends WASMOS_TIMEOUT */
    uint8_t has_deadline;
    uint8_t state;       /* WASMOS_SYS_CHAN_OP_* */
    uint8_t ended;       /* the callback has run */
    uint8_t end_pending; /* ended early; the callback waits for the range */
    int32_t end_status;  /* the status end_pending reports */
    /* A futures-form record is a VIEW (is_view): the library keeps the request
     * in an op of its own, `peer`, and copies the result into the view at the
     * end, so the caller may reuse the record once its future settles. `peer`
     * links the two while the library op still refers to the view: until the
     * end, or until release_result for a SLICE result. */
    wasmos_sys_chan_op_t* peer;
    uint8_t is_view;
    uint8_t holds_slice;
    uint8_t flags;
    uint8_t in_callback; /* its callback is running: a release there defers the free */
};

/* An application buffer lent to one service, shared by every channel the
 * client has open to it (docs/architecture/33-completion-ports.md, "Result
 * targets"). Keyed by (service endpoint, buffer) for one the client owns and
 * by (service endpoint, upstream borrow) for one it reborrowed. refs counts
 * the caller's attaches and every submission holding a range; the borrow is
 * undone with the last reference. A last unborrow the kernel refuses with
 * WASMOS_ERR_XFER_BUFFER_DMA_MAPPED keeps the record with no references
 * (`retry`), and every client poll tries it again. */
struct wasmos_sys_chan_att {
    wasmos_sys_chan_att_t* next;
    uint32_t service_ep;
    uint32_t buffer_id;
    uint32_t upstream;    /* the grant reborrowed; 0 for an owned buffer */
    uint32_t lender;      /* the context that granted upstream; 0 for an owned buffer */
    uint32_t borrow_id;   /* the service's borrow */
    uint32_t rights;      /* what borrow_id carries */
    uint32_t lent_rights; /* rights lender is confirmed to have lent through upstream */
    uint64_t size;
    uint32_t refs;
    uint32_t caller_refs;
    uint8_t retry;
    /* Ranges outstanding requests hold, `range_count` of `range_cap`. */
    struct {
        uint32_t offset;
        uint32_t length;
    }* ranges;
    uint32_t range_count;
    uint32_t range_cap;
    wasmos_sys_chan_status_cb on_detached; /* a detach waiting for the last reference */
    void* detached_user;
};

/* A channel's client-side state (caller-owned, live until it is closed). */
#define WASMOS_SYS_CHAN_OPENING 1u
#define WASMOS_SYS_CHAN_OPEN 2u
#define WASMOS_SYS_CHAN_CLOSING 3u
#define WASMOS_SYS_CHAN_CLOSED 4u

struct wasmos_sys_chan {
    wasmos_sys_chan_t* next;
    wasmos_sys_chan_client_t* cl;
    uint32_t state;
    int32_t status; /* the open's status, then the reason it closed */
    uint32_t service_ep;
    uint32_t service_doorbell;
    uint32_t protocol;
    wasmos_sys_chan_params_t params;
    uint32_t slot_bytes;
    /* The four buffers: id, mapping, size. */
    uint32_t sq_id, cq_id, res_id, desc_id;
    uint8_t *sq_base, *cq_base, *res_base, *desc_base;
    uint32_t sq_size, cq_size, res_size, desc_size;
    uint32_t sq_borrow, cq_borrow, res_borrow, desc_borrow;
    wasmos_ringbuf_t sq;
    wasmos_ringbuf_t cq;
    /* Requests: the general and slice queues (FIFO) and those admitted. */
    wasmos_sys_chan_op_t *wait_head, *wait_tail;
    wasmos_sys_chan_op_t *slice_head, *slice_tail;
    wasmos_sys_chan_op_t* admitted;
    uint32_t outstanding; /* admitted, completion not consumed; <= cq_entries - 1 */
    uint32_t next_token;
    /* Result space: fixed chunks (a bitmap of chunk_count bits) or variable
     * holes ({offset, length}, sorted by offset, hole_count of hole_cap). */
    uint32_t* chunk_map;
    uint32_t chunk_count;
    struct {
        uint32_t offset;
        uint32_t length;
    }* holes;
    uint32_t hole_count;
    uint32_t hole_cap;
    uint32_t done_slices; /* DONE slices the caller has not released */
    uint8_t unflushed;    /* SQ records stored, not published */
    uint8_t cq_consumed;  /* CQ slots consumed, read not published */
    uint8_t close_owed;   /* the close record waits for SQ room */
    uint8_t closed_ack;   /* the acknowledgement or the hangup arrived */
    uint8_t has_deadline;
    uint32_t deadline_tick;
    uint8_t* slot_copy;        /* slot_bytes: the private copy of one CQ slot */
    wasmos_chan_open_t answer; /* the descriptor as the service answered it */
    wasmos_sys_chan_status_cb on_open;
    void* open_user;
    wasmos_sys_chan_status_cb on_closed;
    void* closed_user;
};

/* The client core: one doorbell for all the caller's channels, the endpoint
 * it receives hangups on, its channels, and the attachments they share. */
struct wasmos_sys_chan_client {
    const wasmos_sys_chan_kops_t* kops;
    void* k;
    uint32_t doorbell;
    uint32_t hangup_endpoint;
    wasmos_sys_chan_t* chans;
    wasmos_sys_chan_att_t* atts;
    uint32_t retry_count; /* attachments waiting for a refused unborrow's retry */
    uint32_t list_gen;    /* bumped when a channel leaves `chans` */
    uint32_t polling;
    uint32_t repoll;
};

/* Set up a client core over `kops`: create its doorbell, which the caller
 * watches in its own select set (cl->doorbell). `hangup_endpoint` is a
 * message endpoint the caller owns and receives on; the service's end arrives
 * there as a WASMOS_IPC_HANGUP, which the caller hands to
 * wasmos_sys_chan_client_on_message. Returns 0 or the notification create's
 * code. */
int32_t wasmos_sys_chan_client_init_ops(wasmos_sys_chan_client_t* cl,
                                        const wasmos_sys_chan_kops_t* kops, void* k,
                                        uint32_t hangup_endpoint);

/* Start opening `chan` to `service_ep`: grant the service a ring, acquire and
 * lend the rings and result buffer, await the service, and lend the open
 * descriptor with OFFER. `params` NULL takes every default. on_open runs once,
 * from a later poll, with 0 when the service accepted, the code it wrote (a
 * WASMOS_ERR_CHAN_* code, or the service's own such as WASMOS_NOMEM),
 * WASMOS_PEER_GONE when it ended, or WASMOS_TIMEOUT when timeout_ms (> 0)
 * passed first; a failed open has released everything. Returns 0, or a
 * negative code when nothing was started (WASMOS_ERR_CHAN_BAD_OPEN for params
 * that do not fit each other, WASMOS_NOMEM, a kernel op's code). */
int32_t wasmos_sys_chan_open_cb(wasmos_sys_chan_client_t* cl, wasmos_sys_chan_t* chan,
                                uint32_t service_ep, uint32_t protocol,
                                const wasmos_sys_chan_params_t* params, int32_t timeout_ms,
                                wasmos_sys_chan_status_cb on_open, void* user);

/* Submit one request whose result goes inline (result_max <= inline_bytes) or
 * into a slice of the result buffer. `op`, when non-NULL, is a caller-owned
 * record that receives the result (the futures form); it must stay live until
 * cb has run, and the caller may cancel through it. cb runs once
 * with its end. A request that cannot be admitted yet waits in the backlog.
 * Returns 0; WASMOS_ERR_CHAN_NO_CAPACITY for one that can never be admitted;
 * WASMOS_ERR_CHAN_CLOSED on a channel that is not open; WASMOS_NOMEM; or
 * WASMOS_INVAL. On a refusal cb does not run. */
int32_t wasmos_sys_chan_submit_cb(wasmos_sys_chan_t* chan, wasmos_sys_chan_op_t* op,
                                  uint32_t opcode, const void* payload, uint32_t length,
                                  uint32_t result_max, int32_t timeout_ms, uint32_t flags,
                                  wasmos_sys_chan_cb cb, void* user);

/* As wasmos_sys_chan_submit_cb, with a range of an attached application
 * buffer as the request's target (wasmos_sys_chan_target_t). A RESULT target's
 * capacity is result_max; one at most inline_bytes goes INLINE and the library
 * copies the result into the range at its completion. An INPUT target is lent
 * to the service whatever its size and the request has no result. Either
 * range is held until the service can no longer touch it.
 * WASMOS_ERR_CHAN_NOT_ATTACHED for a buffer not attached (upstream_borrow 0)
 * or a range overlapping one held; WASMOS_ERR_CHAN_NO_CAPACITY for a range
 * outside the extent; WASMOS_ERR_CHAN_NOT_LENT for an upstream_borrow that is
 * not `lender`'s grant of buffer_id with the rights;
 * WASMOS_ERR_CHAN_RIGHTS_BUSY for an upstream_borrow target needing a right
 * the held reborrow of that grant lacks (submit again once it is undone); a
 * reborrow's code for an upstream_borrow target that cannot be attached. */
int32_t wasmos_sys_chan_submit_to_cb(wasmos_sys_chan_t* chan, wasmos_sys_chan_op_t* op,
                                     uint32_t opcode, const void* payload, uint32_t length,
                                     const wasmos_sys_chan_target_t* target, int32_t timeout_ms,
                                     uint32_t flags, wasmos_sys_chan_cb cb, void* user);

/* Publish every stored request and the consumed CQ slots -- CQ read first,
 * SQ write second -- and ring the service once if anything went out. */
void wasmos_sys_chan_flush(wasmos_sys_chan_t* chan);

/* End a request early with WASMOS_ERR_CHAN_CANCELLED; a submission's
 * timeout_ms (> 0) ends it the same way with WASMOS_TIMEOUT. A waiting one is
 * removed; an admitted one keeps its token, slot and slice until the late
 * completion. An INLINE or SLICE request's callback runs now; an ATTACHED
 * one's when the service can no longer write its range (the completion, the
 * close acknowledgement or the hangup). Cancelling an ended request changes
 * nothing. `op` is the record the submission passed. */
void wasmos_sys_chan_cancel(wasmos_sys_chan_op_t* op);

/* Give back what a result holds. For a caller's record: its slice and its
 * inline copy, once per record after its result was read (a record that holds
 * nothing is left as it is). For a library op passed to a callback with
 * holds_slice set: its slice and the op itself, once -- from inside that
 * callback too, where the slice is given back at once and the op is freed when
 * the callback returns; a library op without a slice is freed when its
 * callback returns and is never passed here. */
void wasmos_sys_chan_release_result(wasmos_sys_chan_t* chan, wasmos_sys_chan_op_t* op);

/* Close: write the close record, end every outstanding request with
 * WASMOS_ERR_CHAN_CLOSED (an ATTACHED one at the acknowledgement) and remove
 * the backlog. on_closed runs once at the acknowledgement or the service's
 * hangup, or with WASMOS_TIMEOUT after timeout_ms (> 0), once the library has
 * released its buffers. After a close that timed out, a request with an
 * ATTACHED target still holds its range and ends at the service's hangup;
 * until then the channel stays on the client's list and its memory must stay
 * live. Returns 0 or WASMOS_ERR_CHAN_CLOSED for a channel not open. */
int32_t wasmos_sys_chan_close_cb(wasmos_sys_chan_t* chan, int32_t timeout_ms,
                                 wasmos_sys_chan_status_cb on_closed, void* user);

/* Attachments (counted per service endpoint, shared by the client's channels
 * to it). attach_buffer lends an owned buffer of `size` bytes with `rights`,
 * or adds a reference to its attachment (rights must be a subset);
 * attach_lent reborrows the grant `upstream_borrow` with `rights`, which must
 * be the grant through which `lender` lent the caller `buffer_id` with them.
 * Return 0, WASMOS_ERR_XFER_BUFFER_RIGHTS_AMPLIFICATION (attach_buffer),
 * WASMOS_ERR_CHAN_NOT_LENT (attach_lent: not that grant, or not with
 * `rights`), WASMOS_ERR_CHAN_RIGHTS_BUSY (attach_lent: a held reborrow of the
 * grant lacks `rights`, as for a target), or the kernel's code. */
int32_t wasmos_sys_chan_attach_buffer(wasmos_sys_chan_t* chan, uint32_t buffer_id, uint32_t size,
                                      uint32_t rights);
int32_t wasmos_sys_chan_attach_lent(wasmos_sys_chan_t* chan, uint32_t buffer_id, uint32_t lender,
                                    uint32_t upstream_borrow, uint32_t rights);
/* Drop the caller's reference now; when it was the last and no range is held,
 * undo the borrow before returning and return its status (a DMA_MAPPED refusal
 * is kept for retry); 0 while references remain; WASMOS_ERR_CHAN_NOT_ATTACHED
 * for none. */
int32_t wasmos_sys_chan_detach_now(wasmos_sys_chan_t* chan, uint32_t buffer_id);
/* Drop the caller's reference; cb runs once the last reference has gone and
 * the borrow is undone, with the unborrow's status, or with WASMOS_PEER_GONE
 * when the service ends first (its borrows end with it). Returns 0 or
 * WASMOS_ERR_CHAN_NOT_ATTACHED. */
int32_t wasmos_sys_chan_detach_cb(wasmos_sys_chan_t* chan, uint32_t buffer_id,
                                  wasmos_sys_chan_status_cb cb, void* user);

/* Take the caller's WASMOS_IPC_HANGUP messages (never consumed: returns 0).
 * One naming a service endpoint delivers the completions that service
 * published before it ended, then ends every channel to it with
 * WASMOS_PEER_GONE, forgets the attachments lent to it, and ends a detach
 * waiting for one with WASMOS_PEER_GONE. */
int32_t wasmos_sys_chan_client_on_message(wasmos_sys_chan_client_t* cl,
                                          const wasmos_sys_chan_msg_t* msg);

/* Once per turn, before the caller parks: take the doorbell, settle opens,
 * consume completions and run their callbacks, expire deadlines, retry
 * refused unborrows, admit backlogged requests and flush. */
void wasmos_sys_chan_client_poll(wasmos_sys_chan_client_t* cl);

/* The earliest deadline among the client's requests, opens and closes, as a
 * sched_ticks value in *out_tick: 1 when there is one, else 0. Only deadlines
 * that wasmos_sys_chan_client_poll acts on count (a request of a channel past
 * CLOSING, or one already ended, has none), so a poll at or after the tick
 * clears it. A caller bounds its park by it. */
int32_t wasmos_sys_chan_client_next_deadline(const wasmos_sys_chan_client_t* cl,
                                             uint32_t* out_tick);

/* --- service --- */

typedef struct wasmos_sys_chan_service wasmos_sys_chan_service_t;
typedef struct wasmos_sys_chan_svc_chan wasmos_sys_chan_svc_chan_t;

/* A reference to one request handle: never a pointer, so a stale reference
 * (its request completed, its slot reused) resolves to nothing. */
typedef struct {
    uint32_t index;
    uint32_t generation;
} wasmos_sys_chan_req_ref_t;

/* One validated request, a read-only view valid for the on_request call. A
 * service that answers later keeps `ref` (and copies the payload it needs). */
typedef struct {
    wasmos_sys_chan_req_ref_t ref;
    uint32_t token;
    uint32_t opcode;
    uint32_t result_target;    /* WASMOS_CHAN_RESULT_* */
    uint32_t result_buffer_id; /* SLICE: the result buffer; ATTACHED: the application buffer */
    uint32_t result_borrow_id; /* the service's borrow of that buffer; 0 for INLINE */
    uint32_t result_offset;
    uint32_t result_max;
    const uint8_t* payload;
    uint32_t length;
    uint32_t client_context;
    wasmos_sys_chan_svc_chan_t* chan;
} wasmos_sys_chan_req_t;

/* on_open's and on_request's "not now". A deferred offer is kept unanswered
 * and offered again after wasmos_sys_chan_service_resume; a deferred record
 * stays in the SQ and is copied afresh by the next scan, which the resume's
 * ring starts (doc 33 §"Batched submission"). */
#define WASMOS_SYS_CHAN_DEFER 1

/* The service's callbacks:
 *  - on_open: a channel passed the library's checks; 0 accepts, a negative
 *    code refuses it (written into the descriptor), WASMOS_SYS_CHAN_DEFER
 *    keeps the offer unanswered with nothing mapped;
 *  - on_request: one validated request; 0 (taken: the service calls
 *    wasmos_sys_chan_complete on every path that ends it) or
 *    WASMOS_SYS_CHAN_DEFER (the record stays in the SQ);
 *  - on_drop: the channel was dropped (close record, dead header, violation,
 *    the client's end), once, before any later complete returns CLOSED;
 *  - on_unmap: the channel's SQ and CQ windows were unmapped, once for every
 *    channel on_open accepted: at the drop, or -- for a close -- after its
 *    acknowledgement, which waits for its last handle. Until then the
 *    channel holds its windows and its place in limit_channels. */
typedef struct {
    int32_t (*on_open)(wasmos_sys_chan_service_t* svc, wasmos_sys_chan_svc_chan_t* chan,
                       uint32_t context, void* user);
    int32_t (*on_request)(wasmos_sys_chan_service_t* svc, const wasmos_sys_chan_req_t* req,
                          void* user);
    void (*on_drop)(wasmos_sys_chan_service_t* svc, wasmos_sys_chan_svc_chan_t* chan,
                    uint32_t context, void* user);
    void (*on_unmap)(wasmos_sys_chan_service_t* svc, wasmos_sys_chan_svc_chan_t* chan,
                     uint32_t context, void* user);
} wasmos_sys_chan_service_ops_t;

/* One request handle (the service-wide pool). */
typedef struct {
    uint32_t generation;
    uint8_t in_use;
    uint8_t target;
    wasmos_sys_chan_svc_chan_t* chan;
    uint32_t chan_generation;
    uint32_t token;
    uint32_t opcode;
    uint32_t buffer_id;
    uint32_t borrow_id;
    uint32_t offset;
    uint32_t result_max;
    uint32_t written; /* bytes wasmos_sys_chan_result_write placed */
    uint8_t* scratch; /* INLINE: result_write's bytes, copied into the slot */
    uint32_t next_free;
} wasmos_sys_chan_handle_t;

/* A deferred offer: the kernel's notice and the descriptor copy. */
typedef struct wasmos_sys_chan_offer {
    struct wasmos_sys_chan_offer* next;
    uint32_t buffer_id;
    uint32_t borrow_id;
    uint32_t lender;
    wasmos_chan_open_t desc;
} wasmos_sys_chan_offer_t;

/* The service's view of one channel. */
struct wasmos_sys_chan_svc_chan {
    uint32_t context;
    uint32_t generation;
    uint8_t dropped;
    uint8_t closing; /* the close record was read: acknowledge at the last handle */
    uint8_t unmapped;
    uint8_t paused;    /* a DEFER stopped taking from it for the rest of the scan */
    uint8_t cq_dirty;  /* completions produced, not published */
    uint8_t ring_owed; /* the client is owed a ring */
    uint32_t handles;  /* in flight, at most cq_entries */
    uint32_t protocol;
    uint32_t sq_bytes, cq_entries, inline_bytes, max_request, result_bytes;
    uint32_t slot_bytes;
    uint32_t sq_id, cq_id, res_id;
    uint32_t sq_borrow, cq_borrow, res_borrow;
    uint32_t client_doorbell;
    uint8_t *sq_base, *cq_base;
    wasmos_ringbuf_t sq;
    wasmos_ringbuf_t cq;
    uint8_t* record; /* 4 + 28 + max_request bytes: the private copy of one record */
    void* user;      /* the service's */
};

struct wasmos_sys_chan_service {
    const wasmos_sys_chan_kops_t* kops;
    void* k;
    uint32_t doorbell;
    wasmos_sys_chan_limits_t limits;
    const wasmos_sys_chan_service_ops_t* ops;
    void* user;
    /* Channels, chan_count of chan_cap, in scan rotation; cursor is where the
     * next scan starts: after the last channel that had a record taken. */
    wasmos_sys_chan_svc_chan_t** chans;
    uint32_t chan_count;
    uint32_t chan_cap;
    uint32_t cursor;
    wasmos_sys_chan_offer_t* deferred;
    wasmos_sys_chan_handle_t* handles;
    uint32_t handle_cap;
    uint32_t free_handle; /* head of the free list, handle_cap when empty */
    uint8_t in_scan;
    uint8_t rescan_owed;
    uint8_t resume_owed;
    uint8_t drop_depth; /* on_drop calls running: a finished channel is freed after them */
};

/* Set up a service core over `kops`: create its doorbell, which the caller
 * watches (svc->doorbell). `limits` NULL takes every default (protocol 0).
 * Returns 0 or the notification create's code. */
int32_t wasmos_sys_chan_service_init_ops(wasmos_sys_chan_service_t* svc,
                                         const wasmos_sys_chan_kops_t* kops, void* k,
                                         const wasmos_sys_chan_limits_t* limits,
                                         const wasmos_sys_chan_service_ops_t* ops, void* user);

/* Take the caller's WASMOS_IPC_BORROW_OFFER (consumed: returns 1) and
 * WASMOS_IPC_HANGUP (never consumed: returns 0) messages. A hangup naming a
 * context drops all of its channels and its deferred offers. */
int32_t wasmos_sys_chan_service_on_message(wasmos_sys_chan_service_t* svc,
                                           const wasmos_sys_chan_msg_t* msg);

/* Once per turn, after receiving: take the doorbell, retry deferred offers
 * after a resume, scan, and publish completions. */
void wasmos_sys_chan_service_poll(wasmos_sys_chan_service_t* svc);
/* The scan of _poll without the take, for a loop whose doorbell slot took it.
 * Not re-entrant: a scan requested from inside a handler is performed by the
 * scan in progress before it returns. */
void wasmos_sys_chan_service_scan(wasmos_sys_chan_service_t* svc);
/* Publish completions made between scans and ring their clients once. */
void wasmos_sys_chan_service_flush(wasmos_sys_chan_service_t* svc);
/* Ring the service's own doorbell after a DEFER, once it has room again: the
 * next poll re-runs deferred opens and scans. */
void wasmos_sys_chan_service_resume(wasmos_sys_chan_service_t* svc);

/* Complete the request `ref` names: write `result` (`length` bytes) per its
 * target, then its CQ slot with `status` and `reply` (NULL: four zeros), then
 * free the handle. With `result` NULL nothing is written: an INLINE request
 * reports what wasmos_sys_chan_result_write placed, a SLICE or ATTACHED one
 * the larger of that and `length` -- the bytes a third party the service
 * forwarded the target to placed there. A result over result_max is not
 * written: the request completes
 * WASMOS_ERR_CHAN_RESULT_TOO_LARGE with no bytes; a write the kernel refuses
 * completes with its code. Returns 0; WASMOS_ERR_CHAN_CLOSED for a dropped
 * channel (nothing written, the handle freed), a CQ the client let fill
 * (nothing written, the handle freed, the channel dropped) or a stale
 * reference (nothing touched). */
int32_t wasmos_sys_chan_complete(wasmos_sys_chan_service_t* svc, wasmos_sys_chan_req_ref_t ref,
                                 int32_t status, const uint32_t* reply, const void* result,
                                 uint32_t length);
/* 1 while the handle is live and its channel open, else 0. */
int32_t wasmos_sys_chan_req_live(const wasmos_sys_chan_service_t* svc,
                                 wasmos_sys_chan_req_ref_t ref);
/* Write `n` bytes at offset `at` of the request's result: into the inline
 * scratch (copied into the slot at complete) or the target range. Returns 0;
 * WASMOS_ERR_CHAN_RESULT_TOO_LARGE past result_max; WASMOS_ERR_CHAN_CLOSED for
 * a dropped channel or stale reference; the kernel's code. */
int32_t wasmos_sys_chan_result_write(wasmos_sys_chan_service_t* svc, wasmos_sys_chan_req_ref_t ref,
                                     uint32_t at, const void* src, uint32_t n);

/* A request's result target, for a service that has a device place the result:
 * kind (WASMOS_CHAN_RESULT_*), the buffer and the service's own borrow of it
 * (0 for INLINE), the offset and the capacity. */
typedef struct {
    uint32_t kind;
    uint32_t buffer_id;
    uint32_t borrow_id;
    uint32_t offset;
    uint32_t capacity;
} wasmos_sys_chan_result_target_t;

int32_t wasmos_sys_chan_result_target(const wasmos_sys_chan_service_t* svc,
                                      wasmos_sys_chan_req_ref_t ref,
                                      wasmos_sys_chan_result_target_t* out);

#ifdef __cplusplus
}
#endif

#endif /* WASMOS_CHAN_H */
