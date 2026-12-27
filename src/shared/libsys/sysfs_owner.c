/* sysfs_owner.c - the owner side of the sysfs protocol over a libsys event
 * loop, for the WASM and the native runtime. Contract in wasmos/libsys.h
 * ("sysfs owners"), which the native spelling in wasmos/libsys_native.h
 * shares; protocol in docs/architecture/40-sysfs.md ("Registration",
 * "Rendering", "Lifetimes", "Owner Streams").
 *
 * Compiled once per runtime. Exactly one define selects the runtime and with
 * it the transport (docs/architecture/14-libsys-and-service-runtime.md,
 * "Shared Sources"):
 *
 *   WASMOS_COROUTINES_RUNTIME_WASM    transport_wasm.h, the wasmos_sys_sysfs_*
 *                                     records and entry points
 *   WASMOS_COROUTINES_RUNTIME_NATIVE  transport_native.h, the
 *                                     wasmos_sys_native_sysfs_owner_* ones
 *
 * The public records keep the layouts each runtime's header fixes, and the two
 * differ in how a record says it holds a buffer or has a request in flight;
 * the record section below maps both onto one set of accessors. Everything
 * after it is the same for both runtimes, except stream serving
 * (wasmos_sys_sysfs_owner_serve_streams, wasmos_sys_sysfs_stream_answer),
 * which only the WASM runtime offers (40-sysfs.md, "Ownership").
 *
 * Buffers. The owner is the client of every request it sends, so it owns the
 * buffers they travel in (docs/architecture/12-dma-transfers.md): the queue of
 * requests not yet sent, which is never lent; each REGISTER descriptor, lent
 * READ to sysfs and released when sysfs answers; and the class name of the
 * class subscription and lookup, which the process manager reads without a
 * grant. sysfs is the client of a render or stream request and owns its
 * buffer; the owner reaches it only when the requesting sysfs itself lent it. */
#if defined(WASMOS_COROUTINES_RUNTIME_WASM) == defined(WASMOS_COROUTINES_RUNTIME_NATIVE)
#error                                                                                             \
    "compile sysfs_owner.c with exactly one of WASMOS_COROUTINES_RUNTIME_WASM and WASMOS_COROUTINES_RUNTIME_NATIVE"
#endif

/* The owned buffers a record holds, each at most one at a time: the class
 * name of the subscription and of the lookup, the queue, and the REGISTER
 * descriptor in flight. */
typedef enum {
    SYSFS_OWNER_SUBSCRIBE,
    SYSFS_OWNER_LOOKUP,
    SYSFS_OWNER_QUEUE,
    SYSFS_OWNER_SENT,
} sysfs_owner_slot_t;

/* ---- records ------------------------------------------------------------ */

#if defined(WASMOS_COROUTINES_RUNTIME_WASM)
#include "transport_wasm.h"

typedef wasmos_sys_sysfs_owner_t sysfs_owner_t;
typedef wasmos_sys_sysfs_render_fn sysfs_render_fn;
typedef wasmos_sys_sysfs_replay_fn sysfs_replay_fn;
typedef wasmos_sys_sysfs_refused_fn sysfs_refused_fn;

#define SYSFS_OWNER_RENDER_MAX WASMOS_SYS_SYSFS_RENDER_MAX

/* Each slot's buffer id is -1 while it holds none. */
static int32_t* sysfs_owner_bid(sysfs_owner_t* owner, sysfs_owner_slot_t slot) {
    switch (slot) {
    case SYSFS_OWNER_SUBSCRIBE:
        return &owner->subscribe_bid;
    case SYSFS_OWNER_LOOKUP:
        return &owner->lookup_bid;
    case SYSFS_OWNER_QUEUE:
        return &owner->queue_bid;
    default:
        return &owner->sent_bid;
    }
}
static bool sysfs_owner_holds(sysfs_owner_t* owner, sysfs_owner_slot_t slot) {
    return *sysfs_owner_bid(owner, slot) >= 0;
}
static transport_xfer_t sysfs_owner_xfer(sysfs_owner_t* owner, sysfs_owner_slot_t slot) {
    transport_xfer_t xfer = {*sysfs_owner_bid(owner, slot)};
    return xfer;
}
static void sysfs_owner_hold(sysfs_owner_t* owner, sysfs_owner_slot_t slot,
                             const transport_xfer_t* xfer) {
    *sysfs_owner_bid(owner, slot) = xfer->id;
}
static void sysfs_owner_drop(sysfs_owner_t* owner, sysfs_owner_slot_t slot) {
    *sysfs_owner_bid(owner, slot) = -1;
}

/* `sent_request` is 0 while no request is in flight. */
static bool sysfs_owner_in_flight(const sysfs_owner_t* owner) {
    return owner->sent_request != 0;
}
static void sysfs_owner_set_in_flight(sysfs_owner_t* owner, transport_request_t request) {
    owner->sent_request = request;
}
static void sysfs_owner_set_idle(sysfs_owner_t* owner) {
    owner->sent_request = 0;
}

/* The most bytes of unsent requests the queue holds, and the largest REGISTER
 * descriptor: one transfer buffer (wasmos_xfer_buffer_size). */
static uint32_t sysfs_owner_buffer_max(void) {
    return (uint32_t)wasmos_xfer_buffer_size();
}
#else
#include "transport_native.h"

typedef wasmos_sys_native_sysfs_owner_t sysfs_owner_t;
typedef wasmos_sys_native_sysfs_render_fn sysfs_render_fn;
typedef wasmos_sys_native_sysfs_replay_fn sysfs_replay_fn;
typedef wasmos_sys_native_sysfs_refused_fn sysfs_refused_fn;

#define SYSFS_OWNER_RENDER_MAX WASMOS_SYS_NATIVE_SYSFS_RENDER_MAX

