/* fs_manager_link.c - fs-manager's completion channels to its backends.
 * See fs_manager_link.h for the contract. */
#include "fs_manager_link.h"

#include <stdlib.h>
#include <string.h>

#include "wasmos_driver_abi.h"

/* A submission's state. */
#define FSMGR_SUB_WAITING 1u   /* in the link's stream FIFO; the library holds nothing */
#define FSMGR_SUB_SUBMITTED 2u /* the library holds it; its callback is owed */
#define FSMGR_SUB_ENDED 3u     /* its callback ran; on the reap list */

/* Channel parameters (doc 33, "The backend link", "Params"). Control, ipc
 * and data carry path requests whose walk may return a symbolic link's target
 * and BACKEND_INFO's identity, so they have a result buffer of 1 KiB chunks;
 * stream channels carry only sysfs stream READs, into a client's range or,
 * without a target, inline (at most FSMGR_LINK_STREAM_INLINE bytes), and need
 * no result buffer. */
static const wasmos_sys_chan_params_t k_params_main = {
    16384u,
    64u,
    256u,
    FSMGR_LINK_MAX_REQUEST,
    65536u,
    FSMGR_LINK_RESULT_MAX,
};
static const wasmos_sys_chan_params_t k_params_stream = {
    4096u,
    64u,
    FSMGR_LINK_STREAM_INLINE,
    1024u,
    0u,
    0u,
};

/* Requests one channel holds before it counts as full: one CQ slot is the
 * close acknowledgement's. */
#define FSMGR_CHAN_DEPTH (64u - 1u)

fsmgr_link_kind_t fsmgr_link_choose(int from_process_manager, int own, int stream_read) {
    if (stream_read) {
        return FSMGR_LINK_STREAM;
    }
    if (from_process_manager || own) {
        return FSMGR_LINK_CONTROL;
    }
    return FSMGR_LINK_IPC;
}

int fsmgr_link_is_process_manager(int32_t source_owner, int32_t proc_owner) {
    return source_owner >= 0 && proc_owner >= 0 && source_owner == proc_owner;
}

static uint32_t link_now(const fsmgr_links_t* set) {
    return set->ops && set->ops->now_ms ? set->ops->now_ms(set->user) : 0u;
}

static void link_event(fsmgr_link_t* link, fsmgr_link_event_t ev, int32_t status) {
    fsmgr_links_t* set = link->set;
    if (set->ops && set->ops->on_event) {
        set->ops->on_event(set->user, link, ev, status);
    }
}

fsmgr_link_t* fsmgr_link_find(fsmgr_links_t* set, uint32_t endpoint) {
    for (fsmgr_link_t* l = set->links; l; l = l->next) {
        if (l->endpoint == endpoint && l->state != FSMGR_LINK_DOWN) {
            return l;
        }
    }
    return 0;
}

void fsmgr_links_init(fsmgr_links_t* set, wasmos_sys_chan_client_t* cl, const fsmgr_link_ops_t* ops,
                      void* user) {
    memset(set, 0, sizeof(*set));
    set->cl = cl;
    set->ops = ops;
    set->user = user;
}

/* ---------------------------------------------------------------- failure */

static void link_close_chan(wasmos_sys_chan_t* chan) {
    if (chan->state == WASMOS_SYS_CHAN_OPEN) {
        (void)wasmos_sys_chan_close_cb(chan, 0, 0, 0);
    }
}

/* Drop every queued induced CLOSE and every stream READ still waiting for a
 * pool channel (the latter end with `status`). */
static void link_drop_queues(fsmgr_link_t* link, int32_t status);

/* An open failed: report it once, then close whatever did open. */
static void link_fail(fsmgr_link_t* link, int32_t status) {
    if (link->state == FSMGR_LINK_FAILED || link->state == FSMGR_LINK_DOWN) {
        return;
    }
    link->state = FSMGR_LINK_FAILED;
    link_close_chan(&link->control);
    link_close_chan(&link->ipc);
    link_close_chan(&link->data);
    link_drop_queues(link, WASMOS_ERR_CHAN_CLOSED);
    link_event(link, FSMGR_LINK_EV_FAILED, status);
}

/* ------------------------------------------------------------------ opens */

