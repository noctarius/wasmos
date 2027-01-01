/* The completion-channel library: codec, validation, result-space
 * accounting, backlog and batching, attachments, and the client and service
 * cores (wasmos/chan.h; docs/architecture/33-completion-ports.md).
 *
 * One source for the WASM and native libsys: it reaches the kernel only
 * through the wasmos_sys_chan_kops_t table its caller passes, so the runtimes
 * and the host tests run the same code. It allocates with malloc and never
 * blocks. Shared memory is read only through wasmos/ringbuf.h's validated
 * primitives and private copies: a peer can corrupt its own channel, never
 * this process. */

#include "wasmos/chan.h"

#include <stdlib.h>

#include "wasmos_driver_abi.h" /* WASMOS_IPC_HANGUP, WASMOS_IPC_BORROW_OFFER */

#define CHAN_MEMCPY(d, s, n) __builtin_memcpy((d), (s), (n))
#define CHAN_MEMSET(d, v, n) __builtin_memset((d), (v), (n))

/* ===================================================================== */
/* Shared helpers                                                        */
/* ===================================================================== */

static int chan_pow2(uint32_t x) {
    return x != 0u && (x & (x - 1u)) == 0u;
}

/* Bytes of one CQ slot, and of the CQ object a channel needs: 64 + entries *
 * slot, computed in 64 bits. */
static uint64_t chan_cq_object_bytes(uint32_t cq_entries, uint32_t inline_bytes) {
    return (uint64_t)WASMOS_RINGBUF_HDR_BYTES +
           (uint64_t)cq_entries * ((uint64_t)WASMOS_CHAN_COMPLETION_BYTES + inline_bytes);
}

/* The sizes a channel is opened with fit each other: power-of-two rings, a CQ
 * with room for the close acknowledgement, whole-word inline space, every
 * legal request fitting the SQ (prefix + header + payload) and objects whose
 * size fits a u32. */
static int chan_sizes_fit(uint32_t sq_bytes, uint32_t cq_entries, uint32_t inline_bytes,
                          uint32_t max_request) {
    if (!chan_pow2(sq_bytes) || sq_bytes > WASMOS_RINGBUF_MAX_CAPACITY) {
        return 0;
    }
    if (!chan_pow2(cq_entries) || cq_entries < 2u) {
        return 0;
    }
    if ((inline_bytes & 3u) != 0u) {
        return 0;
    }
    if ((uint64_t)4u + WASMOS_CHAN_REQUEST_BYTES + max_request > sq_bytes) {
        return 0;
    }
    if (chan_cq_object_bytes(cq_entries, inline_bytes) > 0xFFFFFFFFull) {
        return 0;
    }
    return 1;
}

/* ===================================================================== */
/* Client: result space                                                  */
/* ===================================================================== */

/* Carve `len` bytes of result space: a free chunk, or first-fit from the
 * holes, splitting the one used. Returns 1 with *out_off set, 0 when nothing
 * fits now. */
static int chan_slice_alloc(wasmos_sys_chan_t* chan, uint32_t len, uint32_t* out_off) {
    if (chan->params.result_chunk != 0u) {
        for (uint32_t i = 0; i < chan->chunk_count; ++i) {
            uint32_t word = chan->chunk_map[i / 32u];
            uint32_t bit = 1u << (i % 32u);
            if ((word & bit) == 0u) {
                chan->chunk_map[i / 32u] = word | bit;
                *out_off = i * chan->params.result_chunk;
                return 1;
            }
        }
        return 0;
    }
    for (uint32_t i = 0; i < chan->hole_count; ++i) {
        if (chan->holes[i].length < len) {
            continue;
        }
        *out_off = chan->holes[i].offset;
        chan->holes[i].offset += len;
        chan->holes[i].length -= len;
        if (chan->holes[i].length == 0u) {
            for (uint32_t j = i + 1u; j < chan->hole_count; ++j) {
                chan->holes[j - 1u] = chan->holes[j];
            }
            chan->hole_count--;
        }
        return 1;
    }
    return 0;
}

/* Give back a slice: clear its chunk, or insert it in offset order and merge
 * it with its free neighbours. The hole list grows by at most one entry here,
 * and was sized for the worst case when it was grown at admission, so a
 * release never allocates. */
static void chan_slice_free(wasmos_sys_chan_t* chan, uint32_t off, uint32_t len) {
    if (chan->params.result_chunk != 0u) {
        uint32_t i = off / chan->params.result_chunk;
        if (i < chan->chunk_count) {
            chan->chunk_map[i / 32u] &= ~(1u << (i % 32u));
        }
        return;
    }
    uint32_t at = 0;
    while (at < chan->hole_count && chan->holes[at].offset < off) {
        at++;
    }
    int merge_prev = at > 0u && chan->holes[at - 1u].offset + chan->holes[at - 1u].length == off;
    int merge_next = at < chan->hole_count && off + len == chan->holes[at].offset;
    if (merge_prev && merge_next) {
        chan->holes[at - 1u].length += len + chan->holes[at].length;
        for (uint32_t j = at + 1u; j < chan->hole_count; ++j) {
            chan->holes[j - 1u] = chan->holes[j];
        }
        chan->hole_count--;
    } else if (merge_prev) {
        chan->holes[at - 1u].length += len;
    } else if (merge_next) {
        chan->holes[at].offset = off;
        chan->holes[at].length += len;
    } else {
        for (uint32_t j = chan->hole_count; j > at; --j) {
            chan->holes[j] = chan->holes[j - 1u];
        }
        chan->holes[at].offset = off;
        chan->holes[at].length = len;
        chan->hole_count++;
    }
}

/* Make room for one more hole than the slices held could ever leave: n slices
 * outstanding leave at most n + 1 holes. Called before a slice is taken.
 * Returns 0 or WASMOS_NOMEM. */
static int32_t chan_holes_reserve(wasmos_sys_chan_t* chan) {
    uint32_t want = chan->outstanding + chan->done_slices + 2u;
    if (chan->params.result_chunk != 0u || chan->hole_cap >= want) {
        return 0;
    }
    uint32_t cap = chan->hole_cap ? chan->hole_cap * 2u : 8u;
    while (cap < want) {
        cap *= 2u;
    }
    void* grown = realloc(chan->holes, (size_t)cap * sizeof(chan->holes[0]));
    if (!grown) {
        return WASMOS_NOMEM;
    }
    chan->holes = grown;
    chan->hole_cap = cap;
    return 0;
}

/* ===================================================================== */
/* Client: attachments                                                   */
/* ===================================================================== */

static wasmos_sys_chan_att_t* chan_att_find(wasmos_sys_chan_client_t* cl, uint32_t service_ep,
                                            uint32_t buffer_id, uint32_t upstream) {
    for (wasmos_sys_chan_att_t* a = cl->atts; a; a = a->next) {
        if (a->service_ep == service_ep && a->buffer_id == buffer_id && a->upstream == upstream) {
            return a;
        }
    }
    return 0;
}

static void chan_att_unlink(wasmos_sys_chan_client_t* cl, wasmos_sys_chan_att_t* att) {
    for (wasmos_sys_chan_att_t** link = &cl->atts; *link; link = &(*link)->next) {
        if (*link == att) {
            *link = att->next;
            return;
        }
    }
}

static void chan_att_free(wasmos_sys_chan_client_t* cl, wasmos_sys_chan_att_t* att) {
    if (att->retry) {
        cl->retry_count--;
    }
    chan_att_unlink(cl, att);
    free(att->ranges);
    free(att);
}

/* The last reference went: undo the borrow or reborrow. A refusal with
 * DMA_MAPPED keeps the record for the poll's retry; any other answer, success
 * included, forgets it and runs a waiting detach. A lent buffer's record that
 * only inline requests referenced holds no reborrow (borrow_id 0) and is
 * forgotten. Returns the unborrow's status. */
static int32_t chan_att_unborrow(wasmos_sys_chan_client_t* cl, wasmos_sys_chan_att_t* att) {
    int32_t rc = att->borrow_id != 0u ? cl->kops->unborrow(cl->k, att->borrow_id) : 0;
    if (rc == WASMOS_ERR_XFER_BUFFER_DMA_MAPPED) {
        if (!att->retry) {
            att->retry = 1;
            cl->retry_count++;
        }
        return rc;
    }
    wasmos_sys_chan_status_cb cb = att->on_detached;
    void* user = att->detached_user;
    chan_att_free(cl, att);
    if (cb) {
        cb(user, rc);
    }
    return rc;
}

static int32_t chan_att_unref(wasmos_sys_chan_client_t* cl, wasmos_sys_chan_att_t* att) {
    if (att->refs > 0u) {
        att->refs--;
    }
    return att->refs == 0u ? chan_att_unborrow(cl, att) : 0;
}

/* A reference to a new or reused attachment. A reused record whose last
 * unborrow was refused takes its references again with no new borrow. */
static void chan_att_reuse(wasmos_sys_chan_client_t* cl, wasmos_sys_chan_att_t* att) {
    if (att->retry) {
        att->retry = 0;
        cl->retry_count--;
    }
    att->refs++;
}

static wasmos_sys_chan_att_t* chan_att_new(wasmos_sys_chan_client_t* cl, uint32_t service_ep,
                                           uint32_t buffer_id, uint32_t upstream, uint32_t lender,
                                           uint32_t borrow_id, uint32_t rights, uint64_t size) {
    wasmos_sys_chan_att_t* att = calloc(1, sizeof(*att));
    if (!att) {
        return 0;
    }
    att->service_ep = service_ep;
    att->buffer_id = buffer_id;
    att->upstream = upstream;
    att->lender = lender;
    att->borrow_id = borrow_id;
    att->rights = rights;
    att->size = size;
    att->next = cl->atts;
    cl->atts = att;
    return att;
}

/* An attachment of a buffer the caller holds as a borrower. With `lend` the
 * service is lent it: `upstream` is reborrowed on the first such reference.
 * Without, the record only tracks the ranges of requests whose result the
 * library copies into the buffer itself (an INLINE submit_to), and no
 * reborrow is made for them. A record is made only for a (buffer, upstream)
 * pair the kernel confirms -- `upstream` is the grant through which `lender`
 * lent the caller `buffer_id` with `rights` -- and keeps that lender, so a
 * found record serves only a request naming the lender it was confirmed for;
 * any other is refused WASMOS_ERR_CHAN_NOT_LENT, as a borrow has one lender.
 * A request naming rights the record has not had confirmed is confirmed
 * again, and refused WASMOS_ERR_CHAN_NOT_LENT when the lender did not lend
 * them.
 *
 * The reborrow carries exactly the rights of the request that made it. While
 * it is held -- by outstanding requests, or as a record whose unborrow the
 * kernel refused with DMA_MAPPED -- a lending request needing a right it
 * lacks is refused WASMOS_ERR_CHAN_RIGHTS_BUSY: the kernel holds one borrow
 * per (object, borrower), so no second reborrow can be made, and the request
 * is admitted once this one is undone. Returns the record with one more
 * reference, or NULL with *out_rc set. */
static wasmos_sys_chan_att_t* chan_att_get_lent(wasmos_sys_chan_t* chan, uint32_t buffer_id,
                                                uint32_t lender, uint32_t upstream, uint32_t rights,
                                                int lend, int32_t* out_rc) {
    wasmos_sys_chan_client_t* cl = chan->cl;
    wasmos_sys_chan_att_t* att = chan_att_find(cl, chan->service_ep, buffer_id, upstream);
    if (att) {
        if (lender == 0u || att->lender != lender) {
            *out_rc = WASMOS_ERR_CHAN_NOT_LENT;
            return 0;
        }
        if ((rights & ~att->lent_rights) != 0u) {
            if (cl->kops->lent_borrow(cl->k, buffer_id, lender, rights) != (int32_t)upstream) {
                *out_rc = WASMOS_ERR_CHAN_NOT_LENT;
                return 0;
            }
            att->lent_rights |= rights;
        }
        if (lend && att->borrow_id != 0u && (rights & ~att->rights) != 0u) {
            /* TODO(#1177): the kernel cannot widen a held reborrow within its
             * upstream grant, so a target of the other direction waits for
             * this reborrow to be undone instead of riding it. */
            *out_rc = WASMOS_ERR_CHAN_RIGHTS_BUSY;
            return 0;
        }
        if (lend && att->borrow_id == 0u) {
            int32_t borrow = cl->kops->reborrow(cl->k, upstream, chan->service_ep, rights);
            if (borrow < 0) {
                *out_rc = borrow;
                return 0;
            }
            att->borrow_id = (uint32_t)borrow;
            att->rights = rights;
        }
        chan_att_reuse(cl, att);
        return att;
    }
    if (lender == 0u ||
        cl->kops->lent_borrow(cl->k, buffer_id, lender, rights) != (int32_t)upstream) {
        *out_rc = WASMOS_ERR_CHAN_NOT_LENT;
        return 0;
    }
    int32_t size = cl->kops->borrow_size(cl->k, upstream);
    if (size < 0) {
        *out_rc = size;
        return 0;
    }
    int32_t borrow = 0;
    if (lend) {
        borrow = cl->kops->reborrow(cl->k, upstream, chan->service_ep, rights);
        if (borrow < 0) {
            *out_rc = borrow;
            return 0;
        }
    }
    att = chan_att_new(cl,
                       chan->service_ep,
                       buffer_id,
                       upstream,
                       lender,
                       (uint32_t)borrow,
                       rights,
                       (uint64_t)(uint32_t)size);
    if (!att) {
        if (borrow != 0) {
            (void)cl->kops->unborrow(cl->k, (uint32_t)borrow);
        }
        *out_rc = WASMOS_NOMEM;
        return 0;
    }
    att->lent_rights = rights;
    att->refs = 1u;
    return att;
}

/* Take the range [off, off + len) of an attachment for one request. Returns 0,
 * WASMOS_ERR_CHAN_NO_CAPACITY outside the extent, WASMOS_ERR_CHAN_NOT_ATTACHED
 * for an overlap with a held range, or WASMOS_NOMEM. */
