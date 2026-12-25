/* sysfs_owner_native.c - the owner side of the sysfs protocol over a native
 * event loop. Contract in wasmos/libsys_native.h ("sysfs owners"), which is the
 * WASM helper's (wasmos/libsys.h, sysfs_owner_wasm.c) for LEAF renders;
 * protocol in docs/architecture/40-sysfs.md ("Registration", "Rendering",
 * "Lifetimes"). Transfer buffers are reached through mappings: the owner's
 * own through the pointer xfer_buffer_acquire returns, a render buffer sysfs
 * lent through xfer_buffer_map_borrowed (docs/architecture/12-dma-transfers.md,
 * "CPU windows"). */
#include "wasmos/libsys_native.h"

/* A queued request: this header, then `len` payload bytes. REGISTER's payload
 * is one wasmos_sysfs_entry_t with its name and target; UNREGISTER's is the
 * 64-bit token. Records are packed with no padding, so every field is copied
 * out rather than addressed in place. */
#define NATIVE_SYSFS_OP_REGISTER 1u
#define NATIVE_SYSFS_OP_UNREGISTER 2u
typedef struct {
    uint32_t op;
    uint32_t len;
} native_sysfs_op_t;

/* The first queue's size; it doubles as it fills, up to
 * WASMOS_SYS_NATIVE_SYSFS_BUFFER_MAX. */
#define NATIVE_SYSFS_QUEUE_INITIAL 1024u

/* The class name as the registry reads it -- NUL-padded, WASMOS_SVC_CLASS_MAX
 * bytes -- in a buffer large enough for the one entry a lookup writes back. */
#define NATIVE_SYSFS_CLASS_BYTES                                                                   \
    (WASMOS_SVC_CLASS_MAX > sizeof(svc_class_entry_t) ? WASMOS_SVC_CLASS_MAX                       \
                                                      : (uint32_t)sizeof(svc_class_entry_t))

static const char k_sysfs_class[] = "sysfs";

static void native_sysfs_zero(void* p, uint32_t len) {
    uint8_t* b = (uint8_t*)p;
    for (uint32_t i = 0; i < len; ++i) {
        b[i] = 0;
    }
}

static uint32_t native_sysfs_strlen(const char* s) {
    uint32_t n = 0;
    if (!s) {
        return 0;
    }
    while (s[n] != '\0') {
        n++;
    }
    return n;
}

static wasmos_driver_api_t* native_sysfs_api(const wasmos_sys_native_sysfs_owner_t* owner) {
    return owner->loop->api;
}

static void native_sysfs_release(const wasmos_sys_native_sysfs_owner_t* owner, uint8_t* held,
                                 uint32_t buffer_id) {
    if (*held) {
        (void)native_sysfs_api(owner)->xfer_buffer_release(buffer_id);
        *held = 0;
    }
}

static void native_sysfs_refused(const wasmos_sys_native_sysfs_owner_t* owner, int32_t status,
                                 int32_t index) {
    if (owner->on_refused) {
        owner->on_refused(owner->user, status, index);
    }
}

static void native_sysfs_drop_queue(wasmos_sys_native_sysfs_owner_t* owner) {
    native_sysfs_release(owner, &owner->has_queue, owner->queue_bid);
    owner->queue = 0;
    owner->queue_cap = 0;
    owner->queue_len = 0;
    owner->queue_head = 0;
}

/* Drop the queue and the request in flight: the sysfs they were meant for is
 * gone or replaced. The in-flight intent is cancelled, so a late answer from
 * the old sysfs matches nothing. */
static void native_sysfs_reset(wasmos_sys_native_sysfs_owner_t* owner) {
    if (owner->in_flight) {
        wasmos_sys_native_intent_cancel(owner->loop, owner->sent_request);
        owner->in_flight = 0;
        owner->sent_request = 0;
    }
    native_sysfs_release(owner, &owner->has_sent, owner->sent_bid);
    native_sysfs_drop_queue(owner);
}