/* A channel whose open succeeded after its link failed or went down is closed
 * at once: nothing will use it, and while open it keeps the link from being
 * freed and holds a seat of the backend's reserve. Returns 1 when `link` is
 * past its opens that way. */
static int link_ended_open(fsmgr_link_t* link, wasmos_sys_chan_t* chan, int32_t status) {
    if (link->state != FSMGR_LINK_FAILED && link->state != FSMGR_LINK_DOWN) {
        return 0;
    }
    if (status == 0) {
        link_close_chan(chan);
    }
    return 1;
}

static void link_rest_opened(fsmgr_link_t* link, wasmos_sys_chan_t* chan, int32_t status) {
    if (link_ended_open(link, chan, status) || link->state != FSMGR_LINK_REST_OPENING) {
        return;
    }
    if (status != 0) {
        link_fail(link, status);
        return;
    }
    if (++link->rest_open == 2u) {
        link->state = FSMGR_LINK_UP;
        link_event(link, FSMGR_LINK_EV_UP, 0);
    }
}

static void link_on_control_open(void* user, int32_t status) {
    fsmgr_link_t* link = (fsmgr_link_t*)user;
    if (link_ended_open(link, &link->control, status) || link->state != FSMGR_LINK_OPENING) {
        return;
    }
    if (status != 0) {
        link_fail(link, status);
        return;
    }
    link->state = FSMGR_LINK_CONTROL_UP;
    link_event(link, FSMGR_LINK_EV_CONTROL_UP, 0);
}

static void link_on_ipc_open(void* user, int32_t status) {
    fsmgr_link_t* link = (fsmgr_link_t*)user;
    link_rest_opened(link, &link->ipc, status);
}

static void link_on_data_open(void* user, int32_t status) {
    fsmgr_link_t* link = (fsmgr_link_t*)user;
    link_rest_opened(link, &link->data, status);
}

fsmgr_link_t* fsmgr_link_sight(fsmgr_links_t* set, uint32_t endpoint, int32_t pid,
                               int32_t* out_status) {
    fsmgr_link_t* link = fsmgr_link_find(set, endpoint);
    int32_t rc;

    *out_status = 0;
    if (link) {
        if (pid > 0) {
            link->pid = pid;
        }
        return 0;
    }
    link = (fsmgr_link_t*)calloc(1, sizeof(*link));
    if (!link) {
        *out_status = WASMOS_NOMEM;
        return 0;
    }
    link->set = set;
    link->endpoint = endpoint;
    link->pid = pid;
    link->state = FSMGR_LINK_OPENING;
    link->open_since_ms = link_now(set);
    link->next = set->links;
    set->links = link;
    rc = wasmos_sys_chan_open_cb(set->cl,
                                 &link->control,
                                 endpoint,
                                 CHAN_PROTOCOL_FS,
                                 &k_params_main,
                                 0,
                                 link_on_control_open,
                                 link);
    if (rc != 0) {
        *out_status = rc;
        link_fail(link, rc);
    }
    return link;
}

int32_t fsmgr_link_open_rest(fsmgr_link_t* link) {
    fsmgr_links_t* set = link->set;
    int32_t rc;

    if (link->state != FSMGR_LINK_CONTROL_UP) {
        return WASMOS_ERR_FS_BACKEND_IPC;
    }
    link->state = FSMGR_LINK_REST_OPENING;
    link->open_since_ms = link_now(set);
    link->slow_logged = 0;
    rc = wasmos_sys_chan_open_cb(set->cl,
                                 &link->ipc,
                                 link->endpoint,
                                 CHAN_PROTOCOL_FS,
                                 &k_params_main,
                                 0,
                                 link_on_ipc_open,
                                 link);
    if (rc == 0) {
        rc = wasmos_sys_chan_open_cb(set->cl,
                                     &link->data,
                                     link->endpoint,
                                     CHAN_PROTOCOL_FS,
                                     &k_params_main,
                                     0,
                                     link_on_data_open,
                                     link);
    }
    if (rc != 0) {
        link_fail(link, rc);
    }
    return rc;
}

/* ------------------------------------------------------------ submissions */

static void link_stream_drain(fsmgr_link_t* link);
static void link_induced_pump(fsmgr_link_t* link);

