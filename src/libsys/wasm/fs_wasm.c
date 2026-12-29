/* fs_wasm.c - the libsys fs layer: filesystem requests on each event loop's fs
 * channel to fs-manager. Contract in wasmos/libsys.h ("The libsys fs layer");
 * design in docs/architecture/33-completion-ports.md, "First User:
 * fs-manager".
 *
 * Host-buildable: tests/unit/test_libc_fs_chan.c and the fs tests over
 * tests/unit/fs_chan_host.c run it against a stub fs-manager on the simulated
 * kernel of chan_sim.c. */
#include "wasmos/libsys.h"

#include <stdlib.h>
#include <string.h>

/* Bytes of the NUL-terminated `path` before its NUL; 0 for NULL. Counted
 * here because a Go module's C shims link no strlen (go_c_heap.c). */
static size_t fs_path_len(const char* path) {
    size_t n = 0;
    while (path && path[n] != '\0') {
        ++n;
    }
    return n;
}

/* The two I/O buffers of a loop's fs channel (fs_link_t.io). */
#define FS_IO_READ 0u  /* results above WASMOS_SYS_FS_SLICE_MAX; attached WRITE */
#define FS_IO_WRITE 1u /* write data above WASMOS_SYS_FS_WRITE_INLINE_MAX; attached READ */
/* fs_op_t.holds: none, or 1 + the FS_IO_* held. */
#define FS_HOLDS_NONE 0u

/* One I/O buffer: a transfer buffer the layer owns, acquired with the host
 * call and never mapped, attached to the channel's fs-manager once. `size` is
 * 0 until the first request that needs it.
 * TODO(#1190): a buffer grown for one large transfer never shrinks, so the
 * loop keeps up to WASMOS_SYS_FS_IO_MAX bytes lent to fs-manager until its
 * channel ends. */
typedef struct {
    uint32_t id;
    uint32_t size;
    uint8_t held; /* a request holds it */
} fs_io_t;

/* The fs channel of one event loop. `receiver` is the loop's receiver
 * endpoint at the open: a loop at the same address over another receiver is
 * a new loop (wasmos/libsys.h, the loop-form client's "Lifetime"). A link
 * whose channel ended is dropped by the loop's next request, which opens a
 * new one. A link that is no longer its loop's -- the loop is a new one, its
 * client lost the loop, or its fs-manager endpoint went stale -- is retired:
 * its channel is closed (fs-manager drops its side at once), its idle I/O
 * buffers are released, and it is freed once its channel has ended. A retired
 * link of a loop that ended stays until the process ends, since no poll of
 * that loop takes its close's acknowledgement (doc 33, "First User:
 * fs-manager"). Requests that wait -- for the open, or for the read buffer --
 * are on the waiting list, in order. */
typedef struct fs_link {
    struct fs_link* next;
    wasmos_sys_event_loop_t* loop;
    int32_t receiver;
    uint32_t endpoint;
    wasmos_sys_chan_t chan;
    wasmos_sys_wasm_fs_request_t* wait_head;
    wasmos_sys_wasm_fs_request_t* wait_tail;
    fs_io_t io[2];
    uint8_t retired;  /* no longer its loop's link; freed once its channel ends */
    uint8_t replaced; /* retired for another fs-manager endpoint: the old one ended */
} fs_link_t;

/* One submission on a channel: the channel library's record of it (the
 * futures form of wasmos_sys_chan_submit_cb, which wasmos_sys_chan_cancel
 * takes), the request it carries, and the I/O buffer it holds. A cancel
 * detaches the request (`request` NULL) and settles it at once; the record
 * stays until the channel library ends the submission, which for one holding
 * an I/O buffer is when fs-manager can no longer touch that buffer. */
typedef struct {
    wasmos_sys_chan_op_t op;
    wasmos_sys_wasm_fs_request_t* request;
    fs_link_t* link;
    uint32_t holds;
} fs_op_t;

static fs_link_t* g_fs_links;

/* Callback-form requests that ended and whose callbacks have not run, in the
 * order they ended. A callback runs only once the layer's outermost entry
 * (a send, a cancel, a channel callback) has finished with its own state
 * (fs_leave), so a callback may send, cancel and end loops freely. While the
 * list is being run (g_fs_draining), an entry a callback makes runs none of
 * it: what ends meanwhile joins the list and runs after that callback
 * returns, so one callback never runs inside another's send. */
static wasmos_sys_wasm_fs_request_t* g_fs_ended_head;
static wasmos_sys_wasm_fs_request_t* g_fs_ended_tail;
static uint32_t g_fs_depth;
static uint8_t g_fs_draining;

static void fs_enter(void) {
    ++g_fs_depth;
}

/* Run ended request `r`'s callback, its record idle again: the code it ended
 * with is its future's. */
static void fs_run_done(wasmos_sys_wasm_fs_request_t* r) {
    int32_t status = 0;
    uintptr_t value = 0;
    r->next = 0;
    r->state = WASMOS_SYS_FS_REQUEST_IDLE;
    (void)wasmos_future_poll(&r->future, &status, &value);
    r->done(r->user, r, status);
}

/* Leave a layer entry; the outermost one outside a callback runs the ended
 * callbacks in turn. */
static void fs_leave(void) {
    if (--g_fs_depth != 0u || g_fs_draining) {
        return;
    }
    g_fs_draining = 1;
    while (g_fs_ended_head) {
        wasmos_sys_wasm_fs_request_t* r = g_fs_ended_head;
        g_fs_ended_head = r->next;
        if (!g_fs_ended_head) {
            g_fs_ended_tail = 0;
        }
        fs_run_done(r);
    }
    g_fs_draining = 0;
}

