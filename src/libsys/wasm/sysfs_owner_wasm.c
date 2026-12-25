/* sysfs_owner_wasm.c - the owner side of the sysfs protocol over the libsys
 * event loop. Contract in wasmos/libsys.h ("sysfs owners"); protocol in
 * docs/architecture/40-sysfs.md ("Registration", "Rendering", "Lifetimes",
 * "Owner Streams"). */
#include "wasmos/libsys.h"

/* A queued request: this header, then `len` payload bytes. REGISTER's payload
 * is one wasmos_sysfs_entry_t with its name and target; UNREGISTER's is the
 * 64-bit token. */
#define SYSFS_OWNER_OP_REGISTER 1u
#define SYSFS_OWNER_OP_UNREGISTER 2u
typedef struct {
    uint32_t op;
    uint32_t len;
} sysfs_owner_op_t;

/* The first queue's size; it doubles as it fills. */
#define SYSFS_OWNER_QUEUE_INITIAL 1024u
/* Bytes copied between two buffers per read/write pair. */
#define SYSFS_OWNER_COPY_CHUNK 256u

static const char k_sysfs_class[] = "sysfs";

static void sysfs_owner_release(int32_t* bid) {
    if (*bid >= 0) {
        (void)wasmos_xfer_buffer_release(*bid);
        *bid = -1;
    }
}

/* Copy `len` bytes from (src, src_off) to (dst, dst_off), both buffers this
 * process may read and write. Returns 0, or -1. */
static int32_t sysfs_owner_copy(int32_t src, uint32_t src_off, int32_t dst, uint32_t dst_off,
                                uint32_t len) {
    uint8_t chunk[SYSFS_OWNER_COPY_CHUNK];
    while (len > 0u) {
        uint32_t n = len < SYSFS_OWNER_COPY_CHUNK ? len : SYSFS_OWNER_COPY_CHUNK;
        if (wasmos_xfer_buffer_read(src, chunk, (int32_t)n, (int32_t)src_off) != 0 ||
            wasmos_xfer_buffer_write(dst, chunk, (int32_t)n, (int32_t)dst_off) != 0) {
            return -1;
        }
        src_off += n;
        dst_off += n;
        len -= n;
    }
    return 0;
}

/* Drop the queue and the request in flight: the sysfs they were meant for is
 * gone or replaced. The in-flight intent is cancelled, so a late answer from
 * the old sysfs matches nothing. */
static void sysfs_owner_reset(wasmos_sys_sysfs_owner_t* owner) {
    if (owner->sent_request > 0) {
        wasmos_sys_intent_cancel(owner->loop, owner->sent_request);
        owner->sent_request = 0;
    }
    sysfs_owner_release(&owner->sent_bid);
    sysfs_owner_release(&owner->queue_bid);
    owner->queue_cap = 0;
    owner->queue_len = 0;
    owner->queue_head = 0;
}

/* Make room for `need` more bytes at the queue's end, moving the unsent part
 * to the front of a larger buffer when it does not fit. Returns 0, or -1 when
 * the queue would outgrow a transfer buffer or a buffer could not be had. */
static int32_t sysfs_owner_queue_reserve(wasmos_sys_sysfs_owner_t* owner, uint32_t need) {
    uint32_t pending = owner->queue_len - owner->queue_head;
    uint32_t limit = (uint32_t)wasmos_xfer_buffer_size();
    if (owner->queue_bid >= 0 && need <= owner->queue_cap - owner->queue_len) {
        return 0;
    }
    if (need > limit || pending > limit - need) {
        return -1;
    }
    uint32_t cap = owner->queue_cap ? owner->queue_cap : SYSFS_OWNER_QUEUE_INITIAL;
    while (cap < pending + need) {
        cap = cap > limit / 2u ? limit : cap * 2u;
    }
    int32_t bid = wasmos_xfer_buffer_acquire((int32_t)cap);
    if (bid < 0) {
        return -1;
    }
    if (pending > 0u &&
        sysfs_owner_copy(owner->queue_bid, owner->queue_head, bid, 0, pending) != 0) {
        (void)wasmos_xfer_buffer_release(bid);
        return -1;
    }
    sysfs_owner_release(&owner->queue_bid);
    owner->queue_bid = bid;
    owner->queue_cap = cap;
    owner->queue_len = pending;
    owner->queue_head = 0;
    return 0;
}