/* A submission ended: account for it, run its callback, and put it on the reap
 * list, where its result is given back and it is freed outside every
 * callback (fsmgr_links_poll). */
static void sub_finish(fsmgr_sub_t* sub, int32_t status, const uint32_t reply[4],
                       const uint8_t* result, uint32_t result_length) {
    fsmgr_link_t* link = sub->link;
    fsmgr_links_t* set = sub->set;
    fsmgr_sub_cb cb = sub->cb;
    void* user = sub->user;

    sub->state = FSMGR_SUB_ENDED;
    sub->next = set->reap;
    set->reap = sub;
    if (sub->stream) {
        sub->stream->subs--;
    }
    if (!(sub->flags & FSMGR_SUB_QUIESCE)) {
        link->inflight--;
    }
    if (sub->induced) {
        link->induced_inflight--;
        if (status != 0 && set->ops && set->ops->on_close_refused) {
            set->ops->on_close_refused(set->user, link, sub->induced_fd, status);
        }
    }
    if (cb) {
        cb(user, status, reply, result, result_length);
    }
    if (sub->induced) {
        link_induced_pump(link);
    }
    if (sub->stream) {
        link_stream_drain(link);
    }
    if (link->inflight == 0u && link->state != FSMGR_LINK_DOWN) {
        link_event(link, FSMGR_LINK_EV_IDLE, 0);
    }
}

static void sub_on_done(void* user, wasmos_sys_chan_op_t* op) {
    fsmgr_sub_t* sub = (fsmgr_sub_t*)user;
    fsmgr_links_t* set = sub->set;
    const uint8_t* result = 0;
    uint32_t len = 0;

    if (op->result && op->result_length != 0u) {
        len = op->result_length < FSMGR_LINK_RESULT_MAX ? op->result_length : FSMGR_LINK_RESULT_MAX;
        memcpy(set->result, op->result, len);
        result = set->result;
    }
    sub_finish(sub, op->status, op->reply, result, len);
}

static wasmos_sys_chan_t* link_chan(fsmgr_link_t* link, fsmgr_link_kind_t kind) {
    switch (kind) {
    case FSMGR_LINK_CONTROL:
        return &link->control;
    case FSMGR_LINK_IPC:
        return &link->ipc;
    case FSMGR_LINK_DATA:
        return &link->data;
    default:
        return 0;
    }
}

/* Hand `sub` to the library on `chan`. Returns 0 or the library's refusal. */
static int32_t sub_send(fsmgr_sub_t* sub, wasmos_sys_chan_t* chan, const void* payload,
                        uint32_t length, uint32_t result_max,
                        const wasmos_sys_chan_target_t* target) {
    int32_t rc;
    if (!chan || chan->state != WASMOS_SYS_CHAN_OPEN) {
        return WASMOS_ERR_FS_BACKEND_IPC;
    }
    sub->chan = chan;
    sub->state = FSMGR_SUB_SUBMITTED;
    if (target) {
        rc = wasmos_sys_chan_submit_to_cb(
            chan, &sub->view, sub->opcode, payload, length, target, 0, 0, sub_on_done, sub);
    } else {
        rc = wasmos_sys_chan_submit_cb(
            chan, &sub->view, sub->opcode, payload, length, result_max, 0, 0, sub_on_done, sub);
    }
    if (rc != 0) {
        sub->state = 0;
        sub->chan = 0;
    }
    return rc;
}

/* An open pool channel with room for one more stream READ. */
static fsmgr_stream_t* link_stream_room(fsmgr_link_t* link) {
    for (fsmgr_stream_t* s = link->streams; s; s = s->next) {
        if (!s->closing && s->chan.state == WASMOS_SYS_CHAN_OPEN && s->subs < FSMGR_CHAN_DEPTH) {
            return s;
        }
    }
    return 0;
}

static int link_stream_opening(const fsmgr_link_t* link) {
    for (const fsmgr_stream_t* s = link->streams; s; s = s->next) {
        if (s->chan.state == WASMOS_SYS_CHAN_OPENING) {
            return 1;
        }
    }
    return 0;
}