/* Each slot's buffer id is meaningful iff its has_* flag is set; the lookup's
 * and the queue's mappings are kept beside them, the other two are never read
 * back. */
typedef struct {
    uint32_t* id;
    uint8_t* held;
    uint8_t** map;
} sysfs_owner_fields_t;

static sysfs_owner_fields_t sysfs_owner_fields(sysfs_owner_t* owner, sysfs_owner_slot_t slot) {
    sysfs_owner_fields_t f;
    switch (slot) {
    case SYSFS_OWNER_SUBSCRIBE:
        f.id = &owner->subscribe_bid;
        f.held = &owner->has_subscribe;
        f.map = NULL;
        break;
    case SYSFS_OWNER_LOOKUP:
        f.id = &owner->lookup_bid;
        f.held = &owner->has_lookup;
        f.map = &owner->lookup_buf;
        break;
    case SYSFS_OWNER_QUEUE:
        f.id = &owner->queue_bid;
        f.held = &owner->has_queue;
        f.map = &owner->queue;
        break;
    default:
        f.id = &owner->sent_bid;
        f.held = &owner->has_sent;
        f.map = NULL;
        break;
    }
    return f;
}
static bool sysfs_owner_holds(sysfs_owner_t* owner, sysfs_owner_slot_t slot) {
    return *sysfs_owner_fields(owner, slot).held != 0;
}
static transport_xfer_t sysfs_owner_xfer(sysfs_owner_t* owner, sysfs_owner_slot_t slot) {
    transport_xfer_t xfer;
    switch (slot) {
    case SYSFS_OWNER_LOOKUP:
        xfer.id = owner->lookup_bid;
        xfer.map = owner->lookup_buf;
        break;
    case SYSFS_OWNER_QUEUE:
        xfer.id = owner->queue_bid;
        xfer.map = owner->queue;
        break;
    default:
        /* The subscription's and the descriptor's buffers are only released,
         * never read back, so no mapping is kept for them. */
        xfer.id = *sysfs_owner_fields(owner, slot).id;
        xfer.map = NULL;
        break;
    }
    return xfer;
}
static void sysfs_owner_hold(sysfs_owner_t* owner, sysfs_owner_slot_t slot,
                             const transport_xfer_t* xfer) {
    const sysfs_owner_fields_t f = sysfs_owner_fields(owner, slot);
    *f.id = xfer->id;
    *f.held = 1;
    if (f.map) {
        *f.map = xfer->map;
    }
}
static void sysfs_owner_drop(sysfs_owner_t* owner, sysfs_owner_slot_t slot) {
    const sysfs_owner_fields_t f = sysfs_owner_fields(owner, slot);
    *f.held = 0;
    if (f.map) {
        *f.map = NULL;
    }
}

/* `sent_request` is meaningful iff `in_flight`. */
static bool sysfs_owner_in_flight(const sysfs_owner_t* owner) {
    return owner->in_flight != 0;
}
static void sysfs_owner_set_in_flight(sysfs_owner_t* owner, transport_request_t request) {
    owner->sent_request = request;
    owner->in_flight = 1;
}
static void sysfs_owner_set_idle(sysfs_owner_t* owner) {
    owner->in_flight = 0;
    owner->sent_request = 0;
}

/* The most bytes of unsent requests the queue holds, and the largest REGISTER
 * descriptor: WASMOS_SYS_NATIVE_SYSFS_BUFFER_MAX, since the driver API reports
 * no transfer-buffer capacity. */
static uint32_t sysfs_owner_buffer_max(void) {
    return WASMOS_SYS_NATIVE_SYSFS_BUFFER_MAX;
}
#endif

/* ---- the queue ---------------------------------------------------------- */

/* A queued request: this header, then `len` payload bytes. REGISTER's payload
 * is one wasmos_sysfs_entry_t with its name and target; UNREGISTER's is the
 * 64-bit token. Records are packed with no padding, so every field is copied
 * out rather than addressed in place. */
#define SYSFS_OWNER_OP_REGISTER 1u
#define SYSFS_OWNER_OP_UNREGISTER 2u
typedef struct {
    uint32_t op;
    uint32_t len;
} sysfs_owner_op_t;

/* The first queue's size; it doubles as it fills, up to
 * sysfs_owner_buffer_max(). */
#define SYSFS_OWNER_QUEUE_INITIAL 1024u

/* The class name as the registry reads it -- NUL-padded, WASMOS_SVC_CLASS_MAX
 * bytes -- in a buffer large enough for the one entry a lookup writes back. */
#define SYSFS_OWNER_CLASS_BYTES                                                                    \
    (WASMOS_SVC_CLASS_MAX > sizeof(svc_class_entry_t) ? WASMOS_SVC_CLASS_MAX                       \
                                                      : (uint32_t)sizeof(svc_class_entry_t))

static const char k_sysfs_class[] = "sysfs";

static void sysfs_owner_release(sysfs_owner_t* owner, sysfs_owner_slot_t slot) {
    if (sysfs_owner_holds(owner, slot)) {
        transport_xfer_release(owner->loop, sysfs_owner_xfer(owner, slot).id);
        sysfs_owner_drop(owner, slot);
    }
}

static void sysfs_owner_refused(const sysfs_owner_t* owner, int32_t status, int32_t index) {
    if (owner->on_refused) {
        owner->on_refused(owner->user, status, index);
    }
}

static void sysfs_owner_drop_queue(sysfs_owner_t* owner) {
    sysfs_owner_release(owner, SYSFS_OWNER_QUEUE);
    owner->queue_cap = 0;
    owner->queue_len = 0;
    owner->queue_head = 0;
}

/* Drop the queue and the request in flight: the sysfs they were meant for is
 * gone or replaced. The in-flight intent is cancelled, so a late answer from
 * the old sysfs matches nothing. */