static int32_t chan_att_take_range(wasmos_sys_chan_att_t* att, uint32_t off, uint32_t len) {
    if ((uint64_t)off + len > att->size) {
        return WASMOS_ERR_CHAN_NO_CAPACITY;
    }
    for (uint32_t i = 0; i < att->range_count; ++i) {
        uint64_t a0 = att->ranges[i].offset;
        uint64_t a1 = a0 + att->ranges[i].length;
        if ((uint64_t)off < a1 && a0 < (uint64_t)off + len) {
            return WASMOS_ERR_CHAN_NOT_ATTACHED;
        }
    }
    if (att->range_count == att->range_cap) {
        uint32_t cap = att->range_cap ? att->range_cap * 2u : 4u;
        void* grown = realloc(att->ranges, (size_t)cap * sizeof(att->ranges[0]));
        if (!grown) {
            return WASMOS_NOMEM;
        }
        att->ranges = grown;
        att->range_cap = cap;
    }
    att->ranges[att->range_count].offset = off;
    att->ranges[att->range_count].length = len;
    att->range_count++;
    return 0;
}

static void chan_att_drop_range(wasmos_sys_chan_att_t* att, uint32_t off, uint32_t len) {
    for (uint32_t i = 0; i < att->range_count; ++i) {
        if (att->ranges[i].offset == off && att->ranges[i].length == len) {
            att->ranges[i] = att->ranges[att->range_count - 1u];
            att->range_count--;
            return;
        }
    }
}

/* Retry every refused last unborrow; an attachment whose upstream grant has
 * ended is forgotten by the retry, since the kernel answers it with something
 * other than DMA_MAPPED. */
static void chan_att_retry(wasmos_sys_chan_client_t* cl) {
    if (cl->retry_count == 0u) {
        return;
    }
    wasmos_sys_chan_att_t* a = cl->atts;
    while (a) {
        wasmos_sys_chan_att_t* next = a->next;
        if (a->retry && a->refs == 0u) {
            (void)chan_att_unborrow(cl, a);
        }
        a = next;
    }
}

/* ===================================================================== */
/* Client: requests                                                      */
/* ===================================================================== */

static void chan_q_push(wasmos_sys_chan_op_t** head, wasmos_sys_chan_op_t** tail,
                        wasmos_sys_chan_op_t* op) {
    op->next = 0;
    op->prev = *tail;
    if (*tail) {
        (*tail)->next = op;
    } else {
        *head = op;
    }
    *tail = op;
}

static void chan_q_remove(wasmos_sys_chan_op_t** head, wasmos_sys_chan_op_t** tail,
                          wasmos_sys_chan_op_t* op) {
    if (*head == op) {
        *head = op->next;
    } else {
        op->prev->next = op->next;
    }
    if (op->next) {
        op->next->prev = op->prev;
    } else if (tail) {
        *tail = op->prev;
    }
    op->next = 0;
    op->prev = 0;
}

static void chan_admitted_push(wasmos_sys_chan_t* chan, wasmos_sys_chan_op_t* op) {
    op->prev = 0;
    op->next = chan->admitted;
    if (chan->admitted) {
        chan->admitted->prev = op;
    }
    chan->admitted = op;
}

/* What a request holds besides its CQ slot: its range and its attachment
 * reference. Released before its end is reported. */
static void chan_op_release_range(wasmos_sys_chan_t* chan, wasmos_sys_chan_op_t* op) {
    if (!op->att) {
        return;
    }
    wasmos_sys_chan_att_t* att = op->att;
    op->att = 0;
    chan_att_drop_range(att, op->range_offset, op->range_capacity);
    (void)chan_att_unref(chan->cl, att);
}

/* The service may still touch the request's range once it has taken the
 * record: an ATTACHED result's, written, or an INPUT target's, read. Such a
 * request's end waits for the service (its completion, the close
 * acknowledgement or its end). */
static int chan_op_range_live(const wasmos_sys_chan_op_t* op) {
    return op->target == WASMOS_CHAN_RESULT_ATTACHED || op->input_range;
}

static void chan_op_free_payload(wasmos_sys_chan_op_t* op) {
    free(op->payload);
    op->payload = 0;
}

/* Free a library op and what it still owns. */
static void chan_op_free(wasmos_sys_chan_op_t* op) {
    chan_op_free_payload(op);
    free(op->inline_copy);
    free(op);
}

/* Report a request's end: copy the result into the caller's record (which
 * takes the inline copy), run the callback once, and free the library op
 * unless it is still admitted (freed when its late completion arrives) or
 * holds a slice (freed at release_result). */
static void chan_op_end(wasmos_sys_chan_op_t* op, int32_t status) {
    if (op->ended) {
        return;
    }
    op->ended = 1;
    op->end_pending = 0;
    op->status = status;
    wasmos_sys_chan_op_t* view = op->peer;
    if (view) {
        view->status = status;
        view->opcode = op->opcode;
        for (int i = 0; i < 4; ++i) {
            view->reply[i] = op->reply[i];
        }
        view->result_length = op->result_length;
        view->result = op->result;
        view->inline_copy = op->inline_copy;
        op->inline_copy = 0;
        view->holds_slice = op->holds_slice;
        view->state = op->state;
        view->ended = 1;
        if (!op->holds_slice) {
            view->peer = 0;
            op->peer = 0;
        }
    }
    /* A callback may release its SLICE result (release_result): while
     * in_callback is set that gives the slice back and leaves the op to be
     * freed here, after the callback returns. */
    if (op->cb) {
        op->in_callback = 1;
        op->cb(op->user, view ? view : op);
        op->in_callback = 0;
    }
    if (op->state != WASMOS_SYS_CHAN_OP_ADMITTED && !op->holds_slice) {
        chan_op_free(op);
    }
}

/* An admitted request leaves the admitted list for good (its completion
 * arrived, or the close acknowledgement or hangup freed it): it gives back its
 * slot, its token and -- unless it delivered a SLICE result -- its slice. */
static void chan_op_unadmit(wasmos_sys_chan_t* chan, wasmos_sys_chan_op_t* op, int keep_slice) {
    chan_q_remove(&chan->admitted, 0, op);
    chan->outstanding--;
    op->state = WASMOS_SYS_CHAN_OP_FREE;
    if (op->target == WASMOS_CHAN_RESULT_SLICE && op->result_max != 0u && !keep_slice) {
        chan_slice_free(chan, op->result_offset, op->result_max);
    }
}

/* A request already ended (cancelled, or ended by close) left the admitted
 * list: free its op now that nothing refers to it. */
static void chan_op_drop_ended(wasmos_sys_chan_op_t* op) {
    chan_op_free(op);
}

static int chan_token_in_use(const wasmos_sys_chan_t* chan, uint32_t token) {
    for (const wasmos_sys_chan_op_t* op = chan->admitted; op; op = op->next) {
        if (op->token == token) {
            return 1;
        }
    }
    return 0;
}

static uint32_t chan_next_token(wasmos_sys_chan_t* chan) {
    for (;;) {
        uint32_t t = ++chan->next_token;
        if (t != 0u && !chan_token_in_use(chan, t)) {
            return t;
        }
    }
}

static void chan_close_internal(wasmos_sys_chan_t* chan, int32_t status);

/* A deadline timeout_ms (> 0) from now, in sched_ticks rounded up so that it
 * never comes early; 0 when there is none. */
static int chan_deadline(const wasmos_sys_chan_client_t* cl, int32_t timeout_ms,
                         uint32_t* out_tick) {
    if (timeout_ms <= 0) {
        return 0;
    }
    uint64_t ticks = ((uint64_t)(uint32_t)timeout_ms * WASMOS_SCHED_TICK_HZ + 999u) / 1000u;
    *out_tick = cl->kops->ticks(cl->k) + (uint32_t)ticks;
    return 1;
}

/* `tick` has come at `now`, compared wrap-safe. */
static int chan_tick_passed(uint32_t now, uint32_t tick) {
    return (int32_t)(now - tick) >= 0;
}

/* Put a request into the SQ when everything it needs is free: a CQ slot (one
 * is kept for the close acknowledgement), SQ room for its record, and for a
 * SLICE its slice. All or nothing: a request that is not admitted holds
 * nothing. `op` is the head of the queue `head`/`tail` and leaves it only when
 * admitted, so a corrupt SQ (which closes the channel) ends it with the rest
 * of the queue. Returns 1 when admitted, 0 when it must wait. A full SQ arms
 * the ring's wait for room (wasmos_ringbuf_arm_space), which the service
 * answers with a ring after its next drain. */
static int chan_try_admit(wasmos_sys_chan_t* chan, wasmos_sys_chan_op_t** head,
                          wasmos_sys_chan_op_t** tail, wasmos_sys_chan_op_t* op) {
    if (chan->outstanding + 1u >= chan->params.cq_entries) {
        return 0;
    }
    uint32_t need = 4u + WASMOS_CHAN_REQUEST_BYTES + op->length;
    int32_t room = wasmos_ringbuf_space(&chan->sq, 1u);
    if (room < 0) {
        chan_close_internal(chan, WASMOS_ERR_CHAN_PROTOCOL);
        return 0;
    }
    if ((uint32_t)room < need) {
        /* Armed on every attempt that finds too little room: a wake answers
         * the wait, so one still short after it needs a new one (arming twice
         * before an answer is one wait). */
        room = (int32_t)wasmos_ringbuf_arm_space(&chan->sq);
        if ((uint32_t)room < need) {
            return 0;
        }
    }
    if (op->target == WASMOS_CHAN_RESULT_SLICE) {
        if (chan_holes_reserve(chan) != 0) {
            return 0;
        }
        if (!chan_slice_alloc(chan, op->result_max, &op->result_offset)) {
            return 0;
        }
    }
    op->token = chan_next_token(chan);
    wasmos_chan_request_t hdr;
    hdr.token = op->token;
    hdr.opcode = op->opcode;
    hdr.length = op->length;
    hdr.result_target = op->target;
    hdr.result_max = op->result_max;
    hdr.result_buffer_id = op->target == WASMOS_CHAN_RESULT_ATTACHED ? op->result_buffer_id : 0u;
    hdr.result_offset = op->target == WASMOS_CHAN_RESULT_INLINE ? 0u : op->result_offset;
    /* The payload was copied at submit behind a 28-byte gap for this header,
     * so the record is stored with one call. */
    CHAN_MEMCPY(op->payload, &hdr, sizeof(hdr));
    int32_t rc = wasmos_ringbuf_write_record_deferred(
        &chan->sq, op->payload, WASMOS_CHAN_REQUEST_BYTES + op->length);
    if (rc < 0) {
        if (op->target == WASMOS_CHAN_RESULT_SLICE) {
            chan_slice_free(chan, op->result_offset, op->result_max);
        }
        return 0;
    }
    chan_op_free_payload(op);
    chan->unflushed = 1;
    chan->outstanding++;
    chan_q_remove(head, tail, op);
    op->state = WASMOS_SYS_CHAN_OP_ADMITTED;
    chan_admitted_push(chan, op);
    return 1;
}

/* Admit from the head of the general queue while it can, then from the head
 * of the slice queue: a request that needs no result space never waits behind
 * one that does. */
static void chan_admit(wasmos_sys_chan_t* chan) {
    int progress = 1;
    while (progress && chan->state == WASMOS_SYS_CHAN_OPEN) {
        progress = 0;
        while (chan->wait_head && chan->state == WASMOS_SYS_CHAN_OPEN) {
            if (!chan_try_admit(chan, &chan->wait_head, &chan->wait_tail, chan->wait_head)) {
                break;
            }
            progress = 1;
        }
        while (chan->slice_head && chan->state == WASMOS_SYS_CHAN_OPEN) {
            if (!chan_try_admit(chan, &chan->slice_head, &chan->slice_tail, chan->slice_head)) {
                break;
            }
            progress = 1;
        }
    }
}

void wasmos_sys_chan_flush(wasmos_sys_chan_t* chan) {
    if (!chan || (chan->state != WASMOS_SYS_CHAN_OPEN && chan->state != WASMOS_SYS_CHAN_CLOSING)) {
        return;
    }
    if (chan->close_owed) {
        wasmos_chan_request_t close;
        CHAN_MEMSET(&close, 0, sizeof(close));
        close.opcode = WASMOS_CHAN_CLOSE;
        if (wasmos_ringbuf_write_record_deferred(&chan->sq, &close, sizeof(close)) >= 0) {
            chan->close_owed = 0;
            chan->unflushed = 1;
        } else {
            (void)wasmos_ringbuf_arm_space(&chan->sq);
        }
    }
    /* CQ read before SQ write: a slot counts as free for a new admission only
     * once its read is published, so every request the service sees was
     * admitted against a CQ read at least as new as the one it then loads. */
    if (chan->cq_consumed) {
        wasmos_ringbuf_publish_read(&chan->cq);
        chan->cq_consumed = 0;
    }
    if (chan->unflushed) {
        wasmos_ringbuf_publish(&chan->sq);
        chan->unflushed = 0;
        (void)chan->cl->kops->notify(chan->cl->k, chan->service_doorbell);
    }
}

/* Copy the payload behind a 28-byte gap for the record header (chan_try_admit)
 * and queue the request in its class's queue. */
static int32_t chan_enqueue(wasmos_sys_chan_t* chan, wasmos_sys_chan_op_t* op, const void* payload,
                            uint32_t length) {
    op->payload = malloc(WASMOS_CHAN_REQUEST_BYTES + (size_t)length);
    if (!op->payload) {
        return WASMOS_NOMEM;
    }
    if (length) {
        CHAN_MEMCPY(op->payload + WASMOS_CHAN_REQUEST_BYTES, payload, length);
    }
    op->length = length;
    if (op->target == WASMOS_CHAN_RESULT_SLICE) {
        op->state = WASMOS_SYS_CHAN_OP_WAIT_SLICE;
        chan_q_push(&chan->slice_head, &chan->slice_tail, op);
    } else {
        op->state = WASMOS_SYS_CHAN_OP_WAIT;
        chan_q_push(&chan->wait_head, &chan->wait_tail, op);
    }
    return 0;
}

/* The library's op for one submission, and the caller's record as its view
 * when there is one. */