static void link_stream_free(fsmgr_link_t* link, fsmgr_stream_t* s) {
    for (fsmgr_stream_t** p = &link->streams; *p; p = &(*p)->next) {
        if (*p == s) {
            *p = s->next;
            link->stream_count--;
            free(s);
            return;
        }
    }
}

static void link_stream_closed(void* user, int32_t status) {
    (void)status;
    fsmgr_stream_t* s = (fsmgr_stream_t*)user;
    s->closing = 2; /* freed by fsmgr_links_poll, outside the library's call */
}

static void link_stream_opened(void* user, int32_t status) {
    fsmgr_stream_t* s = (fsmgr_stream_t*)user;
    fsmgr_link_t* link = s->link;
    if (status == 0 && (link->state == FSMGR_LINK_FAILED || link->state == FSMGR_LINK_DOWN)) {
        /* Opened after its link ended: closed like the link's others. */
        s->closing = 1;
        (void)wasmos_sys_chan_close_cb(&s->chan, 0, link_stream_closed, s);
        return;
    }
    if (status != 0) {
        /* The pool keeps the channels it has, and the waiting READs wait for
         * room on one of them; with none left open they end. */
        s->closing = 2;
        for (fsmgr_stream_t* o = link->streams; o; o = o->next) {
            if (o != s && !o->closing && o->chan.state == WASMOS_SYS_CHAN_OPEN) {
                return;
            }
        }
        link_drop_queues(link, WASMOS_ERR_FS_BACKEND_IPC);
        return;
    }
    link_stream_drain(link);
}

/* Open one more pool channel, unless one is already opening or the pool is at
 * FSMGR_STREAM_CHANS_MAX. */
static void link_stream_grow(fsmgr_link_t* link) {
    fsmgr_stream_t* s;
    if (link_stream_opening(link) || link->stream_count >= FSMGR_STREAM_CHANS_MAX) {
        return;
    }
    s = (fsmgr_stream_t*)calloc(1, sizeof(*s));
    if (!s) {
        return;
    }
    s->link = link;
    s->next = link->streams;
    link->streams = s;
    link->stream_count++;
    if (wasmos_sys_chan_open_cb(link->set->cl,
                                &s->chan,
                                link->endpoint,
                                CHAN_PROTOCOL_FS,
                                &k_params_stream,
                                0,
                                link_stream_opened,
                                s) != 0) {
        link_stream_free(link, s);
    }
}

/* Move waiting stream READs onto pool channels with room, in order; grow the
 * pool for the rest. */
static void link_stream_drain(fsmgr_link_t* link) {
    while (link->stream_wait_head) {
        fsmgr_stream_t* s = link_stream_room(link);
        fsmgr_sub_t* sub = link->stream_wait_head;
        int32_t rc;
        if (!s) {
            link_stream_grow(link);
            return;
        }
        link->stream_wait_head = sub->next;
        if (!link->stream_wait_head) {
            link->stream_wait_tail = 0;
        }
        sub->next = 0;
        sub->stream = s;
        s->subs++;
        rc = sub_send(sub,
                      &s->chan,
                      sub->payload,
                      sub->length,
                      sub->result_max,
                      sub->has_target ? &sub->target : 0);
        free(sub->payload);
        sub->payload = 0;
        if (rc != 0) {
            uint32_t none[4] = {0, 0, 0, 0};
            sub_finish(sub, rc, none, 0, 0);
        }
    }
}

static void link_drop_queues(fsmgr_link_t* link, int32_t status) {
    while (link->induced_head) {
        fsmgr_induced_t* c = link->induced_head;
        link->induced_head = c->next;
        free(c);
    }
    link->induced_tail = 0;
    link->induced_queued = 0;
    while (link->stream_wait_head) {
        fsmgr_sub_t* sub = link->stream_wait_head;
        uint32_t none[4] = {0, 0, 0, 0};
        link->stream_wait_head = sub->next;
        if (!link->stream_wait_head) {
            link->stream_wait_tail = 0;
        }
        free(sub->payload);
        sub->payload = 0;
        sub->stream = 0;
        sub_finish(sub, status, none, 0, 0);
    }
}