/* Take `r` off the ended list: its end is its send's return, or its callback
 * runs at its cancel. */
static void fs_ended_remove(wasmos_sys_wasm_fs_request_t* r) {
    wasmos_sys_wasm_fs_request_t* prev = 0;
    for (wasmos_sys_wasm_fs_request_t* at = g_fs_ended_head; at; prev = at, at = at->next) {
        if (at == r) {
            if (prev) {
                prev->next = r->next;
            } else {
                g_fs_ended_head = r->next;
            }
            if (g_fs_ended_tail == r) {
                g_fs_ended_tail = prev;
            }
            r->next = 0;
            return;
        }
    }
}

/* End `r` with `status`: its future settles now, and a callback-form
 * request joins the ended list, whose callbacks fs_leave runs at the
 * outermost entry made outside every callback (or, while a callback runs,
 * once it returns); a cancel takes its own request off the list and runs that
 * callback itself (wasmos_sys_wasm_fs_request_cancel). */
static void fs_settle(wasmos_sys_wasm_fs_request_t* r, int32_t status) {
    free(r->payload);
    r->payload = 0;
    r->op = 0;
    if (status == 0) {
        (void)wasmos_promise_resolve(&r->promise, (uintptr_t)&r->reply);
    } else {
        (void)wasmos_promise_reject(&r->promise,
                                    status < 0 ? status : WASMOS_ERR_LIBSYS_BAD_FUTURE_STATUS);
    }
    if (!r->done) {
        r->state = WASMOS_SYS_FS_REQUEST_IDLE;
        return;
    }
    r->state = WASMOS_SYS_FS_REQUEST_ENDED;
    r->next = 0;
    if (g_fs_ended_tail) {
        g_fs_ended_tail->next = r;
    } else {
        g_fs_ended_head = r;
    }
    g_fs_ended_tail = r;
}

static void fs_link_unlist(fs_link_t* l) {
    for (fs_link_t** at = &g_fs_links; *at; at = &(*at)->next) {
        if (*at == l) {
            *at = l->next;
            return;
        }
    }
}

/* An I/O buffer's attachment is undone (wasmos_sys_chan_detach_cb): nothing
 * of fs-manager's reaches it any more, so it is released. `user` is its id. */
static void fs_io_detached(void* user, int32_t status) {
    (void)status;
    (void)wasmos_xfer_buffer_release((int32_t)(uintptr_t)user);
}

/* Give back I/O buffer `which`, held by no request: undo its attachment (the
 * channel's client and fs-manager endpoint stay set in every channel state)
 * and release it once the unborrow goes through -- at once, or, when the
 * kernel refuses it while fs-manager's side is DMA mapped, at the client poll
 * that retries it. */
static void fs_io_drop(fs_link_t* l, uint32_t which) {
    fs_io_t* io = &l->io[which];
    if (!io->id) {
        return;
    }
    if (wasmos_sys_chan_detach_cb(&l->chan, io->id, fs_io_detached, (void*)(uintptr_t)io->id) !=
        0) {
        (void)wasmos_xfer_buffer_release((int32_t)io->id);
    }
    io->id = 0;
    io->size = 0;
}

static void fs_link_release_io(fs_link_t* l) {
    fs_io_drop(l, FS_IO_READ);
    fs_io_drop(l, FS_IO_WRITE);
}

static void fs_link_free(fs_link_t* l) {
    fs_link_release_io(l);
    fs_link_unlist(l);
    free(l);
}

/* A retired link's close ended: every request on it has ended, so its buffers
 * and its memory go. */
static void fs_link_closed(void* user, int32_t status) {
    (void)status;
    fs_link_free(user);
}

/* Every request on the link has ended and its channel will run no callback:
 * the link may go. */
static int fs_link_ended(const fs_link_t* l) {
    return l->chan.state == WASMOS_SYS_CHAN_CLOSED && !l->chan.admitted && !l->wait_head;
}

/* The status a request of `l` ends with for the channel's `status`: a close
 * of a link retired for another fs-manager endpoint is that fs-manager's end,
 * WASMOS_PEER_GONE. */
static int32_t fs_link_status(const fs_link_t* l, int32_t status) {
    return l->replaced && status == WASMOS_ERR_CHAN_CLOSED ? WASMOS_PEER_GONE : status;
}

static void fs_wait_push(fs_link_t* l, wasmos_sys_wasm_fs_request_t* r) {
    r->next = 0;
    r->state = WASMOS_SYS_FS_REQUEST_WAITING;
    if (l->wait_tail) {
        l->wait_tail->next = r;
    } else {
        l->wait_head = r;
    }
    l->wait_tail = r;
}

/* The first waiting request of `l`, taken off the list; NULL when none. */
static wasmos_sys_wasm_fs_request_t* fs_wait_pop(fs_link_t* l) {
    wasmos_sys_wasm_fs_request_t* r = l->wait_head;
    if (r) {
        l->wait_head = r->next;
        if (!l->wait_head) {
            l->wait_tail = 0;
        }
        r->next = 0;
    }
    return r;
}

static void fs_wait_remove(fs_link_t* l, wasmos_sys_wasm_fs_request_t* r) {
    wasmos_sys_wasm_fs_request_t* prev = 0;
    for (wasmos_sys_wasm_fs_request_t* at = l->wait_head; at; prev = at, at = at->next) {
        if (at == r) {
            if (prev) {
                prev->next = r->next;
            } else {
                l->wait_head = r->next;
            }
            if (l->wait_tail == r) {
                l->wait_tail = prev;
            }
            r->next = 0;
            return;
        }
    }
}