static wasmos_sys_chan_op_t* chan_op_prepare(wasmos_sys_chan_t* chan, wasmos_sys_chan_op_t* view,
                                             uint32_t opcode, wasmos_sys_chan_cb cb, void* user,
                                             uint32_t flags) {
    wasmos_sys_chan_op_t* op = malloc(sizeof(*op));
    if (!op) {
        return 0;
    }
    CHAN_MEMSET(op, 0, sizeof(*op));
    op->chan = chan;
    op->opcode = opcode;
    op->cb = cb;
    op->user = user;
    op->flags = (uint8_t)flags;
    if (view) {
        CHAN_MEMSET(view, 0, sizeof(*view));
        view->is_view = 1;
        view->chan = chan;
        view->opcode = opcode;
        view->state = WASMOS_SYS_CHAN_OP_WAIT;
        view->peer = op;
        op->peer = view;
    }
    return op;
}

/* A submission refused before it was queued: nothing refers to its op. */
static void chan_op_discard(wasmos_sys_chan_op_t* op) {
    if (op->peer) {
        op->peer->peer = 0;
        op->peer->state = WASMOS_SYS_CHAN_OP_FREE;
    }
    chan_op_free(op);
}

static void chan_submitted(wasmos_sys_chan_t* chan, uint32_t flags) {
    chan_admit(chan);
    if ((flags & WASMOS_SYS_CHAN_NO_RING) == 0u) {
        wasmos_sys_chan_flush(chan);
    }
}

/* TODO(#1210): on a loop-form channel a callback-form submission's deadline
 * does not re-arm the loop's deadline timer, so its timeout_ms expires only at
 * a poll something else causes and does not bound the loop's park. */
int32_t wasmos_sys_chan_submit_cb(wasmos_sys_chan_t* chan, wasmos_sys_chan_op_t* op,
                                  uint32_t opcode, const void* payload, uint32_t length,
                                  uint32_t result_max, int32_t timeout_ms, uint32_t flags,
                                  wasmos_sys_chan_cb cb, void* user) {
    if (!chan || (length && !payload)) {
        return WASMOS_INVAL;
    }
    if (chan->state != WASMOS_SYS_CHAN_OPEN) {
        return WASMOS_ERR_CHAN_CLOSED;
    }
    if (length > chan->params.max_request) {
        return WASMOS_ERR_CHAN_NO_CAPACITY;
    }
    uint32_t target = WASMOS_CHAN_RESULT_INLINE;
    if (result_max > chan->params.inline_bytes) {
        if (chan->params.result_bytes == 0u || result_max > chan->params.result_bytes ||
            (chan->params.result_chunk != 0u && result_max > chan->params.result_chunk)) {
            return WASMOS_ERR_CHAN_NO_CAPACITY;
        }
        target = WASMOS_CHAN_RESULT_SLICE;
    }
    op = chan_op_prepare(chan, op, opcode, cb, user, flags);
    if (!op) {
        return WASMOS_NOMEM;
    }
    op->target = target;
    op->result_max = target == WASMOS_CHAN_RESULT_SLICE && chan->params.result_chunk != 0u
                         ? chan->params.result_chunk
                         : result_max;
    op->has_deadline = (uint8_t)chan_deadline(chan->cl, timeout_ms, &op->deadline_tick);
    int32_t rc = chan_enqueue(chan, op, payload, length);
    if (rc != 0) {
        chan_op_discard(op);
        return rc;
    }
    chan_submitted(chan, flags);
    return 0;
}

int32_t wasmos_sys_chan_submit_to_cb(wasmos_sys_chan_t* chan, wasmos_sys_chan_op_t* op,
                                     uint32_t opcode, const void* payload, uint32_t length,
                                     const wasmos_sys_chan_target_t* target, int32_t timeout_ms,
                                     uint32_t flags, wasmos_sys_chan_cb cb, void* user) {
    if (!chan || !target || (length && !payload)) {
        return WASMOS_INVAL;
    }
    if (chan->state != WASMOS_SYS_CHAN_OPEN) {
        return WASMOS_ERR_CHAN_CLOSED;
    }
    if (length > chan->params.max_request) {
        return WASMOS_ERR_CHAN_NO_CAPACITY;
    }
    wasmos_sys_chan_client_t* cl = chan->cl;
    uint32_t rights = target->rights ? target->rights : WASMOS_SYS_CHAN_WRITE;
    /* An INPUT target (READ alone) is read by the service, so it is lent
     * whatever its size and never receives a result. */
    int input = (rights & WASMOS_SYS_CHAN_WRITE) == 0u;
    int lend = input || target->capacity > chan->params.inline_bytes;
    wasmos_sys_chan_att_t* att = 0;
    int32_t rc = 0;
    /* The submission's reference: the library takes it here and drops it when
     * the request ends, before the end is reported. */
    if (target->upstream_borrow != 0u) {
        /* An INLINE result is copied into the range by the library through
         * the caller's own borrow, so the service is lent nothing for it. */
        att = chan_att_get_lent(
            chan, target->buffer_id, target->lender, target->upstream_borrow, rights, lend, &rc);
        if (!att) {
            return rc;
        }
    } else {
        att = chan_att_find(cl, chan->service_ep, target->buffer_id, 0u);
        if (!att || att->refs == 0u || (rights & ~att->rights) != 0u) {
            return WASMOS_ERR_CHAN_NOT_ATTACHED;
        }
        att->refs++;
    }
    rc = chan_att_take_range(att, target->offset, target->capacity);
    if (rc != 0) {
        (void)chan_att_unref(cl, att);
        return rc;
    }
    op = chan_op_prepare(chan, op, opcode, cb, user, flags);
    if (!op) {
        chan_att_drop_range(att, target->offset, target->capacity);
        (void)chan_att_unref(cl, att);
        return WASMOS_NOMEM;
    }
    op->att = att;
    op->range_offset = target->offset;
    op->range_capacity = target->capacity;
    op->result_max = target->capacity;
    op->result_buffer_id = target->buffer_id;
    if (input) {
        /* The service finds the buffer in the payload and checks its own
         * borrow of it; the request names no result target. */
        op->target = WASMOS_CHAN_RESULT_INLINE;
        op->result_max = 0u;
        op->input_range = 1;
    } else if (target->capacity <= chan->params.inline_bytes) {
        /* The service refuses ATTACHED at or below inline_bytes: the result
         * rides inline and the library copies it into the range. */
        op->target = WASMOS_CHAN_RESULT_INLINE;
        op->copy_to_range = 1;
    } else {
        op->target = WASMOS_CHAN_RESULT_ATTACHED;
        op->result_offset = target->offset;
    }
    op->has_deadline = (uint8_t)chan_deadline(cl, timeout_ms, &op->deadline_tick);
    rc = chan_enqueue(chan, op, payload, length);
    if (rc != 0) {
        chan_op_release_range(chan, op);
        chan_op_discard(op);
        return rc;
    }
    chan_submitted(chan, flags);
    return 0;
}

/* End a request early with `status` (CANCELLED or TIMEOUT): a waiting one is
 * removed; an admitted one keeps its token, slot and slice until the late
 * completion (doc 33 §"Deadlines and cancellation"). An INLINE or SLICE
 * request ends now; an ATTACHED one when the service can no longer write its
 * range. */
static void chan_op_abort(wasmos_sys_chan_op_t* op, int32_t status) {
    if (op->ended || op->end_pending) {
        return;
    }
    op->has_deadline = 0;
    wasmos_sys_chan_t* chan = op->chan;
    if (op->state == WASMOS_SYS_CHAN_OP_WAIT) {
        chan_q_remove(&chan->wait_head, &chan->wait_tail, op);
        op->state = WASMOS_SYS_CHAN_OP_FREE;
        chan_op_release_range(chan, op);
        chan_op_end(op, status);
        return;
    }
    if (op->state == WASMOS_SYS_CHAN_OP_WAIT_SLICE) {
        chan_q_remove(&chan->slice_head, &chan->slice_tail, op);
        op->state = WASMOS_SYS_CHAN_OP_FREE;
        chan_op_end(op, status);
        return;
    }
    if (op->state != WASMOS_SYS_CHAN_OP_ADMITTED) {
        return;
    }
    if (chan_op_range_live(op)) {
        /* The service may still touch the range: the end is reported when it
         * no longer can. */
        op->end_pending = 1;
        op->end_status = status;
        return;
    }
    /* INLINE and SLICE results go to library memory, so the end is reported
     * now. A range an INLINE request was to be copied into is no longer
     * touched. */
    chan_op_release_range(chan, op);
    chan_op_end(op, status);
}

void wasmos_sys_chan_cancel(wasmos_sys_chan_op_t* op) {
    if (op && op->is_view) {
        op = op->peer; /* NULL once the request has ended */
    }
    if (op) {
        chan_op_abort(op, WASMOS_ERR_CHAN_CANCELLED);
    }
}

void wasmos_sys_chan_release_result(wasmos_sys_chan_t* chan, wasmos_sys_chan_op_t* op) {
    if (!op) {
        return;
    }
    if (op->is_view) {
        wasmos_sys_chan_op_t* held = op->peer;
        op->peer = 0;
        if (held) {
            held->peer = 0;
            wasmos_sys_chan_release_result(chan, held);
        }
        free(op->inline_copy);
        op->inline_copy = 0;
        op->result = 0;
        op->holds_slice = 0;
        return;
    }
    if (op->holds_slice) {
        op->holds_slice = 0;
        chan_slice_free(chan, op->result_offset, op->result_max);
        chan->done_slices--;
        if (chan->state == WASMOS_SYS_CHAN_CLOSED && chan->done_slices == 0u && chan->res_id) {
            chan->cl->kops->release(chan->cl->k, chan->res_id);
            chan->res_id = 0;
            chan->res_base = 0;
            free(chan->holes);
            chan->holes = 0;
        }
    }
    if (op->ended && op->state != WASMOS_SYS_CHAN_OP_ADMITTED && !op->in_callback) {
        chan_op_free(op);
    }
}

/* ===================================================================== */
/* Client: open, close, teardown                                         */
/* ===================================================================== */

/* Another channel to the same service still uses the ring grant. A closed
 * channel left on the list (its expired close waiting for the hangup) does
 * not: it released its rings. */
static int chan_service_shared(const wasmos_sys_chan_t* chan) {
    for (const wasmos_sys_chan_t* c = chan->cl->chans; c; c = c->next) {
        if (c != chan && c->service_ep == chan->service_ep && c->state != WASMOS_SYS_CHAN_CLOSED) {
            return 1;
        }
    }
    return 0;
}

static void chan_unlink(wasmos_sys_chan_t* chan) {
    wasmos_sys_chan_client_t* cl = chan->cl;
    for (wasmos_sys_chan_t** link = &cl->chans; *link; link = &(*link)->next) {
        if (*link == chan) {
            *link = chan->next;
            cl->list_gen++;
            break;
        }
    }
    chan->next = 0;
}

/* Release the library's buffers (revoking every borrow of them) and the
 * service's ring grant unless another channel to it remains. The result
 * buffer and its hole list stay while a DONE slice is held: they are released
 * with the last one. */
static void chan_release_buffers(wasmos_sys_chan_t* chan) {
    wasmos_sys_chan_client_t* cl = chan->cl;
    if (chan->desc_id) {
        cl->kops->release(cl->k, chan->desc_id);
        chan->desc_id = 0;
    }
    if (chan->sq_id) {
        cl->kops->release(cl->k, chan->sq_id);
        chan->sq_id = 0;
    }
    if (chan->cq_id) {
        cl->kops->release(cl->k, chan->cq_id);
        chan->cq_id = 0;
    }
    if (chan->res_id && chan->done_slices == 0u) {
        cl->kops->release(cl->k, chan->res_id);
        chan->res_id = 0;
        chan->res_base = 0;
        free(chan->holes);
        chan->holes = 0;
    } else if (chan->res_id && chan->res_borrow) {
        (void)cl->kops->unborrow(cl->k, chan->res_borrow);
    }
    chan->res_borrow = 0;
    chan->sq_base = chan->cq_base = chan->desc_base = 0;
    if (!chan_service_shared(chan)) {
        int32_t owner = cl->kops->endpoint_owner(cl->k, chan->service_ep);
        if (owner > 0) {
            (void)cl->kops->revoke(cl->k, cl->doorbell, (uint32_t)owner);
        }
    }
    free(chan->slot_copy);
    chan->slot_copy = 0;
    free(chan->chunk_map);
    chan->chunk_map = 0;
}

/* The service can no longer write anything of this channel's (its close
 * acknowledgement or its end arrived): end every request still admitted --
 * an ATTACHED one now that its range is safe -- give back every range and
 * release the buffers. Runs the close callback last; the caller may reuse the
 * channel's memory from it, so nothing touches the channel afterwards. */
static void chan_finish(wasmos_sys_chan_t* chan, int32_t op_status, int32_t close_status) {
    /* Past OPEN before the first callback: a submission from one of them is
     * refused (WASMOS_ERR_CHAN_CLOSED), so the queues below only shrink. */
    if (chan->state == WASMOS_SYS_CHAN_OPEN) {
        chan->state = WASMOS_SYS_CHAN_CLOSING;
    }
    while (chan->admitted) {
        wasmos_sys_chan_op_t* op = chan->admitted;
        chan_op_unadmit(chan, op, 0);
        chan_op_release_range(chan, op);
        if (op->ended) {
            chan_op_drop_ended(op);
            continue;
        }
        chan_op_end(op, op->end_pending ? op->end_status : op_status);
    }
    while (chan->wait_head) {
        wasmos_sys_chan_op_t* op = chan->wait_head;
        chan_q_remove(&chan->wait_head, &chan->wait_tail, op);
        op->state = WASMOS_SYS_CHAN_OP_FREE;
        chan_op_release_range(chan, op);
        chan_op_end(op, op_status);
    }
    while (chan->slice_head) {
        wasmos_sys_chan_op_t* op = chan->slice_head;
        chan_q_remove(&chan->slice_head, &chan->slice_tail, op);
        op->state = WASMOS_SYS_CHAN_OP_FREE;
        chan_op_end(op, op_status);
    }
    chan_release_buffers(chan);
    chan_unlink(chan);
    chan->state = WASMOS_SYS_CHAN_CLOSED;
    if (close_status != 0 || chan->status == 0) {
        chan->status = close_status ? close_status : WASMOS_ERR_CHAN_CLOSED;
    }
    wasmos_sys_chan_status_cb cb = chan->on_closed;
    void* user = chan->closed_user;
    chan->on_closed = 0;
    if (cb) {
        cb(user, close_status);
    }
}