fsmgr_sub_t* fsmgr_link_submit(fsmgr_link_t* link, fsmgr_link_kind_t kind, uint32_t opcode,
                               const void* payload, uint32_t length, uint32_t result_max,
                               const wasmos_sys_chan_target_t* target, uint32_t flags,
                               fsmgr_sub_cb cb, void* user, int32_t* out_status) {
    fsmgr_sub_t* sub;
    int32_t rc;

    *out_status = 0;
    if (!link || link->state == FSMGR_LINK_FAILED || link->state == FSMGR_LINK_DOWN ||
        link->state == FSMGR_LINK_OPENING) {
        *out_status = WASMOS_ERR_FS_BACKEND_IPC;
        return 0;
    }
    if (result_max > FSMGR_LINK_RESULT_MAX && !target) {
        result_max = FSMGR_LINK_RESULT_MAX;
    }
    sub = (fsmgr_sub_t*)calloc(1, sizeof(*sub));
    if (!sub) {
        *out_status = WASMOS_NOMEM;
        return 0;
    }
    sub->set = link->set;
    sub->link = link;
    sub->cb = cb;
    sub->user = user;
    sub->kind = (uint8_t)kind;
    sub->flags = (uint8_t)flags;
    sub->opcode = opcode;
    if (kind == FSMGR_LINK_STREAM) {
        fsmgr_stream_t* s = link_stream_room(link);
        if (!target && result_max > FSMGR_LINK_STREAM_INLINE) {
            free(sub);
            *out_status = WASMOS_INVAL;
            return 0;
        }
        if (target) {
            sub->target = *target;
            sub->has_target = 1;
        }
        sub->result_max = target ? 0u : result_max;
        if (!s || link->stream_wait_head) {
            /* Every pool channel is full (or READs wait already): wait in
             * order while the pool grows. */
            sub->payload = (uint8_t*)malloc(length ? length : 1u);
            if (!sub->payload) {
                free(sub);
                *out_status = WASMOS_NOMEM;
                return 0;
            }
            memcpy(sub->payload, payload, length);
            sub->length = length;
            sub->state = FSMGR_SUB_WAITING;
            if (link->stream_wait_tail) {
                link->stream_wait_tail->next = sub;
            } else {
                link->stream_wait_head = sub;
            }
            link->stream_wait_tail = sub;
            link->subs++;
            if (!(flags & FSMGR_SUB_QUIESCE)) {
                link->inflight++;
            }
            link_stream_drain(link);
            return sub;
        }
        sub->stream = s;
        s->subs++;
    }
    /* Counted before the library holds it, so a callback can never find the
     * counts behind. */
    link->subs++;
    if (!(flags & FSMGR_SUB_QUIESCE)) {
        link->inflight++;
    }
    rc = sub->stream ? sub_send(sub, &sub->stream->chan, payload, length, sub->result_max, target)
                     : sub_send(sub, link_chan(link, kind), payload, length, result_max, target);
    if (rc != 0) {
        if (sub->stream) {
            sub->stream->subs--;
        }
        link->subs--;
        if (!(flags & FSMGR_SUB_QUIESCE)) {
            link->inflight--;
        }
        free(sub);
        *out_status = rc;
        return 0;
    }
    return sub;
}

int fsmgr_link_cancel(fsmgr_sub_t* sub) {
    if (!sub) {
        return 0;
    }
    if (sub->state == FSMGR_SUB_WAITING) {
        fsmgr_link_t* link = sub->link;
        fsmgr_sub_t** p = &link->stream_wait_head;
        fsmgr_sub_t* prev = 0;
        uint32_t none[4] = {0, 0, 0, 0};
        while (*p && *p != sub) {
            prev = *p;
            p = &(*p)->next;
        }
        if (*p) {
            *p = sub->next;
            if (link->stream_wait_tail == sub) {
                link->stream_wait_tail = prev;
            }
        }
        sub->next = 0;
        free(sub->payload);
        sub->payload = 0;
        sub_finish(sub, WASMOS_ERR_CHAN_CANCELLED, none, 0, 0);
        return 1;
    }
    if (sub->state == FSMGR_SUB_SUBMITTED) {
        const int waiting = fsmgr_link_waiting(sub);
        wasmos_sys_chan_cancel(&sub->view);
        return waiting;
    }
    return 0;
}