/* Make I/O buffer `which` hold at least `n` bytes (n <= WASMOS_SYS_FS_IO_MAX),
 * attached with `rights`. Called only while no request holds it, so a buffer
 * too small is detached and released at once. Returns 0 or the failing
 * step's code. */
static int32_t fs_io_ensure(fs_link_t* l, uint32_t which, uint32_t n, uint32_t rights) {
    fs_io_t* io = &l->io[which];
    if (io->size >= n) {
        return 0;
    }
    uint32_t want = WASMOS_SYS_FS_IO_MIN;
    while (want < n) {
        want <<= 1;
    }
    fs_io_drop(l, which);
    int32_t bid = wasmos_xfer_buffer_acquire((int32_t)want);
    if (bid < 0) {
        return bid;
    }
    int32_t rc = wasmos_sys_chan_attach_buffer(&l->chan, (uint32_t)bid, want, rights);
    if (rc != 0) {
        (void)wasmos_xfer_buffer_release(bid);
        return rc;
    }
    io->id = (uint32_t)bid;
    io->size = want;
    return 0;
}

static void fs_link_pump(fs_link_t* l);

/* A submission's end (wasmos_sys_chan_cb): the reply words into the record,
 * the result into its dst, the result and the I/O buffer it held given back,
 * and the record settled. A cancelled submission's request settled at the
 * cancel; only what the submission held is given back. Requests waiting for
 * that buffer are tried again afterwards. */
static void fs_done(void* user, wasmos_sys_chan_op_t* op) {
    fs_op_t* o = user;
    fs_link_t* l = o->link;
    wasmos_sys_wasm_fs_request_t* r = o->request;
    const uint32_t holds = o->holds;
    int32_t status = fs_link_status(l, op->status);
    fs_enter();
    if (r && status == 0) {
        r->reply = (wasmos_ipc_message_t){.type = FS_IPC_RESP,
                                          .arg0 = (int32_t)op->reply[0],
                                          .arg1 = (int32_t)op->reply[1],
                                          .arg2 = (int32_t)op->reply[2],
                                          .arg3 = (int32_t)op->reply[3]};
        uint32_t n = op->result_length;
        if (n > r->result_max) {
            n = r->result_max;
        }
        if (n && r->dst) {
            if (holds == FS_HOLDS_NONE + 1u + FS_IO_READ) {
                if (wasmos_xfer_buffer_read((int32_t)l->io[FS_IO_READ].id, r->dst, (int32_t)n, 0) !=
                    0) {
                    status = WASMOS_ERR_FS_BUFFER;
                }
            } else if (op->result) {
                memcpy(r->dst, op->result, n);
            }
        }
    }
    /* The record is the submission's caller record: this gives back its slice
     * and its inline copy (wasmos/chan.h), so it may go. */
    wasmos_sys_chan_release_result(&l->chan, op);
    free(o);
    if (holds != FS_HOLDS_NONE) {
        l->io[holds - 1u].held = 0;
    }
    if (r) {
        fs_settle(r, status);
    }
    if (holds != FS_HOLDS_NONE) {
        fs_link_pump(l);
    }
    fs_leave();
}

/* Submit `r` on its link's open channel, with `payload` its request record
 * (NULL for a WRITE, whose record is built here). Returns 1 once the request
 * is submitted or settled, 0 when it must wait for the read buffer. */