/* Start closing: queue the close record, end every outstanding request with
 * `status` now -- an ATTACHED one when its range is safe -- and remove the
 * backlog. Every reservation stays until the acknowledgement or the hangup. */
static void chan_close_internal(wasmos_sys_chan_t* chan, int32_t status) {
    if (chan->state != WASMOS_SYS_CHAN_OPEN) {
        return;
    }
    chan->state = WASMOS_SYS_CHAN_CLOSING;
    chan->status = status;
    while (chan->wait_head) {
        wasmos_sys_chan_op_t* op = chan->wait_head;
        chan_q_remove(&chan->wait_head, &chan->wait_tail, op);
        op->state = WASMOS_SYS_CHAN_OP_FREE;
        chan_op_release_range(chan, op);
        chan_op_end(op, status);
    }
    while (chan->slice_head) {
        wasmos_sys_chan_op_t* op = chan->slice_head;
        chan_q_remove(&chan->slice_head, &chan->slice_tail, op);
        op->state = WASMOS_SYS_CHAN_OP_FREE;
        chan_op_end(op, status);
    }
    for (wasmos_sys_chan_op_t* op = chan->admitted; op; op = op->next) {
        if (op->ended || op->end_pending) {
            continue;
        }
        if (chan_op_range_live(op)) {
            op->end_pending = 1;
            op->end_status = status;
        }
    }
    wasmos_sys_chan_op_t* op = chan->admitted;
    while (op) {
        wasmos_sys_chan_op_t* next = op->next;
        if (!op->ended && !op->end_pending) {
            chan_op_release_range(chan, op);
            chan_op_end(op, status);
        }
        op = next;
    }
    chan->close_owed = 1;
    wasmos_sys_chan_flush(chan);
}

int32_t wasmos_sys_chan_close_cb(wasmos_sys_chan_t* chan, int32_t timeout_ms,
                                 wasmos_sys_chan_status_cb on_closed, void* user) {
    if (!chan || chan->state != WASMOS_SYS_CHAN_OPEN) {
        return WASMOS_ERR_CHAN_CLOSED;
    }
    chan->on_closed = on_closed;
    chan->closed_user = user;
    chan->has_deadline = (uint8_t)chan_deadline(chan->cl, timeout_ms, &chan->deadline_tick);
    chan_close_internal(chan, WASMOS_ERR_CHAN_CLOSED);
    return 0;
}

/* The close's deadline passed with no acknowledgement: release the library's
 * own buffers -- revoking every borrow of them, so the service writes there no
 * more -- and give back every request's token, slot and slice. A request with
 * an ATTACHED target keeps its range, since the service may still write it:
 * it ends at the service's hangup, and the channel stays on the client's list
 * until then (doc 33 §"Closing"). */
static void chan_close_expired(wasmos_sys_chan_t* chan) {
    chan->has_deadline = 0;
    wasmos_sys_chan_op_t* op = chan->admitted;
    while (op) {
        wasmos_sys_chan_op_t* next = op->next;
        if (!chan_op_range_live(op)) {
            chan_op_unadmit(chan, op, 0);
            chan_op_release_range(chan, op);
            if (op->ended) {
                chan_op_drop_ended(op);
            } else {
                chan_op_end(op, chan->status);
            }
        }
        op = next;
    }
    chan_release_buffers(chan);
    chan->state = WASMOS_SYS_CHAN_CLOSED;
    if (!chan->admitted) {
        chan_unlink(chan);
    }
    wasmos_sys_chan_status_cb cb = chan->on_closed;
    void* user = chan->closed_user;
    chan->on_closed = 0;
    if (cb) {
        cb(user, WASMOS_TIMEOUT);
    }
}

/* An open that did not complete: release everything it made, then report. */
static void chan_open_failed(wasmos_sys_chan_t* chan, int32_t status) {
    chan_release_buffers(chan);
    if (chan->res_id) {
        chan->cl->kops->release(chan->cl->k, chan->res_id);
        chan->res_id = 0;
    }
    free(chan->holes);
    chan->holes = 0;
    chan_unlink(chan);
    chan->state = WASMOS_SYS_CHAN_CLOSED;
    chan->status = status;
    wasmos_sys_chan_status_cb cb = chan->on_open;
    chan->on_open = 0;
    if (cb) {
        cb(chan->open_user, status);
    }
}

static int32_t chan_resolve_params(const wasmos_sys_chan_params_t* in,
                                   wasmos_sys_chan_params_t* out) {
    wasmos_sys_chan_params_t p;
    CHAN_MEMSET(&p, 0, sizeof(p));
    if (in) {
        p = *in;
    }
    if (p.sq_bytes == 0u) {
        p.sq_bytes = WASMOS_CHAN_DEFAULT_SQ_BYTES;
    }
    if (p.cq_entries == 0u) {
        p.cq_entries = WASMOS_CHAN_DEFAULT_CQ_ENTRIES;
    }
    if (p.inline_bytes == 0u) {
        p.inline_bytes = WASMOS_CHAN_DEFAULT_INLINE_BYTES;
    } else if (p.inline_bytes == WASMOS_SYS_CHAN_STATUS_ONLY) {
        p.inline_bytes = 0u;
    }
    if (p.max_request == 0u) {
        p.max_request = WASMOS_CHAN_DEFAULT_MAX_REQUEST;
    }
    if (!chan_sizes_fit(p.sq_bytes, p.cq_entries, p.inline_bytes, p.max_request)) {
        return WASMOS_ERR_CHAN_BAD_OPEN;
    }
    if (p.result_chunk != 0u &&
        (p.result_bytes < p.result_chunk || p.result_chunk <= p.inline_bytes)) {
        return WASMOS_ERR_CHAN_BAD_OPEN;
    }
    *out = p;
    return 0;
}

static int32_t chan_acquire(wasmos_sys_chan_client_t* cl, uint32_t size, uint32_t* out_id,
                            uint8_t** out_base, uint32_t* out_size) {
    void* base = 0;
    int32_t rc = cl->kops->acquire(cl->k, size, out_id, &base, out_size);
    if (rc < 0) {
        *out_id = 0;
        return rc;
    }
    *out_base = base;
    return 0;
}

int32_t wasmos_sys_chan_open_cb(wasmos_sys_chan_client_t* cl, wasmos_sys_chan_t* chan,
                                uint32_t service_ep, uint32_t protocol,
                                const wasmos_sys_chan_params_t* params, int32_t timeout_ms,
                                wasmos_sys_chan_status_cb on_open, void* user) {
    if (!cl || !chan) {
        return WASMOS_INVAL;
    }
    CHAN_MEMSET(chan, 0, sizeof(*chan));
    int32_t rc = chan_resolve_params(params, &chan->params);
    if (rc != 0) {
        return rc;
    }
    chan->cl = cl;
    chan->has_deadline = (uint8_t)chan_deadline(cl, timeout_ms, &chan->deadline_tick);
    chan->service_ep = service_ep;
    chan->protocol = protocol;
    chan->slot_bytes = WASMOS_CHAN_COMPLETION_BYTES + chan->params.inline_bytes;
    chan->on_open = on_open;
    chan->open_user = user;
    chan->state = WASMOS_SYS_CHAN_OPENING;
    chan->next = cl->chans;
    cl->chans = chan;

    const uint32_t rw = WASMOS_SYS_CHAN_READ | WASMOS_SYS_CHAN_WRITE;
    const wasmos_sys_chan_params_t* p = &chan->params;
    chan->slot_copy = malloc(chan->slot_bytes);
    if (!chan->slot_copy) {
        rc = WASMOS_NOMEM;
        goto fail;
    }
    if (p->result_chunk != 0u) {
        chan->chunk_count = p->result_bytes / p->result_chunk;
        chan->chunk_map = calloc((chan->chunk_count + 31u) / 32u, sizeof(uint32_t));
        if (!chan->chunk_map) {
            rc = WASMOS_NOMEM;
            goto fail;
        }
    } else if (p->result_bytes != 0u) {
        chan->holes = malloc(8u * sizeof(chan->holes[0]));
        if (!chan->holes) {
            rc = WASMOS_NOMEM;
            goto fail;
        }
        chan->hole_cap = 8u;
        chan->hole_count = 1u;
        chan->holes[0].offset = 0u;
        chan->holes[0].length = p->result_bytes;
    }
    /* 1. The service may ring this client's doorbell. */
    rc = cl->kops->grant(cl->k, cl->doorbell, service_ep);
    if (rc < 0) {
        goto fail;
    }
    /* 2. The rings and the result buffer, initialised and lent. */
    rc = chan_acquire(
        cl, WASMOS_RINGBUF_HDR_BYTES + p->sq_bytes, &chan->sq_id, &chan->sq_base, &chan->sq_size);
    if (rc < 0) {
        goto fail;
    }
    rc = chan_acquire(cl,
                      (uint32_t)chan_cq_object_bytes(p->cq_entries, p->inline_bytes),
                      &chan->cq_id,
                      &chan->cq_base,
                      &chan->cq_size);
    if (rc < 0) {
        goto fail;
    }
    if (p->result_bytes != 0u) {
        rc = chan_acquire(cl, p->result_bytes, &chan->res_id, &chan->res_base, &chan->res_size);
        if (rc < 0) {
            goto fail;
        }
    }
    rc = chan_acquire(
        cl, WASMOS_CHAN_OPEN_BYTES, &chan->desc_id, &chan->desc_base, &chan->desc_size);
    if (rc < 0) {
        goto fail;
    }
    if (wasmos_ringbuf_init(&chan->sq, chan->sq_base, chan->sq_size, p->sq_bytes) != 0 ||
        wasmos_ringbuf_init(&chan->cq, chan->cq_base, chan->cq_size, p->cq_entries) != 0) {
        rc = WASMOS_ERR_CHAN_BAD_OPEN;
        goto fail;
    }
    rc = cl->kops->borrow(cl->k, service_ep, chan->sq_id, rw);
    if (rc < 0) {
        goto fail;
    }
    chan->sq_borrow = (uint32_t)rc;
    rc = cl->kops->borrow(cl->k, service_ep, chan->cq_id, rw);
    if (rc < 0) {
        goto fail;
    }
    chan->cq_borrow = (uint32_t)rc;
    if (chan->res_id) {
        rc = cl->kops->borrow(cl->k, service_ep, chan->res_id, WASMOS_SYS_CHAN_WRITE);
        if (rc < 0) {
            goto fail;
        }
        chan->res_borrow = (uint32_t)rc;
    }
    /* 3. The service's end arrives as a hangup. */
    rc = cl->kops->peer_await(cl->k, cl->hangup_endpoint, service_ep);
    if (rc < 0) {
        goto fail;
    }
    /* 4. The descriptor, lent with OFFER: the kernel tells the service. */
    wasmos_chan_open_t d;
    CHAN_MEMSET(&d, 0, sizeof(d));
    d.magic = WASMOS_CHAN_OPEN_MAGIC;
    d.version = (uint16_t)WASMOS_CHAN_OPEN_VERSION;
    d.bytes = (uint16_t)WASMOS_CHAN_OPEN_BYTES;
    d.protocol = protocol;
    d.sq_buffer_id = chan->sq_id;
    d.cq_buffer_id = chan->cq_id;
    d.result_buffer_id = chan->res_id;
    d.sq_bytes = p->sq_bytes;
    d.cq_entries = p->cq_entries;
    d.inline_bytes = p->inline_bytes;
    d.max_request = p->max_request;
    d.result_bytes = p->result_bytes;
    d.client_doorbell = cl->doorbell;
    d.status = WASMOS_ERR_CHAN_PENDING;
    CHAN_MEMCPY(chan->desc_base, &d, sizeof(d));
    rc = cl->kops->borrow(cl->k, service_ep, chan->desc_id, rw | WASMOS_SYS_CHAN_OFFER);
    if (rc < 0) {
        goto fail;
    }
    chan->desc_borrow = (uint32_t)rc;
    return 0;

fail:
    chan->on_open = 0;
    chan_open_failed(chan, rc);
    return rc;
}

/* An opening channel's descriptor answered: take the service's doorbell, or
 * fail the open with the code it wrote. The descriptor is released either
 * way; the service keeps nothing of it. */
static void chan_check_open(wasmos_sys_chan_t* chan) {
    /* The status word is 4-aligned (offset 48 of an object the library
     * acquired) and stored last by the service: an acquire load of it orders
     * every response field before it. */
    const int32_t* status_word =
        (const int32_t*)(void*)(chan->desc_base + offsetof(wasmos_chan_open_t, status));
    int32_t status = __atomic_load_n(status_word, __ATOMIC_ACQUIRE);
    if (status == WASMOS_ERR_CHAN_PENDING) {
        return;
    }
    CHAN_MEMCPY(&chan->answer, chan->desc_base, sizeof(chan->answer));
    chan->answer.status = status;
    if (status > 0) {
        status = WASMOS_ERR_CHAN_PROTOCOL;
    }
    if (status != 0) {
        chan_open_failed(chan, status);
        return;
    }
    chan->service_doorbell = chan->answer.service_doorbell;
    chan->cl->kops->release(chan->cl->k, chan->desc_id);
    chan->desc_id = 0;
    chan->desc_base = 0;
    chan->state = WASMOS_SYS_CHAN_OPEN;
    chan->status = 0;
    chan->has_deadline = 0;
    wasmos_sys_chan_status_cb cb = chan->on_open;
    chan->on_open = 0;
    if (cb) {
        cb(chan->open_user, 0);
    }
}