static void sysfs_owner_reset(sysfs_owner_t* owner) {
    if (sysfs_owner_in_flight(owner)) {
        transport_intent_cancel(owner->loop, owner->sent_request);
        sysfs_owner_set_idle(owner);
    }
    sysfs_owner_release(owner, SYSFS_OWNER_SENT);
    sysfs_owner_drop_queue(owner);
}

/* Make room for `need` more bytes at the queue's end, moving the unsent part
 * to the front of a larger buffer when it does not fit. Returns 0;
 * WASMOS_NOMEM when the queue would outgrow sysfs_owner_buffer_max() or no
 * buffer could be had; or the code of a copy that failed. */
static int32_t sysfs_owner_queue_reserve(sysfs_owner_t* owner, uint32_t need) {
    const uint32_t limit = sysfs_owner_buffer_max();
    const uint32_t pending = owner->queue_len - owner->queue_head;
    transport_xfer_t grown;
    uint32_t cap;
    int32_t rc;
    if (sysfs_owner_holds(owner, SYSFS_OWNER_QUEUE) &&
        need <= owner->queue_cap - owner->queue_len) {
        return 0;
    }
    if (need > limit || pending > limit - need) {
        return WASMOS_NOMEM;
    }
    cap = owner->queue_cap ? owner->queue_cap : SYSFS_OWNER_QUEUE_INITIAL;
    while (cap < pending + need) {
        cap = cap > limit / 2u ? limit : cap * 2u;
    }
    rc = transport_xfer_acquire(owner->loop, cap, &grown);
    if (rc != 0) {
        return rc;
    }
    if (pending > 0u) {
        const transport_xfer_t queue = sysfs_owner_xfer(owner, SYSFS_OWNER_QUEUE);
        rc = transport_xfer_copy(&queue, owner->queue_head, &grown, 0, pending);
        if (rc != 0) {
            transport_xfer_release(owner->loop, grown.id);
            return rc;
        }
    }
    sysfs_owner_release(owner, SYSFS_OWNER_QUEUE);
    sysfs_owner_hold(owner, SYSFS_OWNER_QUEUE, &grown);
    owner->queue_cap = cap;
    owner->queue_len = pending;
    owner->queue_head = 0;
    return 0;
}

/* Append one request: the record header, `head`, then `a` and `b`. Returns 0,
 * or sysfs_owner_queue_reserve's or a write's code. */
static int32_t sysfs_owner_queue_put(sysfs_owner_t* owner, uint32_t op, const void* head,
                                     uint32_t head_len, const char* a, uint32_t a_len,
                                     const char* b, uint32_t b_len) {
    const sysfs_owner_op_t rec = {op, head_len + a_len + b_len};
    transport_xfer_t queue;
    uint32_t at;
    int32_t rc = sysfs_owner_queue_reserve(owner, (uint32_t)sizeof(rec) + rec.len);
    if (rc != 0) {
        return rc;
    }
    queue = sysfs_owner_xfer(owner, SYSFS_OWNER_QUEUE);
    at = owner->queue_len;
    rc = transport_xfer_write(&queue, at, &rec, (uint32_t)sizeof(rec));
    at += (uint32_t)sizeof(rec);
    if (rc == 0) {
        rc = transport_xfer_write(&queue, at, head, head_len);
    }
    at += head_len;
    if (rc == 0 && a_len) {
        rc = transport_xfer_write(&queue, at, a, a_len);
    }
    at += a_len;
    if (rc == 0 && b_len) {
        rc = transport_xfer_write(&queue, at, b, b_len);
    }
    if (rc != 0) {
        return rc;
    }
    owner->queue_len += (uint32_t)sizeof(rec) + rec.len;
    return 0;
}

/* The record header at queue offset `pos` through *rec. Returns 0, or the
 * read's code. */
static int32_t sysfs_owner_record(sysfs_owner_t* owner, uint32_t pos, sysfs_owner_op_t* rec) {
    const transport_xfer_t queue = sysfs_owner_xfer(owner, SYSFS_OWNER_QUEUE);
    return transport_xfer_read(&queue, pos, rec, (uint32_t)sizeof(*rec));
}

/* The parent token of the REGISTER record at `pos`, through *parent and its
 * own through *token. Returns 0, or the read's code. */
static int32_t sysfs_owner_entry_tokens(sysfs_owner_t* owner, uint32_t pos, uint64_t* parent,
                                        uint64_t* token) {
    const transport_xfer_t queue = sysfs_owner_xfer(owner, SYSFS_OWNER_QUEUE);
    wasmos_sysfs_entry_t e;
    const int32_t rc = transport_xfer_read(
        &queue, pos + (uint32_t)sizeof(sysfs_owner_op_t), &e, (uint32_t)sizeof(e));
    if (rc != 0) {
        return rc;
    }
    *parent = e.parent_token;
    *token = e.token;
    return 0;
}

/* ---- sending ------------------------------------------------------------ */

static void sysfs_owner_on_answer(void* user, const transport_msg_t* msg);
static void sysfs_owner_on_sysfs_gone(void* user, int32_t status);

/* Record the intent just sent as the request in flight and give it the reject
 * callback for the sysfs's end. */
static void sysfs_owner_mark_sent(sysfs_owner_t* owner, transport_request_t request) {
    sysfs_owner_set_in_flight(owner, request);
    (void)transport_intent_on_reject(owner->loop, request, sysfs_owner_on_sysfs_gone);
}

/* Send the UNREGISTER at queue offset `at`. Returns 0, or the read's or the
 * send's code. */