int fsmgr_link_waiting(const fsmgr_sub_t* sub) {
    if (!sub) {
        return 0;
    }
    if (sub->state == FSMGR_SUB_WAITING) {
        return 1;
    }
    if (sub->state == FSMGR_SUB_SUBMITTED) {
        /* The record is a view; until the end the library's own op, its
         * peer, carries the queue state. */
        const wasmos_sys_chan_op_t* op = sub->view.peer ? sub->view.peer : &sub->view;
        return op->state == WASMOS_SYS_CHAN_OP_WAIT || op->state == WASMOS_SYS_CHAN_OP_WAIT_SLICE;
    }
    return 0;
}

/* ------------------------------------------------------------ induced CLOSE */

static void link_induced_send(fsmgr_link_t* link, uint32_t backend_fd) {
    wasmos_fs_fd_req_t req = {backend_fd, 0, 0, 0};
    int32_t rc;
    fsmgr_sub_t* sub;
    link->induced_inflight++;
    sub = fsmgr_link_submit(link,
                            FSMGR_LINK_CONTROL,
                            FS_IPC_CLOSE_REQ,
                            &req,
                            (uint32_t)sizeof(req),
                            0,
                            0,
                            0,
                            0,
                            0,
                            &rc);
    if (sub) {
        sub->induced = 1;
        sub->induced_fd = backend_fd;
    } else {
        link->induced_inflight--;
    }
}

static void link_induced_pump(fsmgr_link_t* link) {
    if (link->state == FSMGR_LINK_FAILED || link->state == FSMGR_LINK_DOWN) {
        return;
    }
    while (link->induced_head && link->induced_inflight < FSMGR_RELEASE_CLOSES_MAX) {
        fsmgr_induced_t* c = link->induced_head;
        link->induced_head = c->next;
        if (!link->induced_head) {
            link->induced_tail = 0;
        }
        link->induced_queued--;
        link_induced_send(link, c->backend_fd);
        free(c);
    }
}

void fsmgr_link_close_fd(fsmgr_link_t* link, uint32_t backend_fd) {
    fsmgr_induced_t* c;
    if (!link || link->state == FSMGR_LINK_FAILED || link->state == FSMGR_LINK_DOWN) {
        return;
    }
    if (link->induced_inflight < FSMGR_RELEASE_CLOSES_MAX && !link->induced_head &&
        link->control.state == WASMOS_SYS_CHAN_OPEN) {
        link_induced_send(link, backend_fd);
        return;
    }
    c = (fsmgr_induced_t*)calloc(1, sizeof(*c));
    if (!c) {
        return; /* the file stays open at the backend until it ends */
    }
    c->backend_fd = backend_fd;
    if (link->induced_tail) {
        link->induced_tail->next = c;
    } else {
        link->induced_head = c;
    }
    link->induced_tail = c;
    link->induced_queued++;
}

uint32_t fsmgr_link_closes_owed(const fsmgr_link_t* link) {
    return link ? link->induced_queued + link->induced_inflight : 0u;
}

uint32_t fsmgr_link_inflight(const fsmgr_link_t* link) {
    return link ? link->inflight : 0u;
}

/* ------------------------------------------------------------------- down */

void fsmgr_link_fail(fsmgr_link_t* link, int32_t status) {
    if (link) {
        link_fail(link, status);
    }
}

void fsmgr_link_down(fsmgr_link_t* link) {
    if (!link || link->state == FSMGR_LINK_DOWN) {
        return;
    }
    link->state = FSMGR_LINK_DOWN;
    link_drop_queues(link, WASMOS_ERR_CHAN_CLOSED);
    link_close_chan(&link->control);
    link_close_chan(&link->ipc);
    link_close_chan(&link->data);
    for (fsmgr_stream_t* s = link->streams; s; s = s->next) {
        if (s->chan.state == WASMOS_SYS_CHAN_OPEN) {
            s->closing = 1;
            (void)wasmos_sys_chan_close_cb(&s->chan, 0, link_stream_closed, s);
        }
    }
}