/* Deliver one validated completion to its request. */
static void chan_deliver(wasmos_sys_chan_t* chan, wasmos_sys_chan_op_t* op,
                         const wasmos_chan_completion_t* c, const uint8_t* inline_bytes) {
    int keep_slice = !op->ended && !op->end_pending && op->target == WASMOS_CHAN_RESULT_SLICE &&
                     c->result_length != 0u;
    chan_op_unadmit(chan, op, keep_slice);
    if (op->ended) {
        chan_op_release_range(chan, op);
        chan_op_drop_ended(op);
        return;
    }
    op->opcode = c->opcode;
    for (int i = 0; i < 4; ++i) {
        op->reply[i] = c->reply[i];
    }
    op->result_length = c->result_length;
    if (op->end_pending) {
        op->result_length = 0u;
        chan_op_release_range(chan, op);
        chan_op_end(op, op->end_status);
        return;
    }
    if (op->target == WASMOS_CHAN_RESULT_INLINE && c->result_length != 0u) {
        if (op->copy_to_range && op->att) {
            int32_t rc = chan->cl->kops->write(chan->cl->k,
                                               op->att->buffer_id,
                                               op->att->upstream,
                                               op->range_offset,
                                               inline_bytes,
                                               c->result_length);
            if (rc < 0 && c->status == 0) {
                op->result_length = 0u;
                chan_op_release_range(chan, op);
                chan_op_end(op, rc);
                return;
            }
        } else {
            op->inline_copy = malloc(c->result_length);
            if (op->inline_copy) {
                CHAN_MEMCPY(op->inline_copy, inline_bytes, c->result_length);
                op->result = op->inline_copy;
            } else if (c->status == 0) {
                op->result_length = 0u;
                chan_op_release_range(chan, op);
                chan_op_end(op, WASMOS_NOMEM);
                return;
            }
        }
    } else if (keep_slice) {
        op->holds_slice = 1;
        op->state = WASMOS_SYS_CHAN_OP_DONE;
        op->result = chan->res_base + op->result_offset;
        chan->done_slices++;
    }
    chan_op_release_range(chan, op);
    chan_op_end(op, c->status);
}

/* Consume every published completion. A completion is matched only by its
 * token among the outstanding requests; anything else -- a corrupt index, an
 * unknown token, a mismatched opcode, a positive status, a length over the
 * request's range, an acknowledgement before the close -- fails the
 * channel. */
static void chan_consume(wasmos_sys_chan_t* chan) {
    for (;;) {
        if (chan->state != WASMOS_SYS_CHAN_OPEN && chan->state != WASMOS_SYS_CHAN_CLOSING) {
            return;
        }
        int32_t avail = wasmos_ringbuf_avail(&chan->cq, 1u);
        if (avail < 0) {
            if (chan->state == WASMOS_SYS_CHAN_OPEN) {
                chan_close_internal(chan, WASMOS_ERR_CHAN_PROTOCOL);
            }
            return;
        }
        if (avail == 0) {
            return;
        }
        uint32_t slot = chan->cq.my_read & (chan->params.cq_entries - 1u);
        CHAN_MEMCPY(
            chan->slot_copy, chan->cq.data + (size_t)slot * chan->slot_bytes, chan->slot_bytes);
        (void)wasmos_ringbuf_consume(&chan->cq, 1u);
        chan->cq_consumed = 1;
        wasmos_chan_completion_t c;
        CHAN_MEMCPY(&c, chan->slot_copy, sizeof(c));
        if (c.token == 0u && c.opcode == WASMOS_CHAN_CLOSE) {
            if (chan->state == WASMOS_SYS_CHAN_CLOSING && chan->close_owed == 0u) {
                wasmos_ringbuf_publish_read(&chan->cq);
                chan->cq_consumed = 0;
                chan->closed_ack = 1;
                chan_finish(chan, chan->status, 0);
                return;
            }
            chan_close_internal(chan, WASMOS_ERR_CHAN_PROTOCOL);
            return;
        }
        wasmos_sys_chan_op_t* op = chan->admitted;
        while (op && op->token != c.token) {
            op = op->next;
        }
        if (!op || op->opcode != c.opcode || c.status > 0 || c.result_length > op->result_max ||
            (op->target == WASMOS_CHAN_RESULT_INLINE &&
             c.result_length > chan->params.inline_bytes)) {
            if (chan->state == WASMOS_SYS_CHAN_OPEN) {
                chan_close_internal(chan, WASMOS_ERR_CHAN_PROTOCOL);
            }
            return;
        }
        chan_deliver(chan, op, &c, chan->slot_copy + WASMOS_CHAN_COMPLETION_BYTES);
    }
}

/* ===================================================================== */
/* Client: core entry points                                             */
/* ===================================================================== */

int32_t wasmos_sys_chan_client_init_ops(wasmos_sys_chan_client_t* cl,
                                        const wasmos_sys_chan_kops_t* kops, void* k,
                                        uint32_t hangup_endpoint) {
    if (!cl || !kops) {
        return WASMOS_INVAL;
    }
    CHAN_MEMSET(cl, 0, sizeof(*cl));
    cl->kops = kops;
    cl->k = k;
    cl->hangup_endpoint = hangup_endpoint;
    int32_t bell = kops->notification_create(k);
    if (bell < 0) {
        return bell;
    }
    cl->doorbell = (uint32_t)bell;
    return 0;
}

int32_t wasmos_sys_chan_client_on_message(wasmos_sys_chan_client_t* cl,
                                          const wasmos_sys_chan_msg_t* msg) {
    if (!cl || !msg || msg->type != WASMOS_IPC_HANGUP || msg->arg0 == WASMOS_SYS_CHAN_NO_ENDPOINT) {
        return 0;
    }
    /* Completions the service published before it ended sit in the client's
     * own CQ: delivered first, so a request it answered ends with its answer
     * and only what is still outstanding fails with WASMOS_PEER_GONE. */
    for (wasmos_sys_chan_t* chan = cl->chans; chan;) {
        uint32_t gen = cl->list_gen;
        wasmos_sys_chan_t* next = chan->next;
        if (chan->service_ep == msg->arg0) {
            chan_consume(chan); /* OPEN or CLOSING only; a callback may change the list */
        }
        chan = gen == cl->list_gen ? next : cl->chans;
    }
    /* Every channel to the ended service: what it held is safe to reuse, since
     * its writer is gone. */
    for (;;) {
        wasmos_sys_chan_t* chan = cl->chans;
        while (chan && chan->service_ep != msg->arg0) {
            chan = chan->next;
        }
        if (!chan) {
            break;
        }
        if (chan->state == WASMOS_SYS_CHAN_OPENING) {
            chan_open_failed(chan, WASMOS_PEER_GONE);
        } else if (chan->state == WASMOS_SYS_CHAN_CLOSED) {
            /* A close that expired, its ATTACHED requests waiting for this. */
            chan_finish(chan, WASMOS_PEER_GONE, 0);
        } else {
            int closing = chan->state == WASMOS_SYS_CHAN_CLOSING;
            chan->status = closing ? chan->status : WASMOS_PEER_GONE;
            chan_finish(chan, WASMOS_PEER_GONE, closing ? 0 : WASMOS_PEER_GONE);
        }
    }
    /* Its borrows went with it: forget its attachments. A detach waiting for
     * one (an unborrow refused DMA_MAPPED) ends now, with WASMOS_PEER_GONE;
     * its callback may change the list, so the walk starts over after it. */
    for (;;) {
        wasmos_sys_chan_att_t* a = cl->atts;
        while (a && a->service_ep != msg->arg0) {
            a = a->next;
        }
        if (!a) {
            break;
        }
        wasmos_sys_chan_status_cb cb = a->on_detached;
        void* user = a->detached_user;
        chan_att_free(cl, a);
        if (cb) {
            cb(user, WASMOS_PEER_GONE);
        }
    }
    return 0;
}

/* Keep the earlier of *best and `tick`, both ahead of or at `now`. */
static void chan_deadline_min(uint32_t now, uint32_t tick, uint32_t* best, int* found) {
    if (!*found || (int32_t)((tick - now) - (*best - now)) < 0) {
        *best = tick;
        *found = 1;
    }
}

/* Whether chan_expire ends `op` of `chan` once its deadline passes: a
 * request of an OPEN or CLOSING channel that carries a deadline and has not
 * ended or been given its end. chan_client_any_deadline and
 * wasmos_sys_chan_client_next_deadline count exactly these, so a deadline the
 * client reports is one its next poll at or after that tick acts on. */
static int chan_op_expires(const wasmos_sys_chan_t* chan, const wasmos_sys_chan_op_t* op) {
    return (chan->state == WASMOS_SYS_CHAN_OPEN || chan->state == WASMOS_SYS_CHAN_CLOSING) &&
           op->has_deadline && !op->ended && !op->end_pending;
}

/* Whether any channel of the client, or any of their requests, carries a
 * deadline chan_expire acts on. A client with none reads no clock: a reading
 * is a host call, and a client polls every turn of its loop. */
static int chan_client_any_deadline(const wasmos_sys_chan_client_t* cl) {
    for (const wasmos_sys_chan_t* chan = cl->chans; chan; chan = chan->next) {
        if (chan->has_deadline) {
            return 1;
        }
        const wasmos_sys_chan_op_t* const lists[3] = {
            chan->admitted, chan->wait_head, chan->slice_head};
        for (int i = 0; i < 3; ++i) {
            for (const wasmos_sys_chan_op_t* op = lists[i]; op; op = op->next) {
                if (chan_op_expires(chan, op)) {
                    return 1;
                }
            }
        }
    }
    return 0;
}

/* End what has passed its deadline at `now`: the open, the close, and every
 * request (WASMOS_TIMEOUT). An op's callback may end the channel or change
 * the queues, so the scan starts over after each expiry. */
static void chan_expire(wasmos_sys_chan_t* chan, uint32_t now) {
    if (chan->has_deadline && chan_tick_passed(now, chan->deadline_tick)) {
        if (chan->state == WASMOS_SYS_CHAN_OPENING) {
            chan->has_deadline = 0;
            chan_open_failed(chan, WASMOS_TIMEOUT);
            return;
        }
        if (chan->state == WASMOS_SYS_CHAN_CLOSING) {
            chan_close_expired(chan);
            return;
        }
        chan->has_deadline = 0;
    }
    for (;;) {
        wasmos_sys_chan_op_t* due = 0;
        wasmos_sys_chan_op_t* const lists[3] = {chan->admitted, chan->wait_head, chan->slice_head};
        for (int i = 0; i < 3 && !due; ++i) {
            /* An op is freed only once it is on none of the lists (its state
             * names the one it is on), so each pass reads live ops only. */
            for (wasmos_sys_chan_op_t* op = lists[i]; op; op = op->next) {
                // NOLINTNEXTLINE(clang-analyzer-unix.Malloc)
                if (chan_op_expires(chan, op) && chan_tick_passed(now, op->deadline_tick)) {
                    due = op;
                    break;
                }
            }
        }
        if (!due) {
            return;
        }
        chan_op_abort(due, WASMOS_TIMEOUT);
    }
}

void wasmos_sys_chan_client_poll(wasmos_sys_chan_client_t* cl) {
    if (!cl) {
        return;
    }
    if (cl->polling) {
        cl->repoll = 1;
        return;
    }
    cl->polling = 1;
    do {
        cl->repoll = 0;
        (void)cl->kops->take(cl->k, cl->doorbell);
        /* At most one clock reading per pass, for every channel: a client
         * holds many channels (fs-manager one set per backend) and polls every
         * turn of its loop, and each reading is a host call. A pass with no
         * deadline anywhere reads none; a deadline that passes during the pass
         * expires at the next one. */
        const int timed = chan_client_any_deadline(cl);
        const uint32_t now = timed ? cl->kops->ticks(cl->k) : 0u;
        wasmos_sys_chan_t* chan = cl->chans;
        while (chan) {
            uint32_t gen = cl->list_gen;
            wasmos_sys_chan_t* next = chan->next;
            /* TODO(#1153): an open whose acceptance is already in the
             * descriptor expires here before chan_check_open reads it, and the
             * service keeps a channel the client forgot. */
            if (timed) {
                chan_expire(chan, now);
            }
            if (gen != cl->list_gen || chan->state == WASMOS_SYS_CHAN_CLOSED) {
                /* expired; the list may have changed */
            } else if (chan->state == WASMOS_SYS_CHAN_OPENING) {
                chan_check_open(chan);
            } else {
                chan_consume(chan);
                if (chan->state == WASMOS_SYS_CHAN_OPEN) {
                    chan_admit(chan);
                }
                if (chan->state == WASMOS_SYS_CHAN_OPEN || chan->state == WASMOS_SYS_CHAN_CLOSING) {
                    wasmos_sys_chan_flush(chan);
                }
            }
            /* A callback that closed a channel changed the list: start over;
             * each step above is idempotent. */
            chan = gen == cl->list_gen ? next : cl->chans;
        }
        chan_att_retry(cl);
    } while (cl->repoll);
    cl->polling = 0;
}

int32_t wasmos_sys_chan_client_next_deadline(const wasmos_sys_chan_client_t* cl,
                                             uint32_t* out_tick) {
    if (!cl || !out_tick) {
        return 0;
    }
    int found = 0;
    if (!chan_client_any_deadline(cl)) {
        *out_tick = 0;
        return 0;
    }
    uint32_t now = cl->kops->ticks(cl->k);
    uint32_t best = 0;
    for (const wasmos_sys_chan_t* chan = cl->chans; chan; chan = chan->next) {
        if (chan->has_deadline) {
            chan_deadline_min(now, chan->deadline_tick, &best, &found);
        }
        const wasmos_sys_chan_op_t* const lists[3] = {
            chan->admitted, chan->wait_head, chan->slice_head};
        for (int i = 0; i < 3; ++i) {
            for (const wasmos_sys_chan_op_t* op = lists[i]; op; op = op->next) {
                if (chan_op_expires(chan, op)) {
                    chan_deadline_min(now, op->deadline_tick, &best, &found);
                }
            }
        }
    }
    *out_tick = best;
    return found;
}