static int fs_submit(fs_link_t* l, wasmos_sys_wasm_fs_request_t* r, const uint8_t* payload) {
    wasmos_sys_chan_t* chan = &l->chan;
    int32_t rc;
    if (chan->state != WASMOS_SYS_CHAN_OPEN) {
        fs_settle(r, fs_link_status(l, chan->status < 0 ? chan->status : WASMOS_ERR_CHAN_CLOSED));
        return 1;
    }
    rc = wasmos_sys_chan_loop_bind(chan);
    if (rc != 0) {
        fs_settle(r, rc);
        return 1;
    }
    if (r->opcode != FS_IPC_WRITE_REQ && r->result_max > WASMOS_SYS_FS_SLICE_MAX &&
        l->io[FS_IO_READ].held && !r->may_shorten) {
        return 0;
    }
    fs_op_t* o = calloc(1, sizeof(*o));
    if (!o) {
        fs_settle(r, WASMOS_NOMEM);
        return 1;
    }
    o->request = r;
    o->link = l;
    if (r->opcode == FS_IPC_WRITE_REQ) {
        uint32_t n = r->length;
        if (n > WASMOS_SYS_FS_WRITE_INLINE_MAX &&
            (l->io[FS_IO_WRITE].held ||
             fs_io_ensure(l,
                          FS_IO_WRITE,
                          n < WASMOS_SYS_FS_IO_MAX ? n : WASMOS_SYS_FS_IO_MAX,
                          WASMOS_SYS_CHAN_READ) != 0)) {
            n = WASMOS_SYS_FS_WRITE_INLINE_MAX;
        }
        if (n > WASMOS_SYS_FS_IO_MAX) {
            n = WASMOS_SYS_FS_IO_MAX;
        }
        if (n <= WASMOS_SYS_FS_WRITE_INLINE_MAX) {
            uint8_t* rec = malloc(sizeof(wasmos_fs_write_req_t) + n);
            if (!rec) {
                free(o);
                fs_settle(r, WASMOS_NOMEM);
                return 1;
            }
            const wasmos_fs_write_req_t w = {.fd = r->fd, .length = n};
            memcpy(rec, &w, sizeof(w));
            if (n) {
                memcpy(rec + sizeof(w), r->src, n);
            }
            rc = wasmos_sys_chan_submit_cb(
                chan, &o->op, FS_IPC_WRITE_REQ, rec, (uint32_t)sizeof(w) + n, 0, 0, 0, fs_done, o);
            free(rec);
        } else {
            fs_io_t* io = &l->io[FS_IO_WRITE];
            if (wasmos_xfer_buffer_write((int32_t)io->id, r->src, (int32_t)n, 0) != 0) {
                free(o);
                fs_settle(r, WASMOS_ERR_FS_BUFFER);
                return 1;
            }
            const wasmos_fs_write_req_t w = {
                .fd = r->fd, .length = n, .data_buffer_id = io->id, .data_offset = 0};
            const wasmos_sys_chan_target_t input = {
                .buffer_id = io->id, .offset = 0, .capacity = n, .rights = WASMOS_SYS_CHAN_READ};
            io->held = 1;
            o->holds = FS_HOLDS_NONE + 1u + FS_IO_WRITE;
            rc = wasmos_sys_chan_submit_to_cb(
                chan, &o->op, FS_IPC_WRITE_REQ, &w, (uint32_t)sizeof(w), &input, 0, 0, fs_done, o);
            if (rc != 0) {
                io->held = 0;
            }
        }
    } else if (r->result_max <= WASMOS_SYS_FS_SLICE_MAX) {
        rc = wasmos_sys_chan_submit_cb(
            chan, &o->op, r->opcode, payload, r->length, r->result_max, 0, 0, fs_done, o);
    } else if (!l->io[FS_IO_READ].held) {
        uint32_t n = r->result_max < WASMOS_SYS_FS_IO_MAX ? r->result_max : WASMOS_SYS_FS_IO_MAX;
        rc = fs_io_ensure(l, FS_IO_READ, n, WASMOS_SYS_CHAN_WRITE);
        if (rc != 0 && r->may_shorten) {
            /* No read buffer to be had: what a slice holds. */
            r->result_max = WASMOS_SYS_FS_SLICE_MAX;
            rc = wasmos_sys_chan_submit_cb(
                chan, &o->op, r->opcode, payload, r->length, r->result_max, 0, 0, fs_done, o);
        } else if (rc == 0) {
            const wasmos_sys_chan_target_t target = {.buffer_id = l->io[FS_IO_READ].id,
                                                     .offset = 0,
                                                     .capacity = n,
                                                     .rights = WASMOS_SYS_CHAN_WRITE};
            l->io[FS_IO_READ].held = 1;
            o->holds = FS_HOLDS_NONE + 1u + FS_IO_READ;
            r->result_max = n;
            rc = wasmos_sys_chan_submit_to_cb(
                chan, &o->op, r->opcode, payload, r->length, &target, 0, 0, fs_done, o);
            if (rc != 0) {
                l->io[FS_IO_READ].held = 0;
            }
        }
    } else {
        r->result_max = WASMOS_SYS_FS_SLICE_MAX;
        rc = wasmos_sys_chan_submit_cb(
            chan, &o->op, r->opcode, payload, r->length, r->result_max, 0, 0, fs_done, o);
    }
    if (rc != 0) {
        free(o);
        fs_settle(r, rc);
        return 1;
    }
    free(r->payload);
    r->payload = 0;
    r->op = o;
    r->state = WASMOS_SYS_FS_REQUEST_SUBMITTED;
    return 1;
}

/* Submit every waiting request that can go now, in order; one that needs the
 * read buffer while it is held stays in its place, and the requests behind it
 * are tried all the same. */
static void fs_link_pump(fs_link_t* l) {
    wasmos_sys_wasm_fs_request_t* prev = 0;
    wasmos_sys_wasm_fs_request_t** at = &l->wait_head;
    while (*at) {
        wasmos_sys_wasm_fs_request_t* r = *at;
        *at = r->next;
        if (l->wait_tail == r) {
            l->wait_tail = prev;
        }
        r->next = 0;
        if (!fs_submit(l, r, r->payload)) {
            r->next = *at;
            *at = r;
            if (!r->next) {
                l->wait_tail = r;
            }
            prev = r;
            at = &r->next;
        }
    }
}

/* Close the channel of a link retired while it was OPEN; the link goes when
 * the close ends. */
static void fs_link_close(fs_link_t* l) {
    if (wasmos_sys_chan_close_cb(&l->chan, 0, fs_link_closed, l) != 0) {
        fs_link_free(l);
    }
}

/* The open's end: submit what waited for it, or fail it with the open's code
 * (the channel is CLOSED, and the loop's next request opens another). A link
 * retired during the open is closed, or freed. */
static void fs_link_opened(void* user, int32_t status) {
    fs_link_t* l = user;
    if (l->retired) {
        if (status == 0) {
            fs_link_close(l);
        } else {
            fs_link_free(l);
        }
        return;
    }
    fs_enter();
    if (status == 0) {
        fs_link_pump(l);
    } else {
        for (wasmos_sys_wasm_fs_request_t* r = fs_wait_pop(l); r; r = fs_wait_pop(l)) {
            fs_settle(r, status);
        }
    }
    fs_leave();
}

/* Retire `l`, no longer its loop's link: settle what waits on it with
 * `status`, release its idle I/O buffers, and close its channel when OPEN (an
 * OPENING one is closed by fs_link_opened). An ended link is freed at once;
 * any other goes when its channel ends (fs_link_closed, or the sweep in
 * fs_link_for). */
static void fs_link_retire(fs_link_t* l, int32_t status) {
    l->retired = 1;
    l->loop = 0;
    for (wasmos_sys_wasm_fs_request_t* r = fs_wait_pop(l); r; r = fs_wait_pop(l)) {
        fs_settle(r, status);
    }
    for (uint32_t i = 0; i < 2u; ++i) {
        if (!l->io[i].held) {
            fs_io_drop(l, i);
        }
    }
    if (fs_link_ended(l)) {
        fs_link_free(l);
    } else if (l->chan.state == WASMOS_SYS_CHAN_OPEN) {
        fs_link_close(l);
    }
}