static int32_t sysfs_owner_send_unregister(sysfs_owner_t* owner, uint32_t at) {
    const transport_xfer_t queue = sysfs_owner_xfer(owner, SYSFS_OWNER_QUEUE);
    uint64_t token = 0;
    transport_request_t request = 0;
    int32_t rc = transport_xfer_read(
        &queue, at + (uint32_t)sizeof(sysfs_owner_op_t), &token, (uint32_t)sizeof(token));
    if (rc != 0) {
        return rc;
    }
    rc = transport_intent_send(owner->loop,
                               owner->sysfs_endpoint,
                               owner->loop->receiver_endpoint,
                               SYSFS_UNREGISTER_REQ,
                               (transport_word_t)(uint32_t)token,
                               (transport_word_t)(uint32_t)(token >> 32),
                               0,
                               0,
                               sysfs_owner_on_answer,
                               owner,
                               &request);
    if (rc != 0) {
        return rc;
    }
    sysfs_owner_mark_sent(owner, request);
    return 0;
}

/* Whether a REGISTER record in [from, to) names `token` as its own. */
static bool sysfs_owner_batch_holds(sysfs_owner_t* owner, uint32_t from, uint32_t to,
                                    uint64_t token) {
    for (uint32_t pos = from; pos < to;) {
        sysfs_owner_op_t rec;
        uint64_t parent = 0;
        uint64_t own = 0;
        if (sysfs_owner_record(owner, pos, &rec) != 0 ||
            sysfs_owner_entry_tokens(owner, pos, &parent, &own) != 0) {
            return false;
        }
        if (own == token) {
            return true;
        }
        pos += (uint32_t)sizeof(rec) + rec.len;
    }
    return false;
}

/* The end of the batch at `at`: one subtree. It is the REGISTER record at
 * `at` and every record after it whose parent is a node of the batch, as far
 * as one descriptor of sysfs_owner_buffer_max() bytes holds; the first record
 * attached anywhere else starts the next batch. sysfs applies a request whole
 * or not at all, so a refusal then costs one subtree -- a record and its
 * attributes -- and not every sibling queued beside it. *size and *count
 * describe the descriptor. */
static uint32_t sysfs_owner_batch_end(sysfs_owner_t* owner, uint32_t at, uint32_t* size,
                                      uint32_t* count) {
    const uint32_t limit = sysfs_owner_buffer_max();
    uint32_t end = at;
    *size = (uint32_t)sizeof(wasmos_sysfs_register_header_t);
    *count = 0;
    while (end < owner->queue_len) {
        sysfs_owner_op_t rec;
        uint64_t parent = 0;
        uint64_t token = 0;
        if (sysfs_owner_record(owner, end, &rec) != 0 || rec.op != SYSFS_OWNER_OP_REGISTER ||
            sysfs_owner_entry_tokens(owner, end, &parent, &token) != 0 ||
            (*count > 0u &&
             (rec.len > limit - *size || !sysfs_owner_batch_holds(owner, at, end, parent)))) {
            break;
        }
        *size += rec.len;
        end += (uint32_t)sizeof(rec) + rec.len;
        (*count)++;
    }
    return end;
}

/* Send the batch [at, end) of `count` entries as one REGISTER descriptor of
 * `size` bytes, in a buffer the owner acquires and lends READ to sysfs.
 * Returns 0, or a negative code when it could not be sent; the buffer is then
 * released. */
static int32_t sysfs_owner_send_register(sysfs_owner_t* owner, uint32_t at, uint32_t end,
                                         uint32_t size, uint32_t count) {
    const wasmos_sysfs_register_header_t head = {WASMOS_SYSFS_REGISTER_VERSION, count};
    const transport_xfer_t queue = sysfs_owner_xfer(owner, SYSFS_OWNER_QUEUE);
    transport_xfer_t desc;
    transport_request_t request = 0;
    uint32_t out = (uint32_t)sizeof(head);
    int32_t rc;
    if (size > sysfs_owner_buffer_max()) {
        return WASMOS_ERR_SYSFS_BAD_REQUEST;
    }
    rc = transport_xfer_acquire(owner->loop, size, &desc);
    if (rc != 0) {
        return rc;
    }
    rc = transport_xfer_write(&desc, 0, &head, (uint32_t)sizeof(head));
    for (uint32_t pos = at; rc == 0 && pos < end;) {
        sysfs_owner_op_t rec;
        rc = sysfs_owner_record(owner, pos, &rec);
        if (rc != 0) {
            break;
        }
        rc = transport_xfer_copy(&queue, pos + (uint32_t)sizeof(rec), &desc, out, rec.len);
        out += rec.len;
        pos += (uint32_t)sizeof(rec) + rec.len;
    }
    if (rc == 0) {
        rc = transport_xfer_lend_read(owner->loop, owner->sysfs_endpoint, desc.id);
    }
    if (rc == 0) {
        rc = transport_intent_send(owner->loop,
                                   owner->sysfs_endpoint,
                                   owner->loop->receiver_endpoint,
                                   SYSFS_REGISTER_REQ,
                                   (transport_word_t)desc.id,
                                   0,
                                   (transport_word_t)size,
                                   0,
                                   sysfs_owner_on_answer,
                                   owner,
                                   &request);
    }
    if (rc != 0) {
        transport_xfer_release(owner->loop, desc.id);
        return rc;
    }
    sysfs_owner_hold(owner, SYSFS_OWNER_SENT, &desc);
    sysfs_owner_mark_sent(owner, request);
    return 0;
}