int32_t wasmos_sys_chan_attach_buffer(wasmos_sys_chan_t* chan, uint32_t buffer_id, uint32_t size,
                                      uint32_t rights) {
    if (!chan || chan->state != WASMOS_SYS_CHAN_OPEN || rights == 0u) {
        return chan && rights ? WASMOS_ERR_CHAN_CLOSED : WASMOS_INVAL;
    }
    wasmos_sys_chan_client_t* cl = chan->cl;
    wasmos_sys_chan_att_t* att = chan_att_find(cl, chan->service_ep, buffer_id, 0u);
    if (att) {
        if ((rights & ~att->rights) != 0u) {
            return WASMOS_ERR_XFER_BUFFER_RIGHTS_AMPLIFICATION;
        }
        chan_att_reuse(cl, att);
        att->caller_refs++;
        return 0;
    }
    int32_t borrow = cl->kops->borrow(cl->k, chan->service_ep, buffer_id, rights);
    if (borrow < 0) {
        return borrow;
    }
    att = chan_att_new(cl, chan->service_ep, buffer_id, 0u, 0u, (uint32_t)borrow, rights, size);
    if (!att) {
        (void)cl->kops->unborrow(cl->k, (uint32_t)borrow);
        return WASMOS_NOMEM;
    }
    att->refs = 1u;
    att->caller_refs = 1u;
    return 0;
}

int32_t wasmos_sys_chan_attach_lent(wasmos_sys_chan_t* chan, uint32_t buffer_id, uint32_t lender,
                                    uint32_t upstream_borrow, uint32_t rights) {
    if (!chan || rights == 0u || upstream_borrow == 0u) {
        return WASMOS_INVAL;
    }
    if (chan->state != WASMOS_SYS_CHAN_OPEN) {
        return WASMOS_ERR_CHAN_CLOSED;
    }
    int32_t rc = 0;
    wasmos_sys_chan_att_t* att =
        chan_att_get_lent(chan, buffer_id, lender, upstream_borrow, rights, 1, &rc);
    if (!att) {
        return rc;
    }
    att->caller_refs++;
    return 0;
}

/* The attachment a caller's detach names: its owned buffer, else a reborrowed
 * one it attached itself. */
static wasmos_sys_chan_att_t* chan_att_for_detach(wasmos_sys_chan_t* chan, uint32_t buffer_id) {
    wasmos_sys_chan_att_t* att = chan_att_find(chan->cl, chan->service_ep, buffer_id, 0u);
    if (att && att->caller_refs > 0u) {
        return att;
    }
    for (att = chan->cl->atts; att; att = att->next) {
        if (att->service_ep == chan->service_ep && att->buffer_id == buffer_id &&
            att->caller_refs > 0u) {
            return att;
        }
    }
    return 0;
}

int32_t wasmos_sys_chan_detach_now(wasmos_sys_chan_t* chan, uint32_t buffer_id) {
    if (!chan) {
        return WASMOS_INVAL;
    }
    wasmos_sys_chan_att_t* att = chan_att_for_detach(chan, buffer_id);
    if (!att) {
        return WASMOS_ERR_CHAN_NOT_ATTACHED;
    }
    att->caller_refs--;
    return chan_att_unref(chan->cl, att);
}

int32_t wasmos_sys_chan_detach_cb(wasmos_sys_chan_t* chan, uint32_t buffer_id,
                                  wasmos_sys_chan_status_cb cb, void* user) {
    if (!chan) {
        return WASMOS_INVAL;
    }
    wasmos_sys_chan_att_t* att = chan_att_for_detach(chan, buffer_id);
    if (!att) {
        return WASMOS_ERR_CHAN_NOT_ATTACHED;
    }
    att->caller_refs--;
    att->on_detached = cb;
    att->detached_user = user;
    (void)chan_att_unref(chan->cl, att);
    return 0;
}

/* ===================================================================== */
/* Service: handles                                                      */
/* ===================================================================== */

static wasmos_sys_chan_handle_t* svc_handle_get(const wasmos_sys_chan_service_t* svc,
                                                wasmos_sys_chan_req_ref_t ref) {
    if (ref.index >= svc->handle_cap) {
        return 0;
    }
    wasmos_sys_chan_handle_t* h = &svc->handles[ref.index];
    if (!h->in_use || h->generation != ref.generation) {
        return 0;
    }
    return h;
}

/* A free handle, growing the pool when none is left. Returns its index, or
 * -1 when the pool cannot grow. */
static int64_t svc_handle_alloc(wasmos_sys_chan_service_t* svc) {
    if (svc->free_handle >= svc->handle_cap) {
        uint32_t cap = svc->handle_cap ? svc->handle_cap * 2u : 16u;
        wasmos_sys_chan_handle_t* grown = realloc(svc->handles, (size_t)cap * sizeof(*grown));
        if (!grown) {
            return -1;
        }
        CHAN_MEMSET(grown + svc->handle_cap, 0, (size_t)(cap - svc->handle_cap) * sizeof(*grown));
        for (uint32_t i = svc->handle_cap; i < cap; ++i) {
            grown[i].next_free = i + 1u;
        }
        grown[cap - 1u].next_free = svc->free_handle == svc->handle_cap ? cap : svc->free_handle;
        svc->free_handle = svc->handle_cap;
        svc->handles = grown;
        svc->handle_cap = cap;
    }
    uint32_t index = svc->free_handle;
    svc->free_handle = svc->handles[index].next_free;
    svc->handles[index].in_use = 1;
    return index;
}

/* Free a handle: bump its generation so every reference to it goes stale. */
static void svc_handle_free(wasmos_sys_chan_service_t* svc, wasmos_sys_chan_handle_t* h) {
    uint32_t index = (uint32_t)(h - svc->handles);
    free(h->scratch);
    h->scratch = 0;
    h->in_use = 0;
    h->generation++;
    h->chan = 0;
    h->written = 0;
    h->next_free = svc->free_handle;
    svc->free_handle = index;
}

/* ===================================================================== */
/* Service: channels                                                     */
/* ===================================================================== */

/* Unmap a channel's SQ and CQ windows, once, and report it through on_unmap:
 * from here the channel holds no window and no place in limit_channels. Only
 * a channel on_open accepted reaches it. */
static void svc_unmap(wasmos_sys_chan_service_t* svc, wasmos_sys_chan_svc_chan_t* sc) {
    if (sc->unmapped) {
        return;
    }
    sc->unmapped = 1;
    if (sc->sq_base) {
        svc->kops->unmap_borrowed(svc->k, sc->sq_borrow);
    }
    if (sc->cq_base) {
        svc->kops->unmap_borrowed(svc->k, sc->cq_borrow);
    }
    sc->sq_base = 0;
    sc->cq_base = 0;
    if (svc->ops && svc->ops->on_unmap) {
        svc->ops->on_unmap(svc, sc, sc->context, svc->user);
    }
}

/* Write one completion slot and advance the private CQ write shadow. The
 * space check loads the client's CQ read afresh each time, so a client that
 * published a freed slot after the last check is never failed for a full CQ.
 * Returns 0, or -1 when the CQ is full or corrupt (the client broke the CQ
 * rule). */
static int svc_write_slot(wasmos_sys_chan_svc_chan_t* sc, uint32_t token, uint32_t opcode,
                          int32_t status, const uint32_t* reply, const void* inline_src,
                          uint32_t result_length) {
    if (wasmos_ringbuf_space(&sc->cq, 1u) <= 0) {
        return -1;
    }
    uint8_t* slot =
        sc->cq.data + (size_t)(sc->cq.my_write & (sc->cq_entries - 1u)) * sc->slot_bytes;
    wasmos_chan_completion_t c;
    c.token = token;
    c.opcode = opcode;
    c.status = status;
    c.result_length = result_length;
    for (int i = 0; i < 4; ++i) {
        c.reply[i] = reply ? reply[i] : 0u;
    }
    CHAN_MEMCPY(slot, &c, sizeof(c));
    if (inline_src && result_length) {
        CHAN_MEMCPY(slot + WASMOS_CHAN_COMPLETION_BYTES, inline_src, result_length);
    }
    (void)wasmos_ringbuf_produce(&sc->cq, 1u);
    sc->cq_dirty = 1;
    return 0;
}

static void svc_publish(wasmos_sys_chan_service_t* svc, wasmos_sys_chan_svc_chan_t* sc) {
    if (sc->unmapped) {
        sc->cq_dirty = 0;
        sc->ring_owed = 0;
        return;
    }
    if (sc->cq_dirty) {
        wasmos_ringbuf_publish(&sc->cq);
        sc->cq_dirty = 0;
        sc->ring_owed = 1;
    }
    if (sc->ring_owed) {
        sc->ring_owed = 0;
        (void)svc->kops->notify(svc->k, sc->client_doorbell);
    }
}

static int svc_context_has_chan(const wasmos_sys_chan_service_t* svc, uint32_t context,
                                const wasmos_sys_chan_svc_chan_t* except) {
    for (uint32_t i = 0; i < svc->chan_count; ++i) {
        const wasmos_sys_chan_svc_chan_t* sc = svc->chans[i];
        if (sc != except && !sc->dropped && sc->context == context) {
            return 1;
        }
    }
    return 0;
}

static void svc_remove(wasmos_sys_chan_service_t* svc, uint32_t index) {
    for (uint32_t j = index + 1u; j < svc->chan_count; ++j) {
        svc->chans[j - 1u] = svc->chans[j];
    }
    svc->chan_count--;
    if (svc->cursor > index) {
        svc->cursor--;
    }
    if (svc->chan_count == 0u || svc->cursor >= svc->chan_count) {
        svc->cursor = 0;
    }
}

/* A dropped channel with no handle left: acknowledge a close in the slot the
 * client kept for it, unmap, and -- outside a scan -- free it. */
static void svc_try_finish(wasmos_sys_chan_service_t* svc, wasmos_sys_chan_svc_chan_t* sc) {
    if (!sc->dropped || sc->handles != 0u) {
        return;
    }
    if (sc->closing && !sc->unmapped) {
        sc->closing = 0;
        if (svc_write_slot(sc, 0u, WASMOS_CHAN_CLOSE, 0, 0, 0, 0u) == 0) {
            svc_publish(svc, sc);
        }
    }
    svc_unmap(svc, sc);
    if (svc->in_scan || svc->drop_depth) {
        return;
    }
    for (uint32_t i = 0; i < svc->chan_count; ++i) {
        if (svc->chans[i] == sc) {
            svc_remove(svc, i);
            break;
        }
    }
    free(sc->record);
    free(sc);
}

static void svc_sweep(wasmos_sys_chan_service_t* svc);

/* Drop a channel: bump its generation (a later complete writes nothing),
 * report it once through on_drop, stop touching its mappings -- except the
 * CQ, for a close, until the acknowledgement -- and give back the client's
 * ring grant unless another channel of that client remains. */
static void svc_drop(wasmos_sys_chan_service_t* svc, wasmos_sys_chan_svc_chan_t* sc, int close) {
    if (sc->dropped) {
        return;
    }
    sc->dropped = 1;
    sc->closing = (uint8_t)close;
    sc->generation++;
    if (!close) {
        svc_unmap(svc, sc);
    }
    if (!svc_context_has_chan(svc, sc->context, sc)) {
        (void)svc->kops->revoke(svc->k, svc->doorbell, sc->context);
    }
    /* on_drop may complete the channel's requests (a relay's cancels); the
     * last one leaves it without handles, and it is freed only after on_drop
     * returns: by svc_try_finish here, or by the sweep after a scan. */
    if (svc->ops && svc->ops->on_drop) {
        svc->drop_depth++;
        svc->ops->on_drop(svc, sc, sc->context, svc->user);
        svc->drop_depth--;
    }
    if (svc->drop_depth) {
        return;
    }
    svc_try_finish(svc, sc);
    if (!svc->in_scan) {
        svc_sweep(svc);
    }
}

/* Free every dropped channel whose handles are done (after a scan). */
static void svc_sweep(wasmos_sys_chan_service_t* svc) {
    uint32_t i = 0;
    while (i < svc->chan_count) {
        wasmos_sys_chan_svc_chan_t* sc = svc->chans[i];
        if (sc->dropped && sc->handles == 0u) {
            svc_try_finish(svc, sc);
            if (i < svc->chan_count && svc->chans[i] == sc) {
                i++;
            }
            continue;
        }
        i++;
    }
}

/* ===================================================================== */
/* Service: opening                                                      */
/* ===================================================================== */

static uint32_t svc_limit(uint32_t v, uint32_t dflt) {
    return v ? v : dflt;
}

/* Answer an offer in the client's descriptor: on BAD_OPEN every limit first,
 * then the status last, and ring the client.
 * TODO(#1154): the doorbell rung is the one the descriptor names, not checked
 * as the offering context's. */
static void svc_answer(wasmos_sys_chan_service_t* svc, const wasmos_sys_chan_offer_t* offer,
                       int32_t status) {
    const wasmos_sys_chan_limits_t* l = &svc->limits;
    if (status == WASMOS_ERR_CHAN_BAD_OPEN) {
        uint32_t limits[6] = {l->sq_bytes,
                              l->cq_entries,
                              l->inline_bytes,
                              l->max_request,
                              l->result_bytes,
                              l->channels};
        (void)svc->kops->write(svc->k,
                               offer->buffer_id,
                               offer->borrow_id,
                               (uint32_t)offsetof(wasmos_chan_open_t, limit_sq_bytes),
                               limits,
                               sizeof(limits));
    }
    (void)svc->kops->write(svc->k,
                           offer->buffer_id,
                           offer->borrow_id,
                           (uint32_t)offsetof(wasmos_chan_open_t, status),
                           &status,
                           sizeof(status));
    (void)svc->kops->notify(svc->k, offer->desc.client_doorbell);
}

/* The library's checks of a descriptor copy, in the order the design states
 * them. Returns 0 or the code to answer, with the client's borrows of the
 * three buffers in *sc. */