/* The fs channel of `loop` to fs-manager at `endpoint`: the loop's live link,
 * or a new one whose open has started. Retired links whose channels ended are
 * freed first. The loop's link is retired when the loop is a new one at the
 * address (another receiver), or when its client lost the loop
 * (wasmos_sys_chan_loop_bind refuses); one whose channel ended is dropped.
 * A link to another endpoint is retired once the open to `endpoint` is taken
 * (a restart: its waiting requests reject WASMOS_PEER_GONE). The open is
 * refused WASMOS_NOENT for an endpoint the kernel no longer has -- an
 * fs-manager that ended, such as the one before a restart a client still
 * names (kernel object ids are not reused while the id space has not
 * wrapped, doc 35) -- and that refusal leaves the loop's link as it is.
 * Returns 0 with *out set, or WASMOS_NOMEM or the open's code, WASMOS_NOENT
 * reported as WASMOS_PEER_GONE. */
static int32_t fs_link_for(wasmos_sys_event_loop_t* loop, uint32_t endpoint, fs_link_t** out) {
    fs_link_t* l = g_fs_links;
    while (l) {
        fs_link_t* next = l->next;
        if (l->retired && fs_link_ended(l)) {
            fs_link_free(l);
        }
        l = next;
    }
    l = g_fs_links;
    while (l && (l->loop != loop || l->retired)) {
        l = l->next;
    }
    if (l &&
        (l->receiver != loop->receiver_endpoint ||
         (l->chan.state != WASMOS_SYS_CHAN_CLOSED && wasmos_sys_chan_loop_bind(&l->chan) != 0))) {
        fs_link_retire(l, WASMOS_ERR_CHAN_CLOSED);
        l = 0;
    }
    if (l && fs_link_ended(l)) {
        fs_link_free(l);
        l = 0;
    }
    fs_link_t* replaced = 0;
    if (l && l->endpoint != endpoint) {
        replaced = l;
        l = 0;
    }
    if (!l) {
        l = calloc(1, sizeof(*l));
        if (!l) {
            return WASMOS_NOMEM;
        }
        l->loop = loop;
        l->receiver = loop->receiver_endpoint;
        l->endpoint = endpoint;
        const wasmos_sys_chan_params_t params = {
            .sq_bytes = WASMOS_SYS_FS_CHAN_SQ_BYTES,
            .cq_entries = WASMOS_SYS_FS_CHAN_CQ_ENTRIES,
            .inline_bytes = WASMOS_SYS_FS_CHAN_INLINE_BYTES,
            .max_request = WASMOS_SYS_FS_CHAN_MAX_REQUEST,
            .result_bytes = WASMOS_SYS_FS_CHAN_RESULT_BYTES,
        };
        int32_t rc = wasmos_sys_chan_open_loop_cb(
            loop, &l->chan, endpoint, CHAN_PROTOCOL_FS, &params, 0, fs_link_opened, l);
        if (rc != 0) {
            free(l);
            return rc == WASMOS_NOENT ? WASMOS_PEER_GONE : rc;
        }
        if (replaced) {
            replaced->replaced = 1;
            fs_link_retire(replaced, WASMOS_PEER_GONE);
        }
        l->next = g_fs_links;
        g_fs_links = l;
    }
    *out = l;
    return 0;
}

/* Arm `r` for one request: a fresh future, and the request's fields. Returns
 * the future, or NULL for a NULL record or one not idle. */
static wasmos_future_t* fs_begin(wasmos_sys_wasm_fs_request_t* r, uint32_t opcode) {
    if (!r || r->state != WASMOS_SYS_FS_REQUEST_IDLE) {
        return 0;
    }
    wasmos_sys_wasm_fs_request_init(r);
    r->opcode = opcode;
    r->may_shorten = (uint8_t)(opcode == FS_IPC_READ_REQ || opcode == FS_IPC_READDIR_REQ ||
                               opcode == FS_IPC_WRITE_REQ);
    return &r->future;
}

/* Route an armed request to its loop's channel: submitted now when the
 * channel is open, else waiting for the open (with its payload copied, so
 * the caller's may go). */
static void fs_start(wasmos_sys_event_loop_t* loop, wasmos_sys_wasm_fs_request_t* r,
                     int32_t fs_endpoint, const void* payload) {
    fs_link_t* l = 0;
    int32_t rc = fs_link_for(loop, (uint32_t)fs_endpoint, &l);
    if (rc != 0) {
        fs_settle(r, rc);
        return;
    }
    r->link = l;
    /* fs_submit settles a request on a channel past OPEN at once. */
    if (l->chan.state != WASMOS_SYS_CHAN_OPENING && fs_submit(l, r, payload)) {
        return;
    }
    if (payload && !r->payload) {
        r->payload = malloc(r->length ? r->length : 1u);
        if (!r->payload) {
            fs_settle(r, WASMOS_NOMEM);
            return;
        }
        memcpy(r->payload, payload, r->length);
    }
    fs_wait_push(l, r);
}

void wasmos_sys_wasm_fs_request_init(wasmos_sys_wasm_fs_request_t* request) {
    if (!request) {
        return;
    }
    *request = (wasmos_sys_wasm_fs_request_t){0};
    wasmos_future_init(&request->future, &request->promise);
}