/* Make room for `need` more bytes at the queue's end, moving the unsent part
 * to the front of a larger buffer when it does not fit. Returns 0;
 * WASMOS_NOMEM when the queue would outgrow WASMOS_SYS_NATIVE_SYSFS_BUFFER_MAX
 * or no buffer could be had. */
static int32_t native_sysfs_queue_reserve(wasmos_sys_native_sysfs_owner_t* owner, uint32_t need) {
    const uint32_t limit = WASMOS_SYS_NATIVE_SYSFS_BUFFER_MAX;
    uint32_t pending = owner->queue_len - owner->queue_head;
    uint32_t cap;
    uint32_t bid = 0;
    uint8_t* mem;
    if (owner->has_queue && need <= owner->queue_cap - owner->queue_len) {
        return 0;
    }
    if (need > limit || pending > limit - need) {
        return WASMOS_NOMEM;
    }
    cap = owner->queue_cap ? owner->queue_cap : NATIVE_SYSFS_QUEUE_INITIAL;
    while (cap < pending + need) {
        cap = cap > limit / 2u ? limit : cap * 2u;
    }
    mem = (uint8_t*)native_sysfs_api(owner)->xfer_buffer_acquire(ND_BUFFER_KIND_XFER, cap, &bid);
    if (!mem) {
        return WASMOS_NOMEM;
    }
    if (pending > 0u) {
        wasmos_sys_byte_copy_native(mem, owner->queue + owner->queue_head, pending);
    }
    native_sysfs_release(owner, &owner->has_queue, owner->queue_bid);
    owner->queue = mem;
    owner->queue_bid = bid;
    owner->has_queue = 1;
    owner->queue_cap = cap;
    owner->queue_len = pending;
    owner->queue_head = 0;
    return 0;
}

/* Append one request: the record header, `head`, then `a` and `b`. Returns 0,
 * or native_sysfs_queue_reserve's code. */
static int32_t native_sysfs_queue_put(wasmos_sys_native_sysfs_owner_t* owner, uint32_t op,
                                      const void* head, uint32_t head_len, const char* a,
                                      uint32_t a_len, const char* b, uint32_t b_len) {
    native_sysfs_op_t rec = {op, head_len + a_len + b_len};
    int32_t rc = native_sysfs_queue_reserve(owner, (uint32_t)sizeof(rec) + rec.len);
    uint8_t* at;
    if (rc != 0) {
        return rc;
    }
    at = owner->queue + owner->queue_len;
    wasmos_sys_byte_copy_native(at, (const uint8_t*)&rec, (uint32_t)sizeof(rec));
    at += sizeof(rec);
    wasmos_sys_byte_copy_native(at, (const uint8_t*)head, head_len);
    at += head_len;
    wasmos_sys_byte_copy_native(at, (const uint8_t*)a, a_len);
    at += a_len;
    wasmos_sys_byte_copy_native(at, (const uint8_t*)b, b_len);
    owner->queue_len += (uint32_t)sizeof(rec) + rec.len;
    return 0;
}

static native_sysfs_op_t native_sysfs_record(const wasmos_sys_native_sysfs_owner_t* owner,
                                             uint32_t pos) {
    native_sysfs_op_t rec;
    wasmos_sys_byte_copy_native((uint8_t*)&rec, owner->queue + pos, (uint32_t)sizeof(rec));
    return rec;
}

/* The entry header of the REGISTER record at `pos`. */
static wasmos_sysfs_entry_t native_sysfs_entry(const wasmos_sys_native_sysfs_owner_t* owner,
                                               uint32_t pos) {
    wasmos_sysfs_entry_t e;
    wasmos_sys_byte_copy_native(
        (uint8_t*)&e, owner->queue + pos + sizeof(native_sysfs_op_t), (uint32_t)sizeof(e));
    return e;
}

static void native_sysfs_on_answer(void* user, const nd_ipc_message_t* msg);
static void native_sysfs_on_sysfs_gone(void* user, int32_t status);

/* Record the intent just sent as the request in flight and give it the reject
 * callback for the sysfs's end. */
static void native_sysfs_mark_sent(wasmos_sys_native_sysfs_owner_t* owner, uint32_t request_id) {
    owner->sent_request = request_id;
    owner->in_flight = 1;
    (void)wasmos_sys_native_intent_on_reject(owner->loop, request_id, native_sysfs_on_sysfs_gone);
}