static int32_t svc_check_offer(wasmos_sys_chan_service_t* svc, const wasmos_sys_chan_offer_t* o,
                               wasmos_sys_chan_svc_chan_t* sc) {
    const wasmos_chan_open_t* d = &o->desc;
    const wasmos_sys_chan_limits_t* l = &svc->limits;
    const uint32_t rw = WASMOS_SYS_CHAN_READ | WASMOS_SYS_CHAN_WRITE;
    if (d->magic != WASMOS_CHAN_OPEN_MAGIC || d->version != WASMOS_CHAN_OPEN_VERSION ||
        d->bytes != WASMOS_CHAN_OPEN_BYTES) {
        return WASMOS_ERR_CHAN_BAD_OPEN;
    }
    if (d->protocol != l->protocol) {
        return WASMOS_ERR_CHAN_WRONG_PROTOCOL;
    }
    if (!chan_sizes_fit(d->sq_bytes, d->cq_entries, d->inline_bytes, d->max_request) ||
        d->sq_bytes > l->sq_bytes || d->cq_entries > l->cq_entries ||
        d->inline_bytes > l->inline_bytes || d->max_request > l->max_request ||
        d->result_bytes > l->result_bytes ||
        (d->result_bytes != 0u) != (d->result_buffer_id != 0u)) {
        return WASMOS_ERR_CHAN_BAD_OPEN;
    }
    /* A channel counts while it holds windows: a closed one whose
     * acknowledgement waits for a handle still has its SQ and CQ mapped. */
    uint32_t open = 0;
    for (uint32_t i = 0; i < svc->chan_count; ++i) {
        open += !svc->chans[i]->unmapped && svc->chans[i]->context == o->lender;
    }
    if (open >= l->channels) {
        return WASMOS_ERR_CHAN_BAD_OPEN;
    }
    int32_t b = svc->kops->lent_borrow(svc->k, d->sq_buffer_id, o->lender, rw);
    if (b < 0) {
        return WASMOS_ERR_CHAN_NOT_LENT;
    }
    sc->sq_borrow = (uint32_t)b;
    b = svc->kops->lent_borrow(svc->k, d->cq_buffer_id, o->lender, rw);
    if (b < 0) {
        return WASMOS_ERR_CHAN_NOT_LENT;
    }
    sc->cq_borrow = (uint32_t)b;
    if (d->result_buffer_id) {
        b = svc->kops->lent_borrow(svc->k, d->result_buffer_id, o->lender, WASMOS_SYS_CHAN_WRITE);
        if (b < 0) {
            return WASMOS_ERR_CHAN_NOT_LENT;
        }
        sc->res_borrow = (uint32_t)b;
    }
    if (svc->kops->endpoint_owner(svc->k, d->client_doorbell) != (int32_t)o->lender) {
        return WASMOS_ERR_CHAN_NOT_LENT;
    }
    int32_t sq_size = svc->kops->borrow_size(svc->k, sc->sq_borrow);
    int32_t cq_size = svc->kops->borrow_size(svc->k, sc->cq_borrow);
    if (sq_size < 0 || cq_size < 0 ||
        (uint64_t)(uint32_t)sq_size < (uint64_t)WASMOS_RINGBUF_HDR_BYTES + d->sq_bytes ||
        (uint64_t)(uint32_t)cq_size < chan_cq_object_bytes(d->cq_entries, d->inline_bytes)) {
        return WASMOS_ERR_CHAN_BAD_RING;
    }
    return 0;
}

static uint32_t svc_deferred_of(const wasmos_sys_chan_service_t* svc, uint32_t lender) {
    uint32_t n = 0;
    for (const wasmos_sys_chan_offer_t* o = svc->deferred; o; o = o->next) {
        n += o->lender == lender;
    }
    return n;
}

/* Run an offer through the checks, the service's on_open, the mapping and the
 * grant. Returns 1 when the offer is to stay deferred, else 0 (answered). */
static int svc_open(wasmos_sys_chan_service_t* svc, const wasmos_sys_chan_offer_t* o,
                    int deferred_already) {
    wasmos_sys_chan_svc_chan_t* sc = calloc(1, sizeof(*sc));
    if (!sc) {
        svc_answer(svc, o, WASMOS_NOMEM);
        return 0;
    }
    int32_t status = svc_check_offer(svc, o, sc);
    if (status != 0) {
        free(sc);
        svc_answer(svc, o, status);
        return 0;
    }
    const wasmos_chan_open_t* d = &o->desc;
    sc->context = o->lender;
    sc->protocol = d->protocol;
    sc->sq_bytes = d->sq_bytes;
    sc->cq_entries = d->cq_entries;
    sc->inline_bytes = d->inline_bytes;
    sc->max_request = d->max_request;
    sc->result_bytes = d->result_bytes;
    sc->slot_bytes = WASMOS_CHAN_COMPLETION_BYTES + d->inline_bytes;
    sc->sq_id = d->sq_buffer_id;
    sc->cq_id = d->cq_buffer_id;
    sc->res_id = d->result_buffer_id;
    sc->client_doorbell = d->client_doorbell;
    int32_t rc =
        svc->ops && svc->ops->on_open ? svc->ops->on_open(svc, sc, o->lender, svc->user) : 0;
    if (rc == WASMOS_SYS_CHAN_DEFER) {
        free(sc);
        if (!deferred_already &&
            svc_deferred_of(svc, o->lender) >= svc->limits.max_deferred_offers) {
            svc_answer(svc, o, WASMOS_NOMEM);
            return 0;
        }
        return 1;
    }
    if (rc < 0) {
        free(sc);
        svc_answer(svc, o, rc);
        return 0;
    }
    /* Accepted: map both rings, attach them, grant the client a ring. A
     * failure here answers the open and reports the channel dropped, so the
     * service frees what on_open set up. */
    status = WASMOS_NOMEM;
    void* base = 0;
    sc->record = calloc(1, 4u + WASMOS_CHAN_REQUEST_BYTES + (size_t)sc->max_request);
    if (!sc->record) {
        goto refuse;
    }
    if (svc->kops->map_borrowed(svc->k, sc->sq_id, sc->sq_borrow, &base) < 0) {
        goto refuse;
    }
    sc->sq_base = base;
    if (svc->kops->map_borrowed(svc->k, sc->cq_id, sc->cq_borrow, &base) < 0) {
        goto refuse;
    }
    sc->cq_base = base;
    status = WASMOS_ERR_CHAN_BAD_RING;
    if (wasmos_ringbuf_attach(&sc->sq, sc->sq_base, WASMOS_RINGBUF_HDR_BYTES + sc->sq_bytes) != 0 ||
        sc->sq.capacity != sc->sq_bytes ||
        wasmos_ringbuf_attach(&sc->cq,
                              sc->cq_base,
                              (uint32_t)chan_cq_object_bytes(sc->cq_entries, sc->inline_bytes)) !=
            0 ||
        sc->cq.capacity != sc->cq_entries) {
        goto refuse;
    }
    status = WASMOS_NOMEM;
    if (svc->kops->grant(svc->k, svc->doorbell, sc->client_doorbell) < 0) {
        goto refuse;
    }
    if (svc->chan_count == svc->chan_cap) {
        uint32_t cap = svc->chan_cap ? svc->chan_cap * 2u : 8u;
        void* grown = realloc(svc->chans, (size_t)cap * sizeof(svc->chans[0]));
        if (!grown) {
            goto refuse;
        }
        svc->chans = grown;
        svc->chan_cap = cap;
    }
    svc->chans[svc->chan_count++] = sc;
    if (svc->in_scan) {
        svc->rescan_owed = 1; /* opened from a nested poll: the scan sees it */
    }
    uint32_t bell = svc->doorbell;
    (void)svc->kops->write(svc->k,
                           o->buffer_id,
                           o->borrow_id,
                           (uint32_t)offsetof(wasmos_chan_open_t, service_doorbell),
                           &bell,
                           sizeof(bell));
    svc_answer(svc, o, 0);
    return 0;

refuse:
    svc_unmap(svc, sc);
    svc_answer(svc, o, status);
    sc->dropped = 1;
    if (svc->ops && svc->ops->on_drop) {
        svc->ops->on_drop(svc, sc, sc->context, svc->user);
    }
    free(sc->record);
    free(sc);
    return 0;
}

static void svc_offer(wasmos_sys_chan_service_t* svc, const wasmos_sys_chan_msg_t* msg) {
    wasmos_sys_chan_offer_t o;
    CHAN_MEMSET(&o, 0, sizeof(o));
    o.buffer_id = msg->arg0;
    o.borrow_id = msg->arg1;
    o.lender = msg->arg2;
    /* The offer's borrow must still be the lender's: one unborrowed or ended
     * since the notice was posted is dropped unanswered. */
    if (svc->kops->lent_borrow(
            svc->k, o.buffer_id, o.lender, WASMOS_SYS_CHAN_READ | WASMOS_SYS_CHAN_WRITE) !=
        (int32_t)o.borrow_id) {
        return;
    }
    /* One copy of the descriptor; every check reads the copy. */
    if (svc->kops->read(svc->k, o.buffer_id, o.borrow_id, 0u, &o.desc, sizeof(o.desc)) < 0) {
        return;
    }
    if (!svc_open(svc, &o, 0)) {
        return;
    }
    wasmos_sys_chan_offer_t* kept = malloc(sizeof(*kept));
    if (!kept) {
        svc_answer(svc, &o, WASMOS_NOMEM);
        return;
    }
    *kept = o;
    kept->next = 0;
    wasmos_sys_chan_offer_t** link = &svc->deferred;
    while (*link) {
        link = &(*link)->next;
    }
    *link = kept;
}

/* After a resume: ask on_open again for every deferred offer, oldest first. An
 * offer whose borrow has ended meanwhile is forgotten. */
static void svc_retry_deferred(wasmos_sys_chan_service_t* svc) {
    wasmos_sys_chan_offer_t** link = &svc->deferred;
    while (*link) {
        wasmos_sys_chan_offer_t* o = *link;
        int keep = 0;
        if (svc->kops->lent_borrow(
                svc->k, o->buffer_id, o->lender, WASMOS_SYS_CHAN_READ | WASMOS_SYS_CHAN_WRITE) ==
            (int32_t)o->borrow_id) {
            keep = svc_open(svc, o, 1);
        }
        if (keep) {
            link = &o->next;
            continue;
        }
        *link = o->next;
        free(o);
    }
}

/* ===================================================================== */
/* Service: scanning                                                     */
/* ===================================================================== */

/* Answer a record that failed validation, if it can be answered (it has a
 * token); otherwise, or when the CQ is full, the channel fails. */
static int svc_answer_bad(wasmos_sys_chan_service_t* svc, wasmos_sys_chan_svc_chan_t* sc,
                          const wasmos_chan_request_t* hdr, int32_t status) {
    if (hdr->token == 0u || sc->handles >= sc->cq_entries ||
        svc_write_slot(sc, hdr->token, hdr->opcode, status, 0, 0, 0u) != 0) {
        svc_drop(svc, sc, 0);
        return 0;
    }
    return 1;
}

/* Take the next record of one channel. Returns 1 when a record was taken
 * (handed to on_request, answered, or the close), 0 when the channel had
 * none, deferred it, or was dropped. The record is copied out once and only
 * the copy is checked; its space is given back only once the record is taken,
 * so a deferred record stays in the SQ for the next scan to copy afresh. */
/* Consume the record at the front (4 + len bytes) and publish the read. The
 * client owns `write` and may move it between the service's loads: a consume
 * the ring refuses means the record is no longer what was published, and the
 * channel is dropped so the record is never taken a second time. Returns 1
 * when consumed. */
static int svc_consume(wasmos_sys_chan_service_t* svc, wasmos_sys_chan_svc_chan_t* sc,
                       uint32_t len) {
    if (wasmos_ringbuf_consume(&sc->sq, 4u + len) != 0) {
        svc_drop(svc, sc, 0);
        return 0;
    }
    wasmos_ringbuf_publish_read(&sc->sq);
    return 1;
}

/* Take the record at the front of `sc`'s SQ. The record is checked against
 * one load of the client's `write` (avail) and copied out once; a copy short
 * of it, like a refused consume, drops the channel. */