static void sysfs_owner_flush(sysfs_owner_t* owner) {
    if (!owner || !owner->loop || sysfs_owner_in_flight(owner) ||
        !transport_endpoint_valid(owner->sysfs_endpoint) ||
        !sysfs_owner_holds(owner, SYSFS_OWNER_QUEUE)) {
        return;
    }
    while (sysfs_owner_holds(owner, SYSFS_OWNER_QUEUE) && owner->queue_head < owner->queue_len &&
           !sysfs_owner_in_flight(owner)) {
        const uint32_t at = owner->queue_head;
        uint32_t size = 0;
        uint32_t count = 0;
        uint32_t end;
        sysfs_owner_op_t rec;
        if (sysfs_owner_record(owner, at, &rec) != 0) {
            /* An unreadable queue cannot be walked past: drop it whole. */
            sysfs_owner_drop_queue(owner);
            sysfs_owner_refused(owner, WASMOS_ERR_SYSFS_BAD_REQUEST, 0);
            return;
        }
        if (rec.op == SYSFS_OWNER_OP_UNREGISTER) {
            owner->queue_head = at + (uint32_t)sizeof(rec) + rec.len;
            if (sysfs_owner_send_unregister(owner, at) != 0) {
                sysfs_owner_refused(owner, WASMOS_ERR_SYSFS_BAD_REQUEST, 0);
            }
            continue;
        }
        end = sysfs_owner_batch_end(owner, at, &size, &count);
        if (count == 0u) {
            /* A record of no known kind: skip it. */
            end = at + (uint32_t)sizeof(rec) + rec.len;
        }
        owner->queue_head = end;
        /* A batch that cannot be sent -- larger than a descriptor, no buffer
         * to be had, a lend or a send refused -- is dropped whole and
         * reported, so the queue behind it moves. */
        if (count == 0u || sysfs_owner_send_register(owner, at, end, size, count) != 0) {
            sysfs_owner_refused(owner, WASMOS_ERR_SYSFS_BAD_REQUEST, 0);
        }
    }
    if (sysfs_owner_holds(owner, SYSFS_OWNER_QUEUE) && owner->queue_head >= owner->queue_len) {
        sysfs_owner_drop_queue(owner);
    }
}

/* ---- finding sysfs ------------------------------------------------------ */

/* State the tree again to the sysfs in use: what was queued or in flight is
 * dropped, and the owner adds everything from its own tables. */
static void sysfs_owner_replay(sysfs_owner_t* owner) {
    sysfs_owner_reset(owner);
    owner->on_replay(owner->user, owner);
    sysfs_owner_flush(owner);
}

/* SYSFS_IPC_RESP / SYSFS_IPC_ERROR for the request in flight. WASMOS_TIMEOUT
 * means sysfs could not settle the owner's entitlement in time (40-sysfs.md,
 * "Entitlement") and refused the request for that alone: the whole tree is
 * stated again, since what came after it may name what it would have
 * registered. */
static void sysfs_owner_on_answer(void* user, const transport_msg_t* msg) {
    sysfs_owner_t* owner = (sysfs_owner_t*)user;
    sysfs_owner_set_idle(owner);
    sysfs_owner_release(owner, SYSFS_OWNER_SENT);
    if (msg->type != SYSFS_IPC_RESP) {
        const int32_t status =
            (int32_t)msg->arg0 < 0 ? (int32_t)msg->arg0 : WASMOS_ERR_SYSFS_BAD_REQUEST;
        sysfs_owner_refused(owner, status, (int32_t)msg->arg1);
        if (status == WASMOS_TIMEOUT) {
            sysfs_owner_replay(owner);
            return;
        }
    }
    sysfs_owner_flush(owner);
}

/* Reject callback of the REGISTER or UNREGISTER in flight: the sysfs it went
 * to has ended (WASMOS_IPC_HANGUP), so its answer cannot come. What was lent
 * to it and the queue are released, as for SVC_CLASS_EVENT_REMOVE, adds are
 * dropped until a sysfs appears again, and the request is reported refused
 * with `status` (WASMOS_PEER_GONE). */
static void sysfs_owner_on_sysfs_gone(void* user, int32_t status) {
    sysfs_owner_t* owner = (sysfs_owner_t*)user;
    sysfs_owner_set_idle(owner);
    sysfs_owner_reset(owner);
    owner->sysfs_endpoint = TRANSPORT_ENDPOINT_NONE;
    sysfs_owner_refused(owner, status, 0);
}

/* A sysfs at `endpoint` is now the one registrations go to: everything queued
 * for an earlier one is dropped and the owner states its tree again. */
static void sysfs_owner_found(sysfs_owner_t* owner, transport_endpoint_t endpoint) {
    if (!transport_endpoint_valid(endpoint) || endpoint == owner->sysfs_endpoint) {
        return;
    }
    owner->sysfs_endpoint = endpoint;
    sysfs_owner_replay(owner);
}

static void sysfs_owner_on_class_event(void* user, const transport_msg_t* msg) {
    sysfs_owner_t* owner = (sysfs_owner_t*)user;
    if (msg->source != owner->proc_endpoint) {
        return;
    }
    if (msg->arg0 == SVC_CLASS_EVENT_ADD) {
        sysfs_owner_found(owner, (transport_endpoint_t)msg->arg2);
    } else if (msg->arg0 == SVC_CLASS_EVENT_REMOVE &&
               (transport_endpoint_t)msg->arg2 == owner->sysfs_endpoint) {
        sysfs_owner_reset(owner);
        owner->sysfs_endpoint = TRANSPORT_ENDPOINT_NONE;
    }
}

/* Acquire a buffer holding the class name, SYSFS_OWNER_CLASS_BYTES long, into
 * `slot`. Returns 0, or the acquire's or the write's code; nothing is held
 * then. */
static int32_t sysfs_owner_stage_class(sysfs_owner_t* owner, sysfs_owner_slot_t slot) {
    uint8_t name[SYSFS_OWNER_CLASS_BYTES];
    transport_xfer_t xfer;
    int32_t rc;
    memset(name, 0, sizeof(name));
    memcpy(name, k_sysfs_class, sizeof(k_sysfs_class));
    rc = transport_xfer_acquire(owner->loop, (uint32_t)sizeof(name), &xfer);
    if (rc != 0) {
        return rc;
    }
    rc = transport_xfer_write(&xfer, 0, name, (uint32_t)sizeof(name));
    if (rc != 0) {
        transport_xfer_release(owner->loop, xfer.id);
        return rc;
    }
    sysfs_owner_hold(owner, slot, &xfer);
    return 0;
}