/* Send armed request `r` with `payload` as its record, the result to `dst`. */
static void fs_send(wasmos_sys_event_loop_t* loop, wasmos_sys_wasm_fs_request_t* r,
                    int32_t fs_endpoint, const void* payload, uint32_t length, void* dst,
                    uint32_t result_max) {
    if (length > WASMOS_SYS_FS_CHAN_MAX_REQUEST || (length && !payload) || (result_max && !dst)) {
        fs_settle(r, WASMOS_ERR_FS_BAD_ARGS);
        return;
    }
    r->length = length;
    r->dst = dst;
    r->result_max = result_max;
    fs_start(loop, r, fs_endpoint, payload);
}

/* Send armed request `r` as a path request: a wasmos_fs_path_req_t with
 * `flags`, then the path. */
static void fs_path_send(wasmos_sys_event_loop_t* loop, wasmos_sys_wasm_fs_request_t* r,
                         int32_t fs_endpoint, const char* path, int32_t flags, void* dst,
                         uint32_t result_max) {
    const size_t len = fs_path_len(path);
    if (len == 0u || (result_max && !dst)) {
        fs_settle(r, WASMOS_ERR_FS_BAD_ARGS);
        return;
    }
    if (len > WASMOS_SYS_FS_CHAN_MAX_REQUEST - sizeof(wasmos_fs_path_req_t)) {
        fs_settle(r, WASMOS_ERR_FS_PATH_TOO_LONG);
        return;
    }
    /* The record lives on the heap, not the stack: a module's shadow stack may
     * be 4 KiB, the size of the largest record. fs_submit or fs_settle frees
     * it. */
    const wasmos_fs_path_req_t p = {.path_len = (uint32_t)len, .flags = (uint32_t)flags};
    r->length = (uint32_t)(sizeof(p) + len);
    r->dst = dst;
    r->result_max = result_max;
    r->payload = malloc(r->length);
    if (!r->payload) {
        fs_settle(r, WASMOS_NOMEM);
        return;
    }
    memcpy(r->payload, &p, sizeof(p));
    memcpy(r->payload + sizeof(p), path, len);
    fs_start(loop, r, fs_endpoint, r->payload);
}

/* Send armed WRITE `r` of `len` bytes from `src` to `fd`. */
static void fs_write_send(wasmos_sys_event_loop_t* loop, wasmos_sys_wasm_fs_request_t* r,
                          int32_t fs_endpoint, int32_t fd, const void* src, int32_t len) {
    if (len < 0 || (len > 0 && !src)) {
        fs_settle(r, WASMOS_ERR_FS_BAD_ARGS);
        return;
    }
    r->fd = (uint32_t)fd;
    r->src = src;
    r->length = (uint32_t)len;
    fs_start(loop, r, fs_endpoint, 0);
}

/* Arm `r` as a callback-form request of `opcode`, for the send that follows
 * (fs_cb_end). Returns 0 or WASMOS_ERR_FS_BAD_ARGS. */
static int32_t fs_cb_begin(wasmos_sys_event_loop_t* loop, wasmos_sys_wasm_fs_request_t* r,
                           int32_t fs_endpoint, uint32_t opcode, wasmos_sys_wasm_fs_done_fn done,
                           void* user) {
    if (!loop || fs_endpoint < 0 || !done || !fs_begin(r, opcode)) {
        return WASMOS_ERR_FS_BAD_ARGS;
    }
    r->done = done;
    r->user = user;
    fs_enter();
    return 0;
}

/* Finish a callback-form send: a request that ended inside it is refused
 * with its code, and its callback does not run. */
static int32_t fs_cb_end(wasmos_sys_wasm_fs_request_t* r) {
    int32_t status = 0;
    if (r->state == WASMOS_SYS_FS_REQUEST_ENDED) {
        uintptr_t value = 0;
        (void)wasmos_future_poll(&r->future, &status, &value);
        if (status != 0) {
            fs_ended_remove(r);
            r->state = WASMOS_SYS_FS_REQUEST_IDLE;
        }
    }
    fs_leave();
    return status;
}

wasmos_future_t* wasmos_sys_wasm_fs_request_send(wasmos_sys_event_loop_t* loop,
                                                 wasmos_sys_wasm_fs_request_t* request,
                                                 int32_t fs_endpoint, uint32_t opcode,
                                                 const void* payload, uint32_t length, void* dst,
                                                 uint32_t result_max) {
    if (!loop || fs_endpoint < 0 || opcode == FS_IPC_WRITE_REQ) {
        return 0;
    }
    wasmos_future_t* future = fs_begin(request, opcode);
    if (!future) {
        return 0;
    }
    fs_enter();
    fs_send(loop, request, fs_endpoint, payload, length, dst, result_max);
    fs_leave();
    return future;
}

int32_t wasmos_sys_wasm_fs_request_send_cb(wasmos_sys_event_loop_t* loop,
                                           wasmos_sys_wasm_fs_request_t* request,
                                           int32_t fs_endpoint, uint32_t opcode,
                                           const void* payload, uint32_t length, void* dst,
                                           uint32_t result_max, wasmos_sys_wasm_fs_done_fn done,
                                           void* user) {
    if (opcode == FS_IPC_WRITE_REQ ||
        fs_cb_begin(loop, request, fs_endpoint, opcode, done, user) != 0) {
        return WASMOS_ERR_FS_BAD_ARGS;
    }
    fs_send(loop, request, fs_endpoint, payload, length, dst, result_max);
    return fs_cb_end(request);
}