void fsmgr_link_on_hangup(fsmgr_links_t* set, uint32_t endpoint) {
    fsmgr_link_t* link = fsmgr_link_find(set, endpoint);
    if (!link) {
        return; /* none, or taken down already (an unmount) */
    }
    if (link->state != FSMGR_LINK_FAILED && link->state != FSMGR_LINK_DOWN &&
        link->state != FSMGR_LINK_UP) {
        /* An open still outstanding ended with the backend: the library ran its
         * callback with WASMOS_PEER_GONE, which failed the link already unless
         * nothing was opening. */
        link_fail(link, WASMOS_PEER_GONE);
    }
    link->state = FSMGR_LINK_DOWN;
    link_drop_queues(link, WASMOS_PEER_GONE);
}

/* ------------------------------------------------------------------- poll */

static int chan_idle(const wasmos_sys_chan_t* chan) {
    return chan->state == 0u || chan->state == WASMOS_SYS_CHAN_CLOSED;
}

/* Nothing refers to a DOWN link any more: every channel is off the
 * client's list and every submission has been reaped. */
static int link_unreferenced(const fsmgr_link_t* link) {
    if (link->subs != 0u || !chan_idle(&link->control) || !chan_idle(&link->ipc) ||
        !chan_idle(&link->data)) {
        return 0;
    }
    for (const fsmgr_stream_t* s = link->streams; s; s = s->next) {
        if (!chan_idle(&s->chan)) {
            return 0;
        }
    }
    return 1;
}

void fsmgr_links_poll(fsmgr_links_t* set) {
    uint32_t now = link_now(set);

    /* Ended submissions: the library's view gives back its slice now that the
     * callback has returned. */
    while (set->reap) {
        fsmgr_sub_t* sub = set->reap;
        set->reap = sub->next;
        if (sub->chan) {
            wasmos_sys_chan_release_result(sub->chan, &sub->view);
        }
        sub->link->subs--;
        free(sub->payload);
        free(sub);
    }
    for (fsmgr_link_t** p = &set->links; *p;) {
        fsmgr_link_t* link = *p;
        int opening = link->state == FSMGR_LINK_OPENING || link->state == FSMGR_LINK_REST_OPENING;
        if (opening && !link->slow_logged &&
            (uint32_t)(now - link->open_since_ms) >= FSMGR_LINK_OPEN_LOG_MS) {
            link->slow_logged = 1;
            link_event(link, FSMGR_LINK_EV_SLOW_OPEN, 0);
        }
        /* An extra pool channel with nothing on it closes; the last open one
         * stays. */
        uint32_t open_streams = 0;
        for (fsmgr_stream_t* s = link->streams; s; s = s->next) {
            open_streams += !s->closing && s->chan.state == WASMOS_SYS_CHAN_OPEN;
        }
        for (fsmgr_stream_t* s = link->streams; s;) {
            fsmgr_stream_t* next = s->next;
            if (s->closing == 2 && chan_idle(&s->chan)) {
                link_stream_free(link, s);
            } else if (!s->closing && s->subs == 0u && s->chan.state == WASMOS_SYS_CHAN_OPEN &&
                       open_streams > 1u && !link->stream_wait_head) {
                s->closing = 1;
                open_streams--;
                (void)wasmos_sys_chan_close_cb(&s->chan, 0, link_stream_closed, s);
            }
            s = next;
        }
        /* A FAILED link stays, so a later sighting of its endpoint is ignored;
         * only the backend's end or its class REMOVE takes it DOWN. */
        if (link->state == FSMGR_LINK_DOWN && link_unreferenced(link)) {
            *p = link->next;
            while (link->streams) {
                link_stream_free(link, link->streams);
            }
            free(link);
            continue;
        }
        p = &link->next;
    }
}

int32_t fsmgr_links_next_deadline_ms(fsmgr_links_t* set) {
    uint32_t now = link_now(set);
    int32_t best = -1;
    for (fsmgr_link_t* link = set->links; link; link = link->next) {
        int opening = link->state == FSMGR_LINK_OPENING || link->state == FSMGR_LINK_REST_OPENING;
        if (!opening || link->slow_logged) {
            continue;
        }
        uint32_t waited = now - link->open_since_ms;
        int32_t left =
            waited >= FSMGR_LINK_OPEN_LOG_MS ? 0 : (int32_t)(FSMGR_LINK_OPEN_LOG_MS - waited);
        if (best < 0 || left < best) {
            best = left;
        }
    }
    return best;
}