/* Reject callbacks of the class subscription and lookup: the process manager
 * ended with one outstanding, so the class name staged for it is released and
 * the failure is reported with `status` (WASMOS_PEER_GONE). No sysfs is found
 * until the owner is initialized again. */
static void sysfs_owner_on_subscribe_gone(void* user, int32_t status) {
    sysfs_owner_t* owner = (sysfs_owner_t*)user;
    sysfs_owner_release(owner, SYSFS_OWNER_SUBSCRIBE);
    sysfs_owner_refused(owner, status, 0);
}
static void sysfs_owner_on_lookup_gone(void* user, int32_t status) {
    sysfs_owner_t* owner = (sysfs_owner_t*)user;
    sysfs_owner_release(owner, SYSFS_OWNER_LOOKUP);
    sysfs_owner_refused(owner, status, 0);
}

static void sysfs_owner_on_lookup(void* user, const transport_msg_t* msg) {
    sysfs_owner_t* owner = (sysfs_owner_t*)user;
    svc_class_entry_t entry;
    bool found = false;
    /* One sysfs serves the system: the first provider is the one. */
    if (msg->type == SVC_IPC_LOOKUP_CLASS_RESP && (int32_t)msg->arg0 > 0 &&
        sysfs_owner_holds(owner, SYSFS_OWNER_LOOKUP)) {
        const transport_xfer_t lookup = sysfs_owner_xfer(owner, SYSFS_OWNER_LOOKUP);
        found = transport_xfer_read(&lookup, 0, &entry, (uint32_t)sizeof(entry)) == 0;
    }
    sysfs_owner_release(owner, SYSFS_OWNER_LOOKUP);
    if (found) {
        sysfs_owner_found(owner, (transport_endpoint_t)entry.endpoint);
    }
}

static void sysfs_owner_on_subscribe(void* user, const transport_msg_t* msg) {
    sysfs_owner_t* owner = (sysfs_owner_t*)user;
    transport_request_t request = 0;
    sysfs_owner_release(owner, SYSFS_OWNER_SUBSCRIBE);
    if (msg->type != SVC_IPC_SUBSCRIBE_CLASS_RESP ||
        sysfs_owner_stage_class(owner, SYSFS_OWNER_LOOKUP) != 0) {
        return;
    }
    if (transport_intent_send(owner->loop,
                              owner->proc_endpoint,
                              owner->loop->receiver_endpoint,
                              SVC_IPC_LOOKUP_CLASS_REQ,
                              (transport_word_t)sysfs_owner_xfer(owner, SYSFS_OWNER_LOOKUP).id,
                              1,
                              0,
                              0,
                              sysfs_owner_on_lookup,
                              owner,
                              &request) != 0) {
        sysfs_owner_release(owner, SYSFS_OWNER_LOOKUP);
        return;
    }
    (void)transport_intent_on_reject(owner->loop, request, sysfs_owner_on_lookup_gone);
}

/* ---- serving sysfs ------------------------------------------------------ */

static void sysfs_owner_answer(sysfs_owner_t* owner, const transport_msg_t* msg, int32_t code,
                               uint32_t len) {
    (void)transport_reply(owner->loop,
                          msg->source,
                          code < 0 ? SYSFS_IPC_ERROR : SYSFS_IPC_RESP,
                          msg->request_id,
                          (transport_word_t)code,
                          code < 0 ? 0 : (transport_word_t)len);
}

/* Render the LEAF the request at offset 0 of the buffer sysfs lent READ|WRITE
 * (arg0) names into its answer region. Returns the length written, or a
 * negative packed code. Any buffer but the requesting sysfs's own READ|WRITE
 * lend is refused WASMOS_ERR_SYSFS_BAD_REQUEST without being read. The buffer
 * is open only for the call and closed on every path; nothing past its size
 * is read or written. */
static int32_t sysfs_owner_render(sysfs_owner_t* owner, const transport_msg_t* msg) {
    wasmos_sysfs_request_t req;
    char out[SYSFS_OWNER_RENDER_MAX];
    transport_lent_t lent;
    uint32_t size;
    uint32_t cap;
    int32_t len = WASMOS_ERR_SYSFS_BAD_REQUEST;
    if (transport_lent_open(owner->loop, (transport_buffer_t)msg->arg0, msg->source, true, &lent) !=
        0) {
        return WASMOS_ERR_SYSFS_BAD_REQUEST;
    }
    size = transport_lent_size(&lent);
    if (size >= sizeof(req) && transport_lent_read(&lent, 0, &req, (uint32_t)sizeof(req)) == 0 &&
        req.version == WASMOS_SYSFS_REQUEST_VERSION && req.out_offset <= size) {
        cap = req.out_cap < size - req.out_offset ? req.out_cap : size - req.out_offset;
        cap = cap < SYSFS_OWNER_RENDER_MAX ? cap : SYSFS_OWNER_RENDER_MAX;
        len = owner->on_render(owner->user, req.token, out, cap);
        if (len > 0 && ((uint32_t)len > cap ||
                        transport_lent_write(&lent, req.out_offset, out, (uint32_t)len) != 0)) {
            len = WASMOS_ERR_SYSFS_BAD_REQUEST;
        }
    }
    transport_lent_close(owner->loop, &lent);
    return len;
}

/* SYSFS_RENDER_REQ is rendered; SYSFS_LIST_REQ and SYSFS_LOOKUP_REQ are
 * refused, since this helper's owners register no LISTED_DIR. Requests from any
 * endpoint but the sysfs in use are ignored. */