/* Append one request. Returns 0, or -1. */
static int32_t sysfs_owner_queue_put(wasmos_sys_sysfs_owner_t* owner, uint32_t op, const void* head,
                                     uint32_t head_len, const char* a, uint32_t a_len,
                                     const char* b, uint32_t b_len) {
    sysfs_owner_op_t rec = {op, head_len + a_len + b_len};
    uint32_t at;
    if (sysfs_owner_queue_reserve(owner, (uint32_t)sizeof(rec) + rec.len) != 0) {
        return -1;
    }
    at = owner->queue_len;
    if (wasmos_xfer_buffer_write(owner->queue_bid, &rec, (int32_t)sizeof(rec), (int32_t)at) != 0 ||
        wasmos_xfer_buffer_write(
            owner->queue_bid, head, (int32_t)head_len, (int32_t)(at + sizeof(rec))) != 0 ||
        (a_len &&
         wasmos_xfer_buffer_write(
             owner->queue_bid, a, (int32_t)a_len, (int32_t)(at + sizeof(rec) + head_len)) != 0) ||
        (b_len && wasmos_xfer_buffer_write(owner->queue_bid,
                                           b,
                                           (int32_t)b_len,
                                           (int32_t)(at + sizeof(rec) + head_len + a_len)) != 0)) {
        return -1;
    }
    owner->queue_len = at + (uint32_t)sizeof(rec) + rec.len;
    return 0;
}

static void sysfs_owner_on_answer(void* user, const wasmos_ipc_message_t* msg);
static void sysfs_owner_on_sysfs_gone(void* user, int32_t status);

/* Send the UNREGISTER at queue offset `at`. Returns 0, or -1. */
static int32_t sysfs_owner_send_unregister(wasmos_sys_sysfs_owner_t* owner, uint32_t at) {
    uint64_t token = 0;
    if (wasmos_xfer_buffer_read(owner->queue_bid,
                                &token,
                                (int32_t)sizeof(token),
                                (int32_t)(at + sizeof(sysfs_owner_op_t))) != 0 ||
        wasmos_sys_intent_send(owner->loop,
                               owner->sysfs_endpoint,
                               owner->loop->receiver_endpoint,
                               SYSFS_UNREGISTER_REQ,
                               (int32_t)(uint32_t)token,
                               (int32_t)(uint32_t)(token >> 32),
                               0,
                               0,
                               sysfs_owner_on_answer,
                               owner,
                               &owner->sent_request) != 0) {
        owner->sent_request = 0;
        return -1;
    }
    (void)wasmos_sys_intent_on_reject(owner->loop, owner->sent_request, sysfs_owner_on_sysfs_gone);
    return 0;
}

/* The parent token of the REGISTER record at `pos`, through *parent and its
 * own through *token. Returns 0, or -1. */
static int32_t sysfs_owner_entry_tokens(const wasmos_sys_sysfs_owner_t* owner, uint32_t pos,
                                        uint64_t* parent, uint64_t* token) {
    wasmos_sysfs_entry_t e;
    if (wasmos_xfer_buffer_read(
            owner->queue_bid, &e, (int32_t)sizeof(e), (int32_t)(pos + sizeof(sysfs_owner_op_t))) !=
        0) {
        return -1;
    }
    *parent = e.parent_token;
    *token = e.token;
    return 0;
}