/* Send the UNREGISTER at queue offset `at`. Returns 0, or the send's status. */
static int32_t native_sysfs_send_unregister(wasmos_sys_native_sysfs_owner_t* owner, uint32_t at) {
    uint64_t token = 0;
    uint32_t request_id = 0;
    int32_t rc;
    wasmos_sys_byte_copy_native(
        (uint8_t*)&token, owner->queue + at + sizeof(native_sysfs_op_t), (uint32_t)sizeof(token));
    rc = wasmos_sys_native_intent_send(owner->loop,
                                       owner->sysfs_endpoint,
                                       owner->loop->receiver_endpoint,
                                       SYSFS_UNREGISTER_REQ,
                                       (uint32_t)token,
                                       (uint32_t)(token >> 32),
                                       0u,
                                       0u,
                                       native_sysfs_on_answer,
                                       owner,
                                       &request_id);
    if (rc != 0) {
        return rc;
    }
    native_sysfs_mark_sent(owner, request_id);
    return 0;
}

/* Whether a REGISTER record in [from, to) names `token` as its own. */
static int native_sysfs_batch_holds(const wasmos_sys_native_sysfs_owner_t* owner, uint32_t from,
                                    uint32_t to, uint64_t token) {
    for (uint32_t pos = from; pos < to;) {
        native_sysfs_op_t rec = native_sysfs_record(owner, pos);
        if (native_sysfs_entry(owner, pos).token == token) {
            return 1;
        }
        pos += (uint32_t)sizeof(rec) + rec.len;
    }
    return 0;
}

/* The end of the batch at `at`: one subtree. It is the REGISTER record at
 * `at` and every record after it whose parent is a node of the batch, as far
 * as one descriptor of WASMOS_SYS_NATIVE_SYSFS_BUFFER_MAX bytes holds; the
 * first record attached anywhere else starts the next batch. sysfs applies a
 * request whole or not at all, so a refusal then costs one subtree -- a record
 * and its attributes -- and not every sibling queued beside it. *size and
 * *count describe the descriptor. */