static void sysfs_owner_on_request(void* user, const transport_msg_t* msg) {
    sysfs_owner_t* owner = (sysfs_owner_t*)user;
    int32_t len;
    if (!transport_endpoint_valid(owner->sysfs_endpoint) || msg->source != owner->sysfs_endpoint) {
        return;
    }
    len = msg->type == SYSFS_RENDER_REQ ? sysfs_owner_render(owner, msg)
                                        : WASMOS_ERR_SYSFS_BAD_REQUEST;
    sysfs_owner_answer(owner, msg, len < 0 ? len : 0, len < 0 ? 0u : (uint32_t)len);
}

/* ---- owners ------------------------------------------------------------- */

static int32_t sysfs_owner_init(sysfs_owner_t* owner, transport_loop_t* loop,
                                transport_endpoint_t proc_endpoint, sysfs_render_fn on_render,
                                sysfs_replay_fn on_replay, sysfs_refused_fn on_refused,
                                void* user) {
    static const transport_word_t ops[] = {SYSFS_RENDER_REQ, SYSFS_LIST_REQ, SYSFS_LOOKUP_REQ};
    transport_request_t request = 0;
    int32_t rc;
    if (!owner || !transport_ready(loop) || !transport_serve_ready(loop) || !on_render ||
        !on_replay || !transport_endpoint_valid(proc_endpoint)) {
        return WASMOS_ERR_LIBSYS_BAD_ARGS;
    }
    memset(owner, 0, sizeof(*owner));
    owner->loop = loop;
    owner->proc_endpoint = proc_endpoint;
    owner->sysfs_endpoint = TRANSPORT_ENDPOINT_NONE;
    owner->on_render = on_render;
    owner->on_replay = on_replay;
    owner->on_refused = on_refused;
    owner->user = user;
    sysfs_owner_drop(owner, SYSFS_OWNER_SUBSCRIBE);
    sysfs_owner_drop(owner, SYSFS_OWNER_LOOKUP);
    sysfs_owner_drop(owner, SYSFS_OWNER_QUEUE);
    sysfs_owner_drop(owner, SYSFS_OWNER_SENT);
    for (uint32_t i = 0; i < sizeof(ops) / sizeof(ops[0]); ++i) {
        rc = transport_event_register(loop, ops[i], sysfs_owner_on_request, owner);
        if (rc != 0) {
            return rc;
        }
    }
    rc = transport_event_register(loop, SVC_IPC_CLASS_EVENT, sysfs_owner_on_class_event, owner);
    if (rc != 0) {
        return rc;
    }
    /* Subscribe first, enumerate second (on the subscription's answer). */
    rc = sysfs_owner_stage_class(owner, SYSFS_OWNER_SUBSCRIBE);
    if (rc != 0) {
        return rc;
    }
    rc = transport_intent_send(loop,
                               proc_endpoint,
                               loop->receiver_endpoint,
                               SVC_IPC_SUBSCRIBE_CLASS_REQ,
                               (transport_word_t)loop->receiver_endpoint,
                               (transport_word_t)sysfs_owner_xfer(owner, SYSFS_OWNER_SUBSCRIBE).id,
                               0,
                               0,
                               sysfs_owner_on_subscribe,
                               owner,
                               &request);
    if (rc != 0) {
        sysfs_owner_release(owner, SYSFS_OWNER_SUBSCRIBE);
        return rc;
    }
    (void)transport_intent_on_reject(loop, request, sysfs_owner_on_subscribe_gone);
    return 0;
}

static int32_t sysfs_owner_add(sysfs_owner_t* owner, uint64_t parent_token, uint64_t token,
                               uint8_t kind, const char* name, const char* target) {
    wasmos_sysfs_entry_t e;
    const size_t name_len = name ? strlen(name) : 0u;
    const size_t target_len = target ? strlen(target) : 0u;
    if (!owner || !owner->loop || token == 0u || name_len == 0u || name_len > 0xFFFFu ||
        target_len > 0xFFFFu || (kind == SYSFS_NODE_LINK) != (target_len != 0u)) {
        return WASMOS_ERR_LIBSYS_BAD_ARGS;
    }
    if (!transport_endpoint_valid(owner->sysfs_endpoint)) {
        return 0;
    }
    memset(&e, 0, sizeof(e));
    e.parent_token = parent_token;
    e.token = token;
    e.kind = kind;
    e.name_len = (uint16_t)name_len;
    e.target_len = (uint16_t)target_len;
    return sysfs_owner_queue_put(owner,
                                 SYSFS_OWNER_OP_REGISTER,
                                 &e,
                                 (uint32_t)sizeof(e),
                                 name,
                                 (uint32_t)name_len,
                                 target,
                                 (uint32_t)target_len);
}

static int32_t sysfs_owner_unregister(sysfs_owner_t* owner, uint64_t token) {
    if (!owner || !owner->loop || token == 0u) {
        return WASMOS_ERR_LIBSYS_BAD_ARGS;
    }
    if (!transport_endpoint_valid(owner->sysfs_endpoint)) {
        return 0;
    }
    return sysfs_owner_queue_put(
        owner, SYSFS_OWNER_OP_UNREGISTER, &token, (uint32_t)sizeof(token), 0, 0u, 0, 0u);
}

/* ---- streams (WASM) ----------------------------------------------------- */

#if defined(WASMOS_COROUTINES_RUNTIME_WASM)
/* SYSFS_STREAM_*_REQ: the wasmos_sysfs_stream_request_t at offset 0 of the
 * buffer sysfs lent READ (arg0), handed to the owner as a
 * wasmos_sys_sysfs_stream_t (40-sysfs.md, "Owner Streams"). Any buffer but the
 * requesting sysfs's own READ lend is refused WASMOS_ERR_SYSFS_BAD_REQUEST
 * without being read. Requests from any endpoint but the sysfs in use are
 * ignored. */