static int svc_take_one(wasmos_sys_chan_service_t* svc, wasmos_sys_chan_svc_chan_t* sc) {
    int32_t avail = wasmos_ringbuf_avail(&sc->sq, 1u);
    if (avail == 0) {
        return 0;
    }
    if (avail < 4) {
        svc_drop(svc, sc, 0); /* corrupt index or a partial record */
        return 0;
    }
    uint32_t len = 0;
    if (!wasmos_ringbuf_peek_record_len(&sc->sq, &len) || len < WASMOS_CHAN_REQUEST_BYTES ||
        len > (uint32_t)avail - 4u) {
        svc_drop(svc, sc, 0);
        return 0;
    }
    uint32_t copy = len;
    if (copy > WASMOS_CHAN_REQUEST_BYTES + sc->max_request) {
        copy = WASMOS_CHAN_REQUEST_BYTES + sc->max_request;
    }
    if (wasmos_ringbuf_peek(&sc->sq, sc->record, 4u + copy) != 4u + copy) {
        svc_drop(svc, sc, 0);
        return 0;
    }
    wasmos_chan_request_t hdr;
    CHAN_MEMCPY(&hdr, sc->record + 4u, sizeof(hdr));

    if (hdr.opcode == WASMOS_CHAN_CLOSE && hdr.token == 0u) {
        if (!svc_consume(svc, sc, len)) {
            return 0;
        }
        svc_drop(svc, sc, 1);
        return 1;
    }
    int32_t status = 0;
    uint32_t borrow = 0;
    uint32_t buffer = 0;
    if (len != WASMOS_CHAN_REQUEST_BYTES + hdr.length) {
        status = WASMOS_ERR_CHAN_BAD_REQUEST;
    } else if (hdr.result_target == WASMOS_CHAN_RESULT_INLINE) {
        if (hdr.result_max > sc->inline_bytes || hdr.result_buffer_id != 0u ||
            hdr.result_offset != 0u) {
            status = WASMOS_ERR_CHAN_BAD_REQUEST;
        }
    } else if (hdr.result_target == WASMOS_CHAN_RESULT_SLICE ||
               hdr.result_target == WASMOS_CHAN_RESULT_ATTACHED) {
        if (hdr.result_max <= sc->inline_bytes) {
            status = WASMOS_ERR_CHAN_BAD_REQUEST;
        }
    } else {
        status = WASMOS_ERR_CHAN_BAD_REQUEST;
    }
    if (status == 0 && hdr.length > sc->max_request) {
        status = WASMOS_ERR_CHAN_BAD_REQUEST;
    }
    if (hdr.token == 0u) {
        svc_drop(svc, sc, 0);
        return 0;
    }
    if (status == 0 && hdr.result_target == WASMOS_CHAN_RESULT_SLICE) {
        buffer = sc->res_id;
        if ((uint64_t)hdr.result_offset + hdr.result_max > sc->result_bytes || buffer == 0u) {
            status = WASMOS_ERR_CHAN_BAD_REQUEST;
        }
    } else if (status == 0 && hdr.result_target == WASMOS_CHAN_RESULT_ATTACHED) {
        buffer = hdr.result_buffer_id;
        if (buffer == 0u) {
            status = WASMOS_ERR_CHAN_BAD_REQUEST; /* no range for the result */
        }
    }
    if (status == 0 && buffer != 0u) {
        /* The buffer must be lent by THIS channel's client, so no client can
         * name a buffer another lent the service. */
        int32_t b = svc->kops->lent_borrow(svc->k, buffer, sc->context, WASMOS_SYS_CHAN_WRITE);
        if (b < 0) {
            status = WASMOS_ERR_CHAN_NOT_LENT;
        } else {
            borrow = (uint32_t)b;
        }
    }
    if (status != 0) {
        if (!svc_consume(svc, sc, len)) {
            return 0;
        }
        if (wasmos_ringbuf_space_waiter(&sc->sq)) {
            sc->ring_owed = 1;
        }
        return svc_answer_bad(svc, sc, &hdr, status);
    }
    if (sc->handles >= sc->cq_entries) {
        svc_drop(svc, sc, 0); /* more in flight than the CQ holds */
        return 0;
    }
    int64_t index = svc_handle_alloc(svc);
    if (index < 0) {
        sc->paused = 1; /* no memory for a handle now: leave the record */
        return 0;
    }
    wasmos_sys_chan_handle_t* h = &svc->handles[index];
    h->chan = sc;
    h->chan_generation = sc->generation;
    h->token = hdr.token;
    h->opcode = hdr.opcode;
    h->target = (uint8_t)hdr.result_target;
    h->buffer_id = buffer;
    h->borrow_id = borrow;
    h->offset = hdr.result_target == WASMOS_CHAN_RESULT_INLINE ? 0u : hdr.result_offset;
    h->result_max = hdr.result_max;
    h->written = 0;
    sc->handles++;

    wasmos_sys_chan_req_t req;
    req.ref.index = (uint32_t)index;
    req.ref.generation = h->generation;
    req.token = hdr.token;
    req.opcode = hdr.opcode;
    req.result_target = hdr.result_target;
    req.result_buffer_id = buffer;
    req.result_borrow_id = borrow;
    req.result_offset = h->offset;
    req.result_max = hdr.result_max;
    req.payload = sc->record + 4u + WASMOS_CHAN_REQUEST_BYTES;
    req.length = hdr.length;
    req.client_context = sc->context;
    req.chan = sc;
    uint32_t gen = sc->generation;
    int32_t rc = svc->ops && svc->ops->on_request ? svc->ops->on_request(svc, &req, svc->user)
                                                  : WASMOS_SYS_CHAN_DEFER;
    if (rc == WASMOS_SYS_CHAN_DEFER) {
        wasmos_sys_chan_handle_t* again = svc_handle_get(svc, req.ref);
        if (again) {
            svc_handle_free(svc, again);
            sc->handles--;
        }
        if (sc->dropped || sc->generation != gen) {
            svc_try_finish(svc, sc);
            return 0;
        }
        sc->paused = 1;
        return 0;
    }
    if (sc->dropped || sc->generation != gen) {
        /* A nested poll dropped the channel while the handler ran: its
         * mappings are not touched again. */
        return 0;
    }
    if (!svc_consume(svc, sc, len)) {
        return 1;
    }
    if (wasmos_ringbuf_space_waiter(&sc->sq)) {
        sc->ring_owed = 1;
    }
    return 1;
}

/* TODO(#1153): a scan checks records but not the SQ/CQ header magic, so a
 * channel whose client released its rings is not dropped here and keeps its
 * mappings and its place in limit_channels. */
void wasmos_sys_chan_service_scan(wasmos_sys_chan_service_t* svc) {
    if (!svc) {
        return;
    }
    if (svc->in_scan) {
        svc->rescan_owed = 1;
        return;
    }
    svc->in_scan = 1;
    do {
        svc->rescan_owed = 0;
        for (uint32_t i = 0; i < svc->chan_count; ++i) {
            svc->chans[i]->paused = 0;
        }
        /* Round-robin passes, one record from each channel per pass, until a
         * pass takes nothing. The cursor persists across passes and scans: it
         * follows the last channel that had a record taken. */
        int took = 1;
        while (took) {
            took = 0;
            uint32_t count = svc->chan_count;
            uint32_t start = svc->cursor;
            for (uint32_t k = 0; k < count && count == svc->chan_count; ++k) {
                uint32_t idx = (start + k) % count;
                wasmos_sys_chan_svc_chan_t* sc = svc->chans[idx];
                if (sc->dropped || sc->paused) {
                    continue;
                }
                if (svc_take_one(svc, sc)) {
                    took = 1;
                    svc->cursor = (idx + 1u) % count;
                }
            }
        }
    } while (svc->rescan_owed);
    svc->in_scan = 0;
    svc_sweep(svc);
    wasmos_sys_chan_service_flush(svc);
}

void wasmos_sys_chan_service_flush(wasmos_sys_chan_service_t* svc) {
    if (!svc) {
        return;
    }
    for (uint32_t i = 0; i < svc->chan_count; ++i) {
        svc_publish(svc, svc->chans[i]);
    }
}

void wasmos_sys_chan_service_poll(wasmos_sys_chan_service_t* svc) {
    if (!svc) {
        return;
    }
    (void)svc->kops->take(svc->k, svc->doorbell);
    if (svc->resume_owed && !svc->in_scan) {
        svc->resume_owed = 0;
        svc_retry_deferred(svc);
    }
    wasmos_sys_chan_service_scan(svc);
}

void wasmos_sys_chan_service_resume(wasmos_sys_chan_service_t* svc) {
    if (!svc) {
        return;
    }
    svc->resume_owed = 1;
    (void)svc->kops->notify(svc->k, svc->doorbell);
}

int32_t wasmos_sys_chan_service_init_ops(wasmos_sys_chan_service_t* svc,
                                         const wasmos_sys_chan_kops_t* kops, void* k,
                                         const wasmos_sys_chan_limits_t* limits,
                                         const wasmos_sys_chan_service_ops_t* ops, void* user) {
    if (!svc || !kops) {
        return WASMOS_INVAL;
    }
    CHAN_MEMSET(svc, 0, sizeof(*svc));
    svc->kops = kops;
    svc->k = k;
    svc->ops = ops;
    svc->user = user;
    if (limits) {
        svc->limits = *limits;
    }
    wasmos_sys_chan_limits_t* l = &svc->limits;
    l->sq_bytes = svc_limit(l->sq_bytes, WASMOS_CHAN_LIMIT_DEFAULT_SQ_BYTES);
    l->cq_entries = svc_limit(l->cq_entries, WASMOS_CHAN_LIMIT_DEFAULT_CQ_ENTRIES);
    l->inline_bytes = svc_limit(l->inline_bytes, WASMOS_CHAN_LIMIT_DEFAULT_INLINE_BYTES);
    l->max_request = svc_limit(l->max_request, WASMOS_CHAN_LIMIT_DEFAULT_MAX_REQUEST);
    l->result_bytes = svc_limit(l->result_bytes, WASMOS_CHAN_LIMIT_DEFAULT_RESULT_BYTES);
    l->channels = svc_limit(l->channels, WASMOS_CHAN_LIMIT_DEFAULT_CHANNELS);
    l->max_deferred_offers =
        svc_limit(l->max_deferred_offers, WASMOS_CHAN_LIMIT_DEFAULT_DEFERRED_OFFERS);
    int32_t bell = kops->notification_create(k);
    if (bell < 0) {
        return bell;
    }
    svc->doorbell = (uint32_t)bell;
    return 0;
}

int32_t wasmos_sys_chan_service_on_message(wasmos_sys_chan_service_t* svc,
                                           const wasmos_sys_chan_msg_t* msg) {
    if (!svc || !msg) {
        return 0;
    }
    if (msg->type == WASMOS_IPC_BORROW_OFFER) {
        svc_offer(svc, msg);
        return 1;
    }
    if (msg->type != WASMOS_IPC_HANGUP || msg->arg0 != WASMOS_SYS_CHAN_NO_ENDPOINT) {
        return 0;
    }
    /* The client context ended: drop all of its channels and offers. */
    uint32_t ctx = msg->arg1;
    for (uint32_t i = 0; i < svc->chan_count; ++i) {
        wasmos_sys_chan_svc_chan_t* sc = svc->chans[i];
        if (sc->context == ctx && !sc->dropped) {
            svc_drop(svc, sc, 0);
            /* A drop outside a scan may have freed the channel and moved
             * the rest down: look at this index again. */
            if (i >= svc->chan_count || svc->chans[i] != sc) {
                i = (uint32_t)-1;
            }
        }
    }
    wasmos_sys_chan_offer_t** link = &svc->deferred;
    while (*link) {
        wasmos_sys_chan_offer_t* o = *link;
        if (o->lender == ctx) {
            *link = o->next;
            free(o);
        } else {
            link = &o->next;
        }
    }
    return 0;
}

/* ===================================================================== */
/* Service: completion                                                   */
/* ===================================================================== */

/* The live handle `ref` names and its channel, or NULL. A handle whose channel
 * was dropped is freed here, and *out_closed is set. */
static wasmos_sys_chan_handle_t* svc_live(wasmos_sys_chan_service_t* svc,
                                          wasmos_sys_chan_req_ref_t ref, int free_dropped) {
    wasmos_sys_chan_handle_t* h = svc_handle_get(svc, ref);
    if (!h) {
        return 0;
    }
    wasmos_sys_chan_svc_chan_t* sc = h->chan;
    if (sc->dropped || h->chan_generation != sc->generation) {
        if (free_dropped) {
            svc_handle_free(svc, h);
            sc->handles--;
            svc_try_finish(svc, sc);
        }
        return 0;
    }
    return h;
}

int32_t wasmos_sys_chan_complete(wasmos_sys_chan_service_t* svc, wasmos_sys_chan_req_ref_t ref,
                                 int32_t status, const uint32_t* reply, const void* result,
                                 uint32_t length) {
    if (!svc) {
        return WASMOS_INVAL;
    }
    wasmos_sys_chan_handle_t* h = svc_live(svc, ref, 1);
    if (!h) {
        return WASMOS_ERR_CHAN_CLOSED;
    }
    wasmos_sys_chan_svc_chan_t* sc = h->chan;
    const void* inline_src = 0;
    uint32_t written = 0;
    if (result) {
        if (length > h->result_max) {
            status = WASMOS_ERR_CHAN_RESULT_TOO_LARGE;
        } else if (h->target == WASMOS_CHAN_RESULT_INLINE) {
            inline_src = result;
            written = length;
        } else if (length) {
            int32_t rc =
                svc->kops->write(svc->k, h->buffer_id, h->borrow_id, h->offset, result, length);
            if (rc < 0) {
                status = rc;
            } else {
                written = length;
            }
        }
    } else if (h->target == WASMOS_CHAN_RESULT_INLINE) {
        written = h->written;
        inline_src = h->scratch;
    } else {
        /* Placed by result_write, or in the target by a third party the
         * service forwarded it to: the larger of the two is reported. */
        written = length > h->written ? length : h->written;
        if (written > h->result_max) {
            status = WASMOS_ERR_CHAN_RESULT_TOO_LARGE;
            written = 0;
        }
    }
    int full = svc_write_slot(sc, h->token, h->opcode, status, reply, inline_src, written) != 0;
    svc_handle_free(svc, h);
    sc->handles--;
    if (full) {
        /* Nothing was written: the client overran its CQ, and the channel
         * is dropped. */
        svc_drop(svc, sc, 0);
        return WASMOS_ERR_CHAN_CLOSED;
    }
    return 0;
}

int32_t wasmos_sys_chan_req_live(const wasmos_sys_chan_service_t* svc,
                                 wasmos_sys_chan_req_ref_t ref) {
    if (!svc) {
        return 0;
    }
    const wasmos_sys_chan_handle_t* h = svc_handle_get(svc, ref);
    return h && !h->chan->dropped && h->chan_generation == h->chan->generation;
}

/* TODO(#1154): the kernel write's offset is h->offset + at in 32 bits; a
 * target offset near 2^32 wraps to a low offset of the same buffer. */
int32_t wasmos_sys_chan_result_write(wasmos_sys_chan_service_t* svc, wasmos_sys_chan_req_ref_t ref,
                                     uint32_t at, const void* src, uint32_t n) {
    if (!svc || (n && !src)) {
        return WASMOS_INVAL;
    }
    wasmos_sys_chan_handle_t* h = svc_live(svc, ref, 0);
    if (!h) {
        return WASMOS_ERR_CHAN_CLOSED;
    }
    if ((uint64_t)at + n > h->result_max) {
        return WASMOS_ERR_CHAN_RESULT_TOO_LARGE;
    }
    if (h->target == WASMOS_CHAN_RESULT_INLINE) {
        /* n > 0 implies result_max > 0 (checked above). */
        if (n) {
            if (!h->scratch) {
                h->scratch = calloc(1, h->result_max);
                if (!h->scratch) {
                    return WASMOS_NOMEM;
                }
            }
            CHAN_MEMCPY(h->scratch + at, src, n);
        }
    } else if (n) {
        int32_t rc = svc->kops->write(svc->k, h->buffer_id, h->borrow_id, h->offset + at, src, n);
        if (rc < 0) {
            return rc;
        }
    }
    if (at + n > h->written) {
        h->written = at + n;
    }
    return 0;
}

int32_t wasmos_sys_chan_result_target(const wasmos_sys_chan_service_t* svc,
                                      wasmos_sys_chan_req_ref_t ref,
                                      wasmos_sys_chan_result_target_t* out) {
    if (!svc || !out) {
        return WASMOS_INVAL;
    }
    const wasmos_sys_chan_handle_t* h = svc_handle_get(svc, ref);
    if (!h || h->chan->dropped || h->chan_generation != h->chan->generation) {
        return WASMOS_ERR_CHAN_CLOSED;
    }
    out->kind = h->target;
    out->buffer_id = h->buffer_id;
    out->borrow_id = h->borrow_id;
    out->offset = h->offset;
    out->capacity = h->result_max;
    return 0;
}