static uint32_t native_sysfs_batch_end(const wasmos_sys_native_sysfs_owner_t* owner, uint32_t at,
                                       uint32_t* size, uint32_t* count) {
    const uint32_t limit = WASMOS_SYS_NATIVE_SYSFS_BUFFER_MAX;
    uint32_t end = at;
    *size = (uint32_t)sizeof(wasmos_sysfs_register_header_t);
    *count = 0;
    while (end < owner->queue_len) {
        native_sysfs_op_t rec = native_sysfs_record(owner, end);
        if (rec.op != NATIVE_SYSFS_OP_REGISTER ||
            (*count > 0u && (rec.len > limit - *size ||
                             !native_sysfs_batch_holds(
                                 owner, at, end, native_sysfs_entry(owner, end).parent_token)))) {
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
static int32_t native_sysfs_send_register(wasmos_sys_native_sysfs_owner_t* owner, uint32_t at,
                                          uint32_t end, uint32_t size, uint32_t count) {
    wasmos_driver_api_t* api = native_sysfs_api(owner);
    wasmos_sysfs_register_header_t head = {WASMOS_SYSFS_REGISTER_VERSION, count};
    uint32_t bid = 0;
    uint32_t request_id = 0;
    uint8_t held;
    uint8_t* desc;
    uint32_t out;
    int32_t rc;
    if (size > WASMOS_SYS_NATIVE_SYSFS_BUFFER_MAX) {
        return WASMOS_ERR_SYSFS_BAD_REQUEST;
    }
    desc = (uint8_t*)api->xfer_buffer_acquire(ND_BUFFER_KIND_XFER, size, &bid);
    if (!desc) {
        return WASMOS_NOMEM;
    }
    held = 1;
    wasmos_sys_byte_copy_native(desc, (const uint8_t*)&head, (uint32_t)sizeof(head));
    out = (uint32_t)sizeof(head);
    for (uint32_t pos = at; pos < end;) {
        native_sysfs_op_t rec = native_sysfs_record(owner, pos);
        wasmos_sys_byte_copy_native(desc + out, owner->queue + pos + sizeof(rec), rec.len);
        out += rec.len;
        pos += (uint32_t)sizeof(rec) + rec.len;
    }
    rc = api->xfer_buffer_borrow(owner->sysfs_endpoint, bid, ND_BUFFER_BORROW_READ);
    if (rc <= 0) {
        native_sysfs_release(owner, &held, bid);
        return rc < 0 ? rc : WASMOS_ERR_SYSFS_BAD_REQUEST;
    }
    rc = wasmos_sys_native_intent_send(owner->loop,
                                       owner->sysfs_endpoint,
                                       owner->loop->receiver_endpoint,
                                       SYSFS_REGISTER_REQ,
                                       bid,
                                       0u,
                                       size,
                                       0u,
                                       native_sysfs_on_answer,
                                       owner,
                                       &request_id);
    if (rc != 0) {
        native_sysfs_release(owner, &held, bid);
        return rc;
    }
    owner->sent_bid = bid;
    owner->has_sent = 1;
    native_sysfs_mark_sent(owner, request_id);
    return 0;
}

void wasmos_sys_native_sysfs_owner_flush(wasmos_sys_native_sysfs_owner_t* owner) {
    if (!owner || !owner->loop || owner->in_flight ||
        owner->sysfs_endpoint == WASMOS_SYS_NATIVE_ENDPOINT_NONE || !owner->has_queue) {
        return;
    }
    while (owner->has_queue && owner->queue_head < owner->queue_len && !owner->in_flight) {
        uint32_t at = owner->queue_head;
        native_sysfs_op_t rec = native_sysfs_record(owner, at);
        if (rec.op == NATIVE_SYSFS_OP_UNREGISTER) {
            owner->queue_head = at + (uint32_t)sizeof(rec) + rec.len;
            if (native_sysfs_send_unregister(owner, at) != 0) {
                native_sysfs_refused(owner, WASMOS_ERR_SYSFS_BAD_REQUEST, 0);
            }
            continue;
        }
        uint32_t size = 0;
        uint32_t count = 0;
        uint32_t end = native_sysfs_batch_end(owner, at, &size, &count);
        if (count == 0u) {
            /* A record of no known kind: skip it. */
            end = at + (uint32_t)sizeof(rec) + rec.len;
        }
        owner->queue_head = end;
        /* A batch that cannot be sent -- no buffer to be had, a lend or a send
         * refused -- is dropped whole and reported, so the queue behind it
         * moves. */
        if (count == 0u || native_sysfs_send_register(owner, at, end, size, count) != 0) {
            native_sysfs_refused(owner, WASMOS_ERR_SYSFS_BAD_REQUEST, 0);
        }
    }
    if (owner->has_queue && owner->queue_head >= owner->queue_len) {
        native_sysfs_drop_queue(owner);
    }
}

/* State the tree again to the sysfs in use: what was queued or in flight is
 * dropped, and the owner adds everything from its own tables. */
static void native_sysfs_replay(wasmos_sys_native_sysfs_owner_t* owner) {
    native_sysfs_reset(owner);
    owner->on_replay(owner->user, owner);
    wasmos_sys_native_sysfs_owner_flush(owner);
}

/* SYSFS_IPC_RESP / SYSFS_IPC_ERROR for the request in flight. WASMOS_TIMEOUT
 * means sysfs could not settle the owner's entitlement in time (40-sysfs.md,
 * "Entitlement") and refused the request for that alone: the whole tree is
 * stated again, since what came after it may name what it would have
 * registered. */
static void native_sysfs_on_answer(void* user, const nd_ipc_message_t* msg) {
    wasmos_sys_native_sysfs_owner_t* owner = (wasmos_sys_native_sysfs_owner_t*)user;
    owner->in_flight = 0;
    owner->sent_request = 0;
    native_sysfs_release(owner, &owner->has_sent, owner->sent_bid);
    if (msg->type != SYSFS_IPC_RESP) {
        int32_t status = (int32_t)msg->arg0 < 0 ? (int32_t)msg->arg0 : WASMOS_ERR_SYSFS_BAD_REQUEST;
        native_sysfs_refused(owner, status, (int32_t)msg->arg1);
        if (status == WASMOS_TIMEOUT) {
            native_sysfs_replay(owner);
            return;
        }
    }
    wasmos_sys_native_sysfs_owner_flush(owner);
}

/* Reject callback of the REGISTER or UNREGISTER in flight: the sysfs it went
 * to has ended (WASMOS_IPC_HANGUP), so its answer cannot come. What was lent
 * to it and the queue are released, as for SVC_CLASS_EVENT_REMOVE, adds are
 * dropped until a sysfs appears again, and the request is reported refused
 * with `status` (WASMOS_PEER_GONE). */
static void native_sysfs_on_sysfs_gone(void* user, int32_t status) {
    wasmos_sys_native_sysfs_owner_t* owner = (wasmos_sys_native_sysfs_owner_t*)user;
    owner->in_flight = 0;
    owner->sent_request = 0;
    native_sysfs_reset(owner);
    owner->sysfs_endpoint = WASMOS_SYS_NATIVE_ENDPOINT_NONE;
    native_sysfs_refused(owner, status, 0);
}

/* A sysfs at `endpoint` is now the one registrations go to: everything queued
 * for an earlier one is dropped and the owner states its tree again. */
static void native_sysfs_found(wasmos_sys_native_sysfs_owner_t* owner, uint32_t endpoint) {
    if (endpoint == WASMOS_SYS_NATIVE_ENDPOINT_NONE || endpoint == owner->sysfs_endpoint) {
        return;
    }
    owner->sysfs_endpoint = endpoint;
    native_sysfs_replay(owner);
}

static void native_sysfs_on_class_event(void* user, const nd_ipc_message_t* msg) {
    wasmos_sys_native_sysfs_owner_t* owner = (wasmos_sys_native_sysfs_owner_t*)user;
    if (msg->source != owner->proc_endpoint) {
        return;
    }
    if (msg->arg0 == SVC_CLASS_EVENT_ADD) {
        native_sysfs_found(owner, msg->arg2);
    } else if (msg->arg0 == SVC_CLASS_EVENT_REMOVE && msg->arg2 == owner->sysfs_endpoint) {
        native_sysfs_reset(owner);
        owner->sysfs_endpoint = WASMOS_SYS_NATIVE_ENDPOINT_NONE;
    }
}

/* A buffer holding the class name, NATIVE_SYSFS_CLASS_BYTES long. The
 * process manager is the kernel and reads it without a grant. Returns its
 * mapping, or NULL when none could be had. */
static uint8_t* native_sysfs_stage_class(const wasmos_sys_native_sysfs_owner_t* owner,
                                         uint32_t* out_bid) {
    uint8_t* buf = (uint8_t*)native_sysfs_api(owner)->xfer_buffer_acquire(
        ND_BUFFER_KIND_XFER, NATIVE_SYSFS_CLASS_BYTES, out_bid);
    if (buf) {
        native_sysfs_zero(buf, NATIVE_SYSFS_CLASS_BYTES);
        wasmos_sys_byte_copy_native(
            buf, (const uint8_t*)k_sysfs_class, (uint32_t)sizeof(k_sysfs_class));
    }
    return buf;
}

/* Reject callbacks of the class subscription and lookup: the process manager
 * ended with one outstanding, so the class name staged for it is released and
 * the failure is reported with `status` (WASMOS_PEER_GONE). No sysfs is found
 * until the owner is initialized again. */
static void native_sysfs_on_subscribe_gone(void* user, int32_t status) {
    wasmos_sys_native_sysfs_owner_t* owner = (wasmos_sys_native_sysfs_owner_t*)user;
    native_sysfs_release(owner, &owner->has_subscribe, owner->subscribe_bid);
    native_sysfs_refused(owner, status, 0);
}
static void native_sysfs_on_lookup_gone(void* user, int32_t status) {
    wasmos_sys_native_sysfs_owner_t* owner = (wasmos_sys_native_sysfs_owner_t*)user;
    native_sysfs_release(owner, &owner->has_lookup, owner->lookup_bid);
    owner->lookup_buf = 0;
    native_sysfs_refused(owner, status, 0);
}

static void native_sysfs_on_lookup(void* user, const nd_ipc_message_t* msg) {
    wasmos_sys_native_sysfs_owner_t* owner = (wasmos_sys_native_sysfs_owner_t*)user;
    svc_class_entry_t entry;
    int found = 0;
    /* One sysfs serves the system: the first provider is the one. */
    if (msg->type == SVC_IPC_LOOKUP_CLASS_RESP && (int32_t)msg->arg0 > 0 && owner->lookup_buf) {
        wasmos_sys_byte_copy_native((uint8_t*)&entry, owner->lookup_buf, (uint32_t)sizeof(entry));
        found = 1;
    }
    native_sysfs_release(owner, &owner->has_lookup, owner->lookup_bid);
    owner->lookup_buf = 0;
    if (found) {
        native_sysfs_found(owner, entry.endpoint);
    }
}

static void native_sysfs_on_subscribe(void* user, const nd_ipc_message_t* msg) {
    wasmos_sys_native_sysfs_owner_t* owner = (wasmos_sys_native_sysfs_owner_t*)user;
    uint32_t request_id = 0;
    native_sysfs_release(owner, &owner->has_subscribe, owner->subscribe_bid);
    if (msg->type != SVC_IPC_SUBSCRIBE_CLASS_RESP) {
        return;
    }
    owner->lookup_buf = native_sysfs_stage_class(owner, &owner->lookup_bid);
    if (!owner->lookup_buf) {
        return;
    }
    owner->has_lookup = 1;
    if (wasmos_sys_native_intent_send(owner->loop,
                                      owner->proc_endpoint,
                                      owner->loop->receiver_endpoint,
                                      SVC_IPC_LOOKUP_CLASS_REQ,
                                      owner->lookup_bid,
                                      1u,
                                      0u,
                                      0u,
                                      native_sysfs_on_lookup,
                                      owner,
                                      &request_id) != 0) {
        native_sysfs_release(owner, &owner->has_lookup, owner->lookup_bid);
        owner->lookup_buf = 0;
        return;
    }
    (void)wasmos_sys_native_intent_on_reject(owner->loop, request_id, native_sysfs_on_lookup_gone);
}

static void native_sysfs_answer(const wasmos_sys_native_sysfs_owner_t* owner,
                                const nd_ipc_message_t* msg, int32_t code, uint32_t len) {
    wasmos_driver_api_t* api = native_sysfs_api(owner);
    nd_ipc_message_t reply;
    reply.type = code < 0 ? SYSFS_IPC_ERROR : SYSFS_IPC_RESP;
    reply.source = owner->loop->receiver_endpoint;
    reply.destination = msg->source;
    reply.request_id = msg->request_id;
    reply.arg0 = (uint32_t)code;
    reply.arg1 = code < 0 ? 0u : len;
    reply.arg2 = 0;
    reply.arg3 = 0;
    (void)api->ipc_send(api->sched_current_pid(), msg->source, &reply);
}

/* Render the LEAF the request at offset 0 of the buffer sysfs lent READ|WRITE
 * (arg0) names into its answer region. Returns the length written, or a
 * negative packed code. The buffer is mapped only for the call and unmapped
 * on every path; nothing past the size of the mapping is read or written. */
static int32_t native_sysfs_render(const wasmos_sys_native_sysfs_owner_t* owner,
                                   const nd_ipc_message_t* msg) {
    wasmos_driver_api_t* api = native_sysfs_api(owner);
    wasmos_sysfs_request_t req;
    char out[WASMOS_SYS_NATIVE_SYSFS_RENDER_MAX];
    uint8_t* mem;
    uint32_t mapped;
    uint32_t cap;
    int32_t borrow;
    int32_t len;
    if (!api->xfer_buffer_lent_borrow || !api->xfer_buffer_map_borrowed ||
        !api->xfer_buffer_unmap_borrowed || !api->xfer_buffer_borrowed_size) {
        return WASMOS_ERR_SYSFS_BAD_REQUEST;
    }
    /* Only a buffer the requesting sysfs itself lent, with both rights. */
    borrow = api->xfer_buffer_lent_borrow(
        msg->arg0, msg->source, ND_BUFFER_BORROW_READ | ND_BUFFER_BORROW_WRITE);
    if (borrow <= 0) {
        return WASMOS_ERR_SYSFS_BAD_REQUEST;
    }
    mem = (uint8_t*)api->xfer_buffer_map_borrowed(ND_BUFFER_KIND_XFER, msg->arg0, (uint32_t)borrow);
    if (!mem) {
        return WASMOS_ERR_SYSFS_BAD_REQUEST;
    }
    mapped = api->xfer_buffer_borrowed_size((uint32_t)borrow);
    len = WASMOS_ERR_SYSFS_BAD_REQUEST;
    if (mapped >= sizeof(req)) {
        wasmos_sys_byte_copy_native((uint8_t*)&req, mem, (uint32_t)sizeof(req));
        if (req.version == WASMOS_SYSFS_REQUEST_VERSION && req.out_offset <= mapped) {
            cap = req.out_cap < mapped - req.out_offset ? req.out_cap : mapped - req.out_offset;
            cap =
                cap < WASMOS_SYS_NATIVE_SYSFS_RENDER_MAX ? cap : WASMOS_SYS_NATIVE_SYSFS_RENDER_MAX;
            len = owner->on_render(owner->user, req.token, out, cap);
            if (len > 0 && (uint32_t)len <= cap) {
                wasmos_sys_byte_copy_native(
                    mem + req.out_offset, (const uint8_t*)out, (uint32_t)len);
            } else if (len > 0) {
                len = WASMOS_ERR_SYSFS_BAD_REQUEST;
            }
        }
    }
    (void)api->xfer_buffer_unmap_borrowed((uint32_t)borrow);
    return len;
}

/* SYSFS_RENDER_REQ is rendered; SYSFS_LIST_REQ and SYSFS_LOOKUP_REQ are
 * refused, since this helper's owners register no LISTED_DIR. Requests from any
 * endpoint but the sysfs in use are ignored. */
static void native_sysfs_on_request(void* user, const nd_ipc_message_t* msg) {
    wasmos_sys_native_sysfs_owner_t* owner = (wasmos_sys_native_sysfs_owner_t*)user;
    int32_t len;
    if (owner->sysfs_endpoint == WASMOS_SYS_NATIVE_ENDPOINT_NONE ||
        msg->source != owner->sysfs_endpoint) {
        return;
    }
    len = msg->type == SYSFS_RENDER_REQ ? native_sysfs_render(owner, msg)
                                        : WASMOS_ERR_SYSFS_BAD_REQUEST;
    native_sysfs_answer(owner, msg, len < 0 ? len : 0, len < 0 ? 0u : (uint32_t)len);
}

int32_t wasmos_sys_native_sysfs_owner_init(wasmos_sys_native_sysfs_owner_t* owner,
                                           wasmos_sys_native_event_loop_t* loop,
                                           uint32_t proc_endpoint,
                                           wasmos_sys_native_sysfs_render_fn on_render,
                                           wasmos_sys_native_sysfs_replay_fn on_replay,
                                           wasmos_sys_native_sysfs_refused_fn on_refused,
                                           void* user) {
    uint32_t request_id = 0;
    int32_t rc;
    if (!owner || !loop || !loop->api || !loop->api->xfer_buffer_acquire ||
        !loop->api->xfer_buffer_release || !loop->api->xfer_buffer_borrow || !loop->api->ipc_send ||
        !loop->api->sched_current_pid || !loop->api->xfer_buffer_lent_borrow ||
        !loop->api->xfer_buffer_map_borrowed || !loop->api->xfer_buffer_unmap_borrowed ||
        !loop->api->xfer_buffer_borrowed_size || !on_render || !on_replay ||
        proc_endpoint == WASMOS_SYS_NATIVE_ENDPOINT_NONE) {
        return WASMOS_ERR_LIBSYS_BAD_ARGS;
    }
    native_sysfs_zero(owner, (uint32_t)sizeof(*owner));
    owner->loop = loop;
    owner->proc_endpoint = proc_endpoint;
    owner->sysfs_endpoint = WASMOS_SYS_NATIVE_ENDPOINT_NONE;
    owner->on_render = on_render;
    owner->on_replay = on_replay;
    owner->on_refused = on_refused;
    owner->user = user;
    rc = wasmos_sys_native_event_register(loop, SYSFS_RENDER_REQ, native_sysfs_on_request, owner);
    if (rc == 0) {
        rc = wasmos_sys_native_event_register(loop, SYSFS_LIST_REQ, native_sysfs_on_request, owner);
    }
    if (rc == 0) {
        rc = wasmos_sys_native_event_register(
            loop, SYSFS_LOOKUP_REQ, native_sysfs_on_request, owner);
    }
    if (rc == 0) {
        rc = wasmos_sys_native_event_register(
            loop, SVC_IPC_CLASS_EVENT, native_sysfs_on_class_event, owner);
    }
    if (rc != 0) {
        return rc;
    }
    /* Subscribe first, enumerate second (on the subscription's answer). */
    if (!native_sysfs_stage_class(owner, &owner->subscribe_bid)) {
        return WASMOS_NOMEM;
    }
    owner->has_subscribe = 1;
    rc = wasmos_sys_native_intent_send(loop,
                                       proc_endpoint,
                                       loop->receiver_endpoint,
                                       SVC_IPC_SUBSCRIBE_CLASS_REQ,
                                       loop->receiver_endpoint,
                                       owner->subscribe_bid,
                                       0u,
                                       0u,
                                       native_sysfs_on_subscribe,
                                       owner,
                                       &request_id);
    if (rc != 0) {
        native_sysfs_release(owner, &owner->has_subscribe, owner->subscribe_bid);
        return rc;
    }
    (void)wasmos_sys_native_intent_on_reject(loop, request_id, native_sysfs_on_subscribe_gone);
    return 0;
}

int32_t wasmos_sys_native_sysfs_owner_add(wasmos_sys_native_sysfs_owner_t* owner,
                                          uint64_t parent_token, uint64_t token, uint8_t kind,
                                          const char* name, const char* target) {
    wasmos_sysfs_entry_t e;
    uint32_t name_len = native_sysfs_strlen(name);
    uint32_t target_len = native_sysfs_strlen(target);
    if (!owner || !owner->loop || token == 0u || name_len == 0u || name_len > 0xFFFFu ||
        target_len > 0xFFFFu || (kind == SYSFS_NODE_LINK) != (target_len != 0u)) {
        return WASMOS_ERR_LIBSYS_BAD_ARGS;
    }
    if (owner->sysfs_endpoint == WASMOS_SYS_NATIVE_ENDPOINT_NONE) {
        return 0;
    }
    native_sysfs_zero(&e, (uint32_t)sizeof(e));
    e.parent_token = parent_token;
    e.token = token;
    e.kind = kind;
    e.name_len = (uint16_t)name_len;
    e.target_len = (uint16_t)target_len;
    return native_sysfs_queue_put(owner,
                                  NATIVE_SYSFS_OP_REGISTER,
                                  &e,
                                  (uint32_t)sizeof(e),
                                  name,
                                  name_len,
                                  target,
                                  target_len);
}

int32_t wasmos_sys_native_sysfs_owner_unregister(wasmos_sys_native_sysfs_owner_t* owner,
                                                 uint64_t token) {
    if (!owner || !owner->loop || token == 0u) {
        return WASMOS_ERR_LIBSYS_BAD_ARGS;
    }
    if (owner->sysfs_endpoint == WASMOS_SYS_NATIVE_ENDPOINT_NONE) {
        return 0;
    }
    return native_sysfs_queue_put(
        owner, NATIVE_SYSFS_OP_UNREGISTER, &token, (uint32_t)sizeof(token), 0, 0u, 0, 0u);
}