static void sysfs_owner_on_stream(void* user, const transport_msg_t* msg) {
    sysfs_owner_t* owner = (sysfs_owner_t*)user;
    wasmos_sysfs_stream_request_t req;
    wasmos_sys_sysfs_stream_t out;
    transport_lent_t lent;
    int32_t rc = WASMOS_ERR_SYSFS_BAD_REQUEST;
    if (!transport_endpoint_valid(owner->sysfs_endpoint) || msg->source != owner->sysfs_endpoint) {
        return;
    }
    if (owner->on_stream &&
        transport_lent_open(owner->loop, msg->arg0, msg->source, false, &lent) == 0) {
        rc = transport_lent_read(&lent, 0, &req, (uint32_t)sizeof(req));
        transport_lent_close(owner->loop, &lent);
    }
    if (rc != 0 || req.version != WASMOS_SYSFS_STREAM_REQUEST_VERSION) {
        sysfs_owner_answer(owner, msg, WASMOS_ERR_SYSFS_BAD_REQUEST, 0);
        return;
    }
    out.type = msg->type;
    out.source = msg->source;
    out.request_id = msg->request_id;
    out.token = req.token;
    out.stream = req.stream;
    out.opener_context = req.opener_context;
    out.flags = req.flags;
    out.data_buffer = req.data_buffer;
    out.len = req.len;
    owner->on_stream(owner->user, &out);
}

int32_t wasmos_sys_sysfs_owner_serve_streams(wasmos_sys_sysfs_owner_t* owner,
                                             wasmos_sys_sysfs_stream_fn on_stream) {
    static const int32_t ops[] = {SYSFS_STREAM_OPEN_REQ,
                                  SYSFS_STREAM_READ_REQ,
                                  SYSFS_STREAM_WRITE_REQ,
                                  SYSFS_STREAM_CLOSE_REQ};
    if (!owner || !owner->loop || !on_stream) {
        return WASMOS_ERR_LIBSYS_BAD_ARGS;
    }
    owner->on_stream = on_stream;
    for (uint32_t i = 0; i < sizeof(ops) / sizeof(ops[0]); ++i) {
        int32_t rc = transport_event_register(owner->loop, ops[i], sysfs_owner_on_stream, owner);
        if (rc != 0) {
            /* Handlers already installed find no callback and answer
             * WASMOS_ERR_SYSFS_BAD_REQUEST. */
            owner->on_stream = 0;
            return rc;
        }
    }
    return 0;
}

int32_t wasmos_sys_sysfs_stream_answer(const wasmos_sys_sysfs_owner_t* owner,
                                       const wasmos_sys_sysfs_stream_t* req, int32_t code,
                                       uint32_t len) {
    if (!owner || !owner->loop || !req) {
        return WASMOS_ERR_LIBSYS_BAD_ARGS;
    }
    return transport_reply(owner->loop,
                           req->source,
                           code < 0 ? SYSFS_IPC_ERROR : SYSFS_IPC_RESP,
                           req->request_id,
                           code,
                           code < 0 ? 0 : (int32_t)len);
}
#endif

/* ---- entry points ------------------------------------------------------- */

#if defined(WASMOS_COROUTINES_RUNTIME_WASM)
int32_t wasmos_sys_sysfs_owner_init(wasmos_sys_sysfs_owner_t* owner, wasmos_sys_event_loop_t* loop,
                                    int32_t proc_endpoint, wasmos_sys_sysfs_render_fn on_render,
                                    wasmos_sys_sysfs_replay_fn on_replay,
                                    wasmos_sys_sysfs_refused_fn on_refused, void* user) {
    return sysfs_owner_init(owner, loop, proc_endpoint, on_render, on_replay, on_refused, user);
}

int32_t wasmos_sys_sysfs_owner_add(wasmos_sys_sysfs_owner_t* owner, uint64_t parent_token,
                                   uint64_t token, uint8_t kind, const char* name,
                                   const char* target) {
    return sysfs_owner_add(owner, parent_token, token, kind, name, target);
}

int32_t wasmos_sys_sysfs_owner_unregister(wasmos_sys_sysfs_owner_t* owner, uint64_t token) {
    return sysfs_owner_unregister(owner, token);
}

void wasmos_sys_sysfs_owner_flush(wasmos_sys_sysfs_owner_t* owner) {
    sysfs_owner_flush(owner);
}
#else
int32_t wasmos_sys_native_sysfs_owner_init(wasmos_sys_native_sysfs_owner_t* owner,
                                           wasmos_sys_native_event_loop_t* loop,
                                           uint32_t proc_endpoint,
                                           wasmos_sys_native_sysfs_render_fn on_render,
                                           wasmos_sys_native_sysfs_replay_fn on_replay,
                                           wasmos_sys_native_sysfs_refused_fn on_refused,
                                           void* user) {
    return sysfs_owner_init(owner, loop, proc_endpoint, on_render, on_replay, on_refused, user);
}

int32_t wasmos_sys_native_sysfs_owner_add(wasmos_sys_native_sysfs_owner_t* owner,
                                          uint64_t parent_token, uint64_t token, uint8_t kind,
                                          const char* name, const char* target) {
    return sysfs_owner_add(owner, parent_token, token, kind, name, target);
}

int32_t wasmos_sys_native_sysfs_owner_unregister(wasmos_sys_native_sysfs_owner_t* owner,
                                                 uint64_t token) {
    return sysfs_owner_unregister(owner, token);
}

void wasmos_sys_native_sysfs_owner_flush(wasmos_sys_native_sysfs_owner_t* owner) {
    sysfs_owner_flush(owner);
}
#endif