/* Whether a REGISTER record in [from, to) names `token` as its own. */
static int sysfs_owner_batch_holds(const wasmos_sys_sysfs_owner_t* owner, uint32_t from,
                                   uint32_t to, uint64_t token) {
    for (uint32_t pos = from; pos < to;) {
        sysfs_owner_op_t rec;
        uint64_t parent = 0;
        uint64_t own = 0;
        if (wasmos_xfer_buffer_read(owner->queue_bid, &rec, (int32_t)sizeof(rec), (int32_t)pos) !=
                0 ||
            sysfs_owner_entry_tokens(owner, pos, &parent, &own) != 0) {
            return 0;
        }
        if (own == token) {
            return 1;
        }
        pos += (uint32_t)sizeof(rec) + rec.len;
    }
    return 0;
}

/* The end of the batch at `at`: one subtree. It is the REGISTER record at
 * `at` and every record after it whose parent is a node of the batch, as far
 * as one transfer buffer holds; the first record attached anywhere else starts
 * the next batch. sysfs applies a request whole or not at all, so a refusal
 * then costs one subtree -- a record and its attributes -- and not every
 * sibling queued beside it. *size and *count describe the descriptor. */
static uint32_t sysfs_owner_batch_end(const wasmos_sys_sysfs_owner_t* owner, uint32_t at,
                                      uint32_t* size, uint32_t* count) {
    uint32_t limit = (uint32_t)wasmos_xfer_buffer_size();
    uint32_t end = at;
    *size = (uint32_t)sizeof(wasmos_sysfs_register_header_t);
    *count = 0;
    while (end < owner->queue_len) {
        sysfs_owner_op_t rec;
        uint64_t parent = 0;
        uint64_t token = 0;
        if (wasmos_xfer_buffer_read(owner->queue_bid, &rec, (int32_t)sizeof(rec), (int32_t)end) !=
                0 ||
            rec.op != SYSFS_OWNER_OP_REGISTER ||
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
 * `size` bytes. Returns 0, or -1 when it could not be sent. */
static int32_t sysfs_owner_send_register(wasmos_sys_sysfs_owner_t* owner, uint32_t at, uint32_t end,
                                         uint32_t size, uint32_t count) {
    if (size > (uint32_t)wasmos_xfer_buffer_size()) {
        return -1;
    }
    int32_t bid = wasmos_xfer_buffer_acquire((int32_t)size);
    wasmos_sysfs_register_header_t head = {WASMOS_SYSFS_REGISTER_VERSION, count};
    if (bid < 0 || wasmos_xfer_buffer_write(bid, &head, (int32_t)sizeof(head), 0) != 0) {
        sysfs_owner_release(&bid);
        return -1;
    }
    uint32_t out = (uint32_t)sizeof(head);
    for (uint32_t pos = at; pos < end;) {
        sysfs_owner_op_t rec;
        if (wasmos_xfer_buffer_read(owner->queue_bid, &rec, (int32_t)sizeof(rec), (int32_t)pos) !=
                0 ||
            sysfs_owner_copy(owner->queue_bid, pos + (uint32_t)sizeof(rec), bid, out, rec.len) !=
                0) {
            sysfs_owner_release(&bid);
            return -1;
        }
        out += rec.len;
        pos += (uint32_t)sizeof(rec) + rec.len;
    }
    if (wasmos_xfer_buffer_borrow(owner->sysfs_endpoint, bid, WASMOS_BUFFER_GRANT_READ) < 0 ||
        wasmos_sys_intent_send(owner->loop,
                               owner->sysfs_endpoint,
                               owner->loop->receiver_endpoint,
                               SYSFS_REGISTER_REQ,
                               bid,
                               0,
                               (int32_t)size,
                               0,
                               sysfs_owner_on_answer,
                               owner,
                               &owner->sent_request) != 0) {
        owner->sent_request = 0;
        sysfs_owner_release(&bid);
        return -1;
    }
    (void)wasmos_sys_intent_on_reject(owner->loop, owner->sent_request, sysfs_owner_on_sysfs_gone);
    owner->sent_bid = bid;
    return 0;
}

static void sysfs_owner_refused(const wasmos_sys_sysfs_owner_t* owner, int32_t status,
                                int32_t index) {
    if (owner->on_refused) {
        owner->on_refused(owner->user, status, index);
    }
}

static void sysfs_owner_drop_queue(wasmos_sys_sysfs_owner_t* owner) {
    sysfs_owner_release(&owner->queue_bid);
    owner->queue_cap = 0;
    owner->queue_len = 0;
    owner->queue_head = 0;
}

void wasmos_sys_sysfs_owner_flush(wasmos_sys_sysfs_owner_t* owner) {
    if (!owner || owner->sent_request > 0 || owner->sysfs_endpoint < 0 || owner->queue_bid < 0) {
        return;
    }
    while (owner->queue_head < owner->queue_len && owner->sent_request == 0) {
        uint32_t at = owner->queue_head;
        sysfs_owner_op_t rec;
        if (wasmos_xfer_buffer_read(owner->queue_bid, &rec, (int32_t)sizeof(rec), (int32_t)at) !=
            0) {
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
        uint32_t size = 0;
        uint32_t count = 0;
        uint32_t end = sysfs_owner_batch_end(owner, at, &size, &count);
        if (count == 0u) {
            /* A record of no known kind: skip it. */
            end = at + (uint32_t)sizeof(rec) + rec.len;
        }
        owner->queue_head = end;
        /* A batch that cannot be sent -- larger than a transfer buffer, or no
         * buffer to be had -- is dropped whole and reported, so the queue
         * behind it moves. */
        if (count == 0u || sysfs_owner_send_register(owner, at, end, size, count) != 0) {
            sysfs_owner_refused(owner, WASMOS_ERR_SYSFS_BAD_REQUEST, 0);
        }
    }
    if (owner->queue_head >= owner->queue_len) {
        sysfs_owner_drop_queue(owner);
    }
}

static void sysfs_owner_replay(wasmos_sys_sysfs_owner_t* owner);

/* SYSFS_IPC_RESP / SYSFS_IPC_ERROR for the request in flight. WASMOS_TIMEOUT
 * means sysfs could not settle the owner's entitlement in time (40-sysfs.md,
 * "Entitlement") and refused the request for that alone: the whole tree is
 * stated again, since what came after it may name what it would have
 * registered. */
static void sysfs_owner_on_answer(void* user, const wasmos_ipc_message_t* msg) {
    wasmos_sys_sysfs_owner_t* owner = (wasmos_sys_sysfs_owner_t*)user;
    owner->sent_request = 0;
    sysfs_owner_release(&owner->sent_bid);
    if (msg->type != SYSFS_IPC_RESP) {
        int32_t status = msg->arg0 < 0 ? msg->arg0 : WASMOS_ERR_SYSFS_BAD_REQUEST;
        sysfs_owner_refused(owner, status, msg->arg1);
        if (status == WASMOS_TIMEOUT) {
            sysfs_owner_replay(owner);
            return;
        }
    }
    wasmos_sys_sysfs_owner_flush(owner);
}

/* Reject callback of the REGISTER or UNREGISTER in flight: the sysfs it went
 * to has ended (WASMOS_IPC_HANGUP), so its answer cannot come. What was lent
 * to it and the queue are released, as for SVC_CLASS_EVENT_REMOVE, adds are
 * dropped until a sysfs appears again, and the request is reported refused
 * with `status` (WASMOS_PEER_GONE). */
static void sysfs_owner_on_sysfs_gone(void* user, int32_t status) {
    wasmos_sys_sysfs_owner_t* owner = (wasmos_sys_sysfs_owner_t*)user;
    owner->sent_request = 0;
    sysfs_owner_reset(owner);
    owner->sysfs_endpoint = -1;
    sysfs_owner_refused(owner, status, 0);
}

/* A sysfs at `endpoint` is now the one registrations go to: everything queued
 * for an earlier one is dropped and the owner states its tree again. */
static void sysfs_owner_found(wasmos_sys_sysfs_owner_t* owner, int32_t endpoint) {
    if (endpoint < 0 || endpoint == owner->sysfs_endpoint) {
        return;
    }
    owner->sysfs_endpoint = endpoint;
    sysfs_owner_replay(owner);
}

/* State the tree again to the sysfs in use: what was queued or in flight is
 * dropped, and the owner adds everything from its own tables. */
static void sysfs_owner_replay(wasmos_sys_sysfs_owner_t* owner) {
    sysfs_owner_reset(owner);
    owner->on_replay(owner->user, owner);
    wasmos_sys_sysfs_owner_flush(owner);
}

static void sysfs_owner_on_class_event(void* user, const wasmos_ipc_message_t* msg) {
    wasmos_sys_sysfs_owner_t* owner = (wasmos_sys_sysfs_owner_t*)user;
    if (msg->source != owner->proc_endpoint) {
        return;
    }
    if (msg->arg0 == SVC_CLASS_EVENT_ADD) {
        sysfs_owner_found(owner, msg->arg2);
    } else if (msg->arg0 == SVC_CLASS_EVENT_REMOVE && msg->arg2 == owner->sysfs_endpoint) {
        sysfs_owner_reset(owner);
        owner->sysfs_endpoint = -1;
    }
}

/* The class name as the registry reads it -- NUL-padded, WASMOS_SVC_CLASS_MAX
 * bytes -- in a buffer large enough for the one entry a lookup writes back.
 * The process manager is the kernel and reads it without a grant. */
static int32_t sysfs_owner_stage_class(void) {
    uint8_t buf[WASMOS_SVC_CLASS_MAX > sizeof(svc_class_entry_t) ? WASMOS_SVC_CLASS_MAX
                                                                 : sizeof(svc_class_entry_t)];
    memset(buf, 0, sizeof(buf));
    memcpy(buf, k_sysfs_class, sizeof(k_sysfs_class));
    return wasmos_xfer_stage(buf, (int32_t)sizeof(buf));
}

/* Reject callbacks of the class subscription and lookup: the process manager
 * ended with one outstanding, so the class name staged for it is released and
 * the failure is reported with `status` (WASMOS_PEER_GONE). No sysfs is found
 * until the owner is initialized again. */
static void sysfs_owner_on_subscribe_gone(void* user, int32_t status) {
    wasmos_sys_sysfs_owner_t* owner = (wasmos_sys_sysfs_owner_t*)user;
    sysfs_owner_release(&owner->subscribe_bid);
    sysfs_owner_refused(owner, status, 0);
}
static void sysfs_owner_on_lookup_gone(void* user, int32_t status) {
    wasmos_sys_sysfs_owner_t* owner = (wasmos_sys_sysfs_owner_t*)user;
    sysfs_owner_release(&owner->lookup_bid);
    sysfs_owner_refused(owner, status, 0);
}

static void sysfs_owner_on_lookup(void* user, const wasmos_ipc_message_t* msg) {
    wasmos_sys_sysfs_owner_t* owner = (wasmos_sys_sysfs_owner_t*)user;
    svc_class_entry_t entry;
    /* One sysfs serves the system: the first provider is the one. */
    if (msg->type == SVC_IPC_LOOKUP_CLASS_RESP && msg->arg0 > 0 &&
        wasmos_xfer_buffer_read(owner->lookup_bid, &entry, (int32_t)sizeof(entry), 0) == 0) {
        sysfs_owner_release(&owner->lookup_bid);
        sysfs_owner_found(owner, (int32_t)entry.endpoint);
        return;
    }
    sysfs_owner_release(&owner->lookup_bid);
}

static void sysfs_owner_on_subscribe(void* user, const wasmos_ipc_message_t* msg) {
    wasmos_sys_sysfs_owner_t* owner = (wasmos_sys_sysfs_owner_t*)user;
    sysfs_owner_release(&owner->subscribe_bid);
    if (msg->type != SVC_IPC_SUBSCRIBE_CLASS_RESP) {
        return;
    }
    int32_t request_id = 0;
    owner->lookup_bid = sysfs_owner_stage_class();
    if (owner->lookup_bid < 0 || wasmos_sys_intent_send(owner->loop,
                                                        owner->proc_endpoint,
                                                        owner->loop->receiver_endpoint,
                                                        SVC_IPC_LOOKUP_CLASS_REQ,
                                                        owner->lookup_bid,
                                                        1,
                                                        0,
                                                        0,
                                                        sysfs_owner_on_lookup,
                                                        owner,
                                                        &request_id) != 0) {
        sysfs_owner_release(&owner->lookup_bid);
        return;
    }
    (void)wasmos_sys_intent_on_reject(owner->loop, request_id, sysfs_owner_on_lookup_gone);
}

static void sysfs_owner_answer(const wasmos_sys_sysfs_owner_t* owner,
                               const wasmos_ipc_message_t* msg, int32_t code, int32_t len) {
    (void)wasmos_ipc_send(msg->source,
                          owner->loop->receiver_endpoint,
                          code < 0 ? SYSFS_IPC_ERROR : SYSFS_IPC_RESP,
                          msg->request_id,
                          code,
                          len,
                          0,
                          0);
}

/* SYSFS_RENDER_REQ: the request record at offset 0 of the buffer sysfs lent
 * READ|WRITE (arg0); the value goes into its answer region. LIST and LOOKUP
 * are refused: this helper's owners register no LISTED_DIR. Requests from any
 * endpoint but the sysfs in use are ignored. */
static void sysfs_owner_on_request(void* user, const wasmos_ipc_message_t* msg) {
    wasmos_sys_sysfs_owner_t* owner = (wasmos_sys_sysfs_owner_t*)user;
    wasmos_sysfs_request_t req;
    char out[WASMOS_SYS_SYSFS_RENDER_MAX];
    if (owner->sysfs_endpoint < 0 || msg->source != owner->sysfs_endpoint) {
        return;
    }
    if (msg->type != SYSFS_RENDER_REQ ||
        wasmos_xfer_buffer_read(msg->arg0, &req, (int32_t)sizeof(req), 0) != 0 ||
        req.version != WASMOS_SYSFS_REQUEST_VERSION) {
        sysfs_owner_answer(owner, msg, WASMOS_ERR_SYSFS_BAD_REQUEST, 0);
        return;
    }
    uint32_t cap =
        req.out_cap < WASMOS_SYS_SYSFS_RENDER_MAX ? req.out_cap : WASMOS_SYS_SYSFS_RENDER_MAX;
    int32_t len = owner->on_render(owner->user, req.token, out, cap);
    if (len < 0) {
        sysfs_owner_answer(owner, msg, len, 0);
        return;
    }
    if ((uint32_t)len > cap ||
        (len > 0 && wasmos_xfer_buffer_write(msg->arg0, out, len, (int32_t)req.out_offset) != 0)) {
        sysfs_owner_answer(owner, msg, WASMOS_ERR_SYSFS_BAD_REQUEST, 0);
        return;
    }
    sysfs_owner_answer(owner, msg, 0, len);
}

/* SYSFS_STREAM_*_REQ: the wasmos_sysfs_stream_request_t at offset 0 of the
 * buffer sysfs lent READ (arg0), handed to the owner as a
 * wasmos_sys_sysfs_stream_t (40-sysfs.md, "Owner Streams"). Requests from any
 * endpoint but the sysfs in use are ignored. */
static void sysfs_owner_on_stream(void* user, const wasmos_ipc_message_t* msg) {
    wasmos_sys_sysfs_owner_t* owner = (wasmos_sys_sysfs_owner_t*)user;
    wasmos_sysfs_stream_request_t req;
    wasmos_sys_sysfs_stream_t out;
    if (owner->sysfs_endpoint < 0 || msg->source != owner->sysfs_endpoint) {
        return;
    }
    if (!owner->on_stream ||
        wasmos_xfer_buffer_read(msg->arg0, &req, (int32_t)sizeof(req), 0) != 0 ||
        req.version != WASMOS_SYSFS_STREAM_REQUEST_VERSION) {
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
        int32_t rc = wasmos_sys_event_register(owner->loop, ops[i], sysfs_owner_on_stream, owner);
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
    return wasmos_ipc_send(req->source,
                           owner->loop->receiver_endpoint,
                           code < 0 ? SYSFS_IPC_ERROR : SYSFS_IPC_RESP,
                           req->request_id,
                           code,
                           code < 0 ? 0 : (int32_t)len,
                           0,
                           0);
}

int32_t wasmos_sys_sysfs_owner_init(wasmos_sys_sysfs_owner_t* owner, wasmos_sys_event_loop_t* loop,
                                    int32_t proc_endpoint, wasmos_sys_sysfs_render_fn on_render,
                                    wasmos_sys_sysfs_replay_fn on_replay,
                                    wasmos_sys_sysfs_refused_fn on_refused, void* user) {
    if (!owner || !loop || !on_render || !on_replay || proc_endpoint < 0) {
        return -1;
    }
    memset(owner, 0, sizeof(*owner));
    owner->loop = loop;
    owner->proc_endpoint = proc_endpoint;
    owner->sysfs_endpoint = -1;
    owner->on_render = on_render;
    owner->on_replay = on_replay;
    owner->on_refused = on_refused;
    owner->user = user;
    owner->subscribe_bid = -1;
    owner->lookup_bid = -1;
    owner->queue_bid = -1;
    owner->sent_bid = -1;
    if (wasmos_sys_event_register(loop, SYSFS_RENDER_REQ, sysfs_owner_on_request, owner) != 0 ||
        wasmos_sys_event_register(loop, SYSFS_LIST_REQ, sysfs_owner_on_request, owner) != 0 ||
        wasmos_sys_event_register(loop, SYSFS_LOOKUP_REQ, sysfs_owner_on_request, owner) != 0 ||
        wasmos_sys_event_register(loop, SVC_IPC_CLASS_EVENT, sysfs_owner_on_class_event, owner) !=
            0) {
        return -1;
    }
    /* Subscribe first, enumerate second (on the subscription's answer). */
    int32_t request_id = 0;
    owner->subscribe_bid = sysfs_owner_stage_class();
    if (owner->subscribe_bid < 0 || wasmos_sys_intent_send(loop,
                                                           proc_endpoint,
                                                           loop->receiver_endpoint,
                                                           SVC_IPC_SUBSCRIBE_CLASS_REQ,
                                                           loop->receiver_endpoint,
                                                           owner->subscribe_bid,
                                                           0,
                                                           0,
                                                           sysfs_owner_on_subscribe,
                                                           owner,
                                                           &request_id) != 0) {
        sysfs_owner_release(&owner->subscribe_bid);
        return -1;
    }
    (void)wasmos_sys_intent_on_reject(loop, request_id, sysfs_owner_on_subscribe_gone);
    return 0;
}

int32_t wasmos_sys_sysfs_owner_add(wasmos_sys_sysfs_owner_t* owner, uint64_t parent_token,
                                   uint64_t token, uint8_t kind, const char* name,
                                   const char* target) {
    wasmos_sysfs_entry_t e;
    size_t name_len = name ? strlen(name) : 0u;
    size_t target_len = target ? strlen(target) : 0u;
    if (!owner || token == 0u || name_len == 0u || name_len > 0xFFFFu || target_len > 0xFFFFu ||
        (kind == SYSFS_NODE_LINK) != (target_len != 0u)) {
        return -1;
    }
    if (owner->sysfs_endpoint < 0) {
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

int32_t wasmos_sys_sysfs_owner_unregister(wasmos_sys_sysfs_owner_t* owner, uint64_t token) {
    if (!owner || token == 0u) {
        return -1;
    }
    if (owner->sysfs_endpoint < 0) {
        return 0;
    }
    return sysfs_owner_queue_put(
        owner, SYSFS_OWNER_OP_UNREGISTER, &token, (uint32_t)sizeof(token), 0, 0u, 0, 0u);
}