int32_t wasmos_sys_wasm_fs_path_send_cb(wasmos_sys_event_loop_t* loop,
                                        wasmos_sys_wasm_fs_request_t* request, int32_t fs_endpoint,
                                        uint32_t opcode, const char* path, int32_t flags, void* dst,
                                        uint32_t result_max, wasmos_sys_wasm_fs_done_fn done,
                                        void* user) {
    if (fs_cb_begin(loop, request, fs_endpoint, opcode, done, user) != 0) {
        return WASMOS_ERR_FS_BAD_ARGS;
    }
    fs_path_send(loop, request, fs_endpoint, path, flags, dst, result_max);
    return fs_cb_end(request);
}

int32_t wasmos_sys_wasm_fs_write_cb(wasmos_sys_event_loop_t* loop,
                                    wasmos_sys_wasm_fs_request_t* request, int32_t fs_endpoint,
                                    int32_t fd, const void* src, int32_t len,
                                    wasmos_sys_wasm_fs_done_fn done, void* user) {
    if (fs_cb_begin(loop, request, fs_endpoint, FS_IPC_WRITE_REQ, done, user) != 0) {
        return WASMOS_ERR_FS_BAD_ARGS;
    }
    fs_write_send(loop, request, fs_endpoint, fd, src, len);
    return fs_cb_end(request);
}

/* The cancelled request's callback runs here rather than from the ended list,
 * so it has run when the cancel returns even when the cancel is made from a
 * callback, while the list is being run. */
void wasmos_sys_wasm_fs_request_cancel(wasmos_sys_wasm_fs_request_t* request) {
    if (request && request->state == WASMOS_SYS_FS_REQUEST_ENDED) {
        /* Ended, its callback still to run: it runs now, with its code. */
        fs_ended_remove(request);
        fs_run_done(request);
        return;
    }
    if (!request || (request->state != WASMOS_SYS_FS_REQUEST_WAITING &&
                     request->state != WASMOS_SYS_FS_REQUEST_SUBMITTED)) {
        return;
    }
    fs_enter();
    fs_op_t* o = request->op;
    if (o) {
        /* Detached first: an INLINE or SLICE submission ends inside the
         * cancel (fs_done), one holding an I/O buffer once fs-manager can no
         * longer touch it. */
        o->request = 0;
        request->op = 0;
        fs_settle(request, WASMOS_ERR_CHAN_CANCELLED);
        wasmos_sys_chan_cancel(&o->op);
    } else {
        fs_wait_remove(request->link, request);
        fs_settle(request, WASMOS_ERR_CHAN_CANCELLED);
    }
    if (request->state == WASMOS_SYS_FS_REQUEST_ENDED) {
        fs_ended_remove(request);
        fs_run_done(request);
    }
    fs_leave();
}

const wasmos_ipc_message_t*
wasmos_sys_wasm_fs_request_reply(const wasmos_sys_wasm_fs_request_t* request) {
    return request ? &request->reply : 0;
}

int32_t wasmos_sys_wasm_fs_request_result(const wasmos_sys_wasm_fs_request_t* request,
                                          wasmos_ipc_message_t* out_reply) {
    int32_t status = 0;
    uintptr_t value = 0;
    if (!request) {
        return WASMOS_ERR_FS_BAD_ARGS;
    }
    if (!wasmos_future_poll(&request->future, &status, &value)) {
        return WASMOS_AGAIN;
    }
    if (out_reply) {
        *out_reply = request->reply;
    }
    return status < 0 ? status : request->reply.arg0;
}

/* A futures-form path request. */
static wasmos_future_t* fs_path_async(wasmos_sys_event_loop_t* loop,
                                      wasmos_sys_wasm_fs_request_t* request, int32_t fs_endpoint,
                                      uint32_t opcode, const char* path, int32_t flags) {
    if (!loop || fs_endpoint < 0) {
        return 0;
    }
    wasmos_future_t* future = fs_begin(request, opcode);
    if (!future) {
        return 0;
    }
    fs_enter();
    fs_path_send(loop, request, fs_endpoint, path, flags, 0, 0);
    fs_leave();
    return future;
}

/* An fd request: a wasmos_fs_fd_req_t, with a result of `result_max` bytes
 * to `dst` (a READ's count). */
static wasmos_future_t* fs_fd_send(wasmos_sys_event_loop_t* loop,
                                   wasmos_sys_wasm_fs_request_t* request, int32_t fs_endpoint,
                                   uint32_t opcode, int32_t fd, void* dst, uint32_t result_max) {
    const wasmos_fs_fd_req_t f = {.fd = (uint32_t)fd};
    return wasmos_sys_wasm_fs_request_send(
        loop, request, fs_endpoint, opcode, &f, (uint32_t)sizeof(f), dst, result_max);
}

wasmos_future_t* wasmos_sys_wasm_fs_open_async(wasmos_sys_event_loop_t* loop,
                                               wasmos_sys_wasm_fs_request_t* request,
                                               int32_t fs_endpoint, const char* path,
                                               int32_t flags) {
    return fs_path_async(loop, request, fs_endpoint, FS_IPC_OPEN_REQ, path, flags);
}

wasmos_future_t* wasmos_sys_wasm_fs_read_async(wasmos_sys_event_loop_t* loop,
                                               wasmos_sys_wasm_fs_request_t* request,
                                               int32_t fs_endpoint, int32_t fd, void* dst,
                                               int32_t len) {
    if (len < 0 || (len > 0 && !dst)) {
        wasmos_future_t* future = loop && fs_endpoint >= 0 ? fs_begin(request, FS_IPC_READ_REQ) : 0;
        if (future) {
            fs_settle(request, WASMOS_ERR_FS_BAD_ARGS);
        }
        return future;
    }
    uint32_t n = (uint32_t)len < WASMOS_SYS_FS_IO_MAX ? (uint32_t)len : WASMOS_SYS_FS_IO_MAX;
    return fs_fd_send(loop, request, fs_endpoint, FS_IPC_READ_REQ, fd, dst, n);
}

wasmos_future_t* wasmos_sys_wasm_fs_write_async(wasmos_sys_event_loop_t* loop,
                                                wasmos_sys_wasm_fs_request_t* request,
                                                int32_t fs_endpoint, int32_t fd, const void* src,
                                                int32_t len) {
    if (!loop || fs_endpoint < 0) {
        return 0;
    }
    wasmos_future_t* future = fs_begin(request, FS_IPC_WRITE_REQ);
    if (!future) {
        return 0;
    }
    fs_enter();
    fs_write_send(loop, request, fs_endpoint, fd, src, len);
    fs_leave();
    return future;
}

wasmos_future_t* wasmos_sys_wasm_fs_close_async(wasmos_sys_event_loop_t* loop,
                                                wasmos_sys_wasm_fs_request_t* request,
                                                int32_t fs_endpoint, int32_t fd) {
    return fs_fd_send(loop, request, fs_endpoint, FS_IPC_CLOSE_REQ, fd, 0, 0);
}

wasmos_future_t* wasmos_sys_wasm_fs_unlink_async(wasmos_sys_event_loop_t* loop,
                                                 wasmos_sys_wasm_fs_request_t* request,
                                                 int32_t fs_endpoint, const char* path) {
    return fs_path_async(loop, request, fs_endpoint, FS_IPC_UNLINK_REQ, path, 0);
}

wasmos_future_t* wasmos_sys_wasm_fs_stat_async(wasmos_sys_event_loop_t* loop,
                                               wasmos_sys_wasm_fs_request_t* request,
                                               int32_t fs_endpoint, const char* path,
                                               int32_t flags) {
    return fs_path_async(loop, request, fs_endpoint, FS_IPC_STAT_REQ, path, flags);
}

/* The synchronous fs client (wasmos/libsys.h, "The synchronous fs client"):
 * the endpoint the layer owns, the event loop over it, and the one request in
 * flight. */
static int32_t g_fs_sync_endpoint = -1;
static wasmos_sys_event_loop_t g_fs_sync_loop;
static uint8_t g_fs_sync_ready;
static wasmos_sys_wasm_fs_request_t g_fs_sync_request;

/* Name fs-manager's endpoint for a call, creating the endpoint and the loop
 * on first use, and deliver what arrived since the last call -- a hangup --
 * with nothing in flight to take it. Returns the endpoint, or
 * WASMOS_ERR_FS_NOT_READY. The endpoint of a failed attempt is kept. */
static int32_t fs_sync_begin(void) {
    const int32_t fs_endpoint = wasmos_fs_endpoint();
    if (fs_endpoint < 0) {
        return WASMOS_ERR_FS_NOT_READY;
    }
    if (!g_fs_sync_ready) {
        if (g_fs_sync_endpoint < 0) {
            g_fs_sync_endpoint = wasmos_ipc_create_endpoint();
            if (g_fs_sync_endpoint < 0) {
                g_fs_sync_endpoint = -1;
                return WASMOS_ERR_FS_NOT_READY;
            }
        }
        wasmos_sys_event_loop_init(&g_fs_sync_loop, g_fs_sync_endpoint, 1);
        if (g_fs_sync_loop.select_id <= 0) {
            return WASMOS_ERR_FS_NOT_READY;
        }
        g_fs_sync_ready = 1;
    }
    while (wasmos_sys_event_loop_drain(&g_fs_sync_loop, 8) > 0) {
    }
    return fs_endpoint;
}

/* Poll the loop until `future` (g_fs_sync_request's, or NULL when the sender
 * refused the record) settles. Returns 0 with the reply in *out_reply, or the
 * packed code it rejected with. */
static int32_t fs_sync_wait(wasmos_future_t* future, wasmos_ipc_message_t* out_reply) {
    int32_t status = 0;
    uintptr_t value = 0;
    if (!future) {
        return WASMOS_ERR_FS_BAD_ARGS;
    }
    while (!wasmos_future_poll(future, &status, &value)) {
        (void)wasmos_sys_event_loop_poll(&g_fs_sync_loop, 1);
    }
    if (status != 0) {
        return status;
    }
    if (out_reply) {
        *out_reply = g_fs_sync_request.reply;
    }
    return 0;
}

int32_t wasmos_sys_wasm_fs_call(uint32_t opcode, const void* payload, uint32_t length, void* dst,
                                uint32_t result_max, wasmos_ipc_message_t* out_reply) {
    const int32_t fs_endpoint = fs_sync_begin();
    if (fs_endpoint < 0) {
        return fs_endpoint;
    }
    return fs_sync_wait(wasmos_sys_wasm_fs_request_send(&g_fs_sync_loop,
                                                        &g_fs_sync_request,
                                                        fs_endpoint,
                                                        opcode,
                                                        payload,
                                                        length,
                                                        dst,
                                                        result_max),
                        out_reply);
}

int32_t wasmos_sys_wasm_fs_call_write(int32_t fd, const void* src, uint32_t len,
                                      wasmos_ipc_message_t* out_reply) {
    const int32_t fs_endpoint = fs_sync_begin();
    if (fs_endpoint < 0) {
        return fs_endpoint;
    }
    if (len > (uint32_t)INT32_MAX) {
        return WASMOS_ERR_FS_BAD_ARGS;
    }
    return fs_sync_wait(
        wasmos_sys_wasm_fs_write_async(
            &g_fs_sync_loop, &g_fs_sync_request, fs_endpoint, fd, src, (int32_t)len),
        out_reply);
}
