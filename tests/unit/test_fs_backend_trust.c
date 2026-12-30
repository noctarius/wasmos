/* test_fs_backend_trust.c -- what an fs backend believes, and from whom
 * (src/drivers/fs/common/fs_backend_trust.{c,h};
 * docs/architecture/33-completion-ports.md, "What a backend believes, and from
 * whom").
 *
 * The trust unit runs unmodified. Its channel side is driven through the real
 * channel library (src/libsys/common/chan.c) over the simulated kernel of
 * chan_sim.c: a backend party serves channels whose on_open and on_drop are
 * the unit's, and client parties offer it channels as fs-manager and the test
 * probe would. Its resolution side talks to a scripted process manager: every
 * send is recorded, a send can be refused, and the case delivers the answers
 * and events. The libsys service watch is stubbed so a case controls when it
 * starts, binds and fails. */

#include "chan_sim.h"
#include "wasmos/chan.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "fs_backend_trust.h"
#include "wasmos_constants.h"
#include "wasmos_driver_abi.h"
#include "wasmos_opcodes.h"
#include "wasmos_status.h"

static int g_failures;
static int g_checks;

#define CHECK(cond, msg)                                                                           \
    do {                                                                                           \
        g_checks++;                                                                                \
        if (!(cond)) {                                                                             \
            g_failures++;                                                                          \
            printf("  [FAIL] %s (%s:%d)\n", (msg), __FILE__, __LINE__);                            \
        }                                                                                          \
    } while (0)

#define PROTO 0x46534231u /* any protocol; the probe and the backend agree */
#define PROC_EP 3
#define REPLY_EP 4

/* --- the scripted process manager and kernel ---------------------------- */

typedef struct {
    int32_t dest, src, type, request_id, arg0, arg1, arg2, arg3;
} sent_t;

#define SENT_CAP 64u
static sent_t g_sent[SENT_CAP];
static uint32_t g_nsent;   /* at most SENT_CAP */
static int g_refuse_sends; /* the next sends are refused WASMOS_FULL */
static int g_live_buffers;

int32_t wasmos_ipc_send(int32_t dest, int32_t src, int32_t type, int32_t request_id, int32_t arg0,
                        int32_t arg1, int32_t arg2, int32_t arg3) {
    if (g_refuse_sends > 0) {
        g_refuse_sends--;
        return WASMOS_FULL;
    }
    if (g_nsent < SENT_CAP) {
        g_sent[g_nsent++] = (sent_t){dest, src, type, request_id, arg0, arg1, arg2, arg3};
    }
    return 0;
}

/* The owner of an endpoint, as the kernel answers it: the simulated kernel's
 * endpoints, a failure for any other (a dead endpoint). */
int32_t wasmos_ipc_endpoint_owner(int32_t endpoint) {
    sep_t* e = sim_ep(&g_sim, (uint32_t)endpoint);
    return e ? (int32_t)e->owner : WASMOS_NOENT;
}

int32_t wasmos_xfer_buffer_acquire(int32_t minimum_size) {
    (void)minimum_size;
    g_live_buffers++;
    return 900 + g_live_buffers;
}

int32_t wasmos_xfer_buffer_write(int32_t buffer_id, const void* src, int32_t len, int32_t offset) {
    (void)buffer_id, (void)src, (void)len, (void)offset;
    return 0;
}

int32_t wasmos_xfer_buffer_release(int32_t buffer_id) {
    (void)buffer_id;
    g_live_buffers--;
    return 0;
}

static uint32_t g_ticks;

int32_t wasmos_sched_ticks(void) {
    return (int32_t)g_ticks;
}

/* The libsys service watch: a start is recorded and can be refused; the case
 * binds and fails it through the callbacks it was given. */
static int g_watch_starts;
static int g_watch_stops;
static int g_watch_refuse;
static wasmos_sys_svc_watch_t* g_watch;

int32_t wasmos_sys_svc_watch_start(wasmos_sys_svc_watch_set_t* set, wasmos_sys_svc_watch_t* watch,
                                   const char* name, int32_t timeout_ms,
                                   wasmos_sys_svc_bind_fn on_bind, wasmos_sys_svc_fail_fn on_fail,
                                   void* user) {
    (void)timeout_ms;
    g_watch_starts++;
    CHECK(strcmp(name, "fs.vfs") == 0, "the watch follows fs.vfs");
    if (g_watch_refuse > 0) {
        g_watch_refuse--;
        return WASMOS_ERR_PROC_PM_SVC_WATCH_SEND;
    }
    watch->set = set;
    watch->on_bind = on_bind;
    watch->on_fail = on_fail;
    watch->user = user;
    watch->endpoint = -1;
    watch->active = 1;
    g_watch = watch;
    return 0;
}

int32_t wasmos_sys_svc_watch_set_init(wasmos_sys_svc_watch_set_t* set,
                                      wasmos_sys_event_loop_t* loop, int32_t proc_endpoint) {
    set->loop = loop;
    set->proc_endpoint = proc_endpoint;
    set->head = 0;
    return 0;
}

void wasmos_sys_svc_watch_stop(wasmos_sys_svc_watch_t* watch) {
    if (watch && watch->active) {
        watch->active = 0;
        g_watch_stops++;
    }
}

/* --- parties ------------------------------------------------------------- */

typedef struct {
    kparty_t kp;
    wasmos_sys_chan_client_t cl;
    wasmos_sys_chan_service_t svc;
    uint32_t ep;
    int is_service;
} party_t;

static party_t g_party[6];
static int g_nparty;

/* The backend: its trust state and what it answered. */
static fs_backend_trust_t g_trust;
static int g_answers;
static int g_answers_from_holder;
static uint32_t g_answered_context[16];
static int g_ready_calls;
static int g_drops;

static void b_answer_info(void* user, const fsbt_info_t* info, int from_holder) {
    (void)user;
    if (g_answers < 16) {
        g_answered_context[g_answers] = info->context;
    }
    g_answers++;
    g_answers_from_holder += from_holder;
    if (info->kind == FSBT_INFO_CHAN) {
        uint32_t reply[4] = {from_holder ? 1u : 0u, 0, 0, 0};
        (void)wasmos_sys_chan_complete(&g_party[0].svc, info->ref, 0, reply, 0, 0);
    }
}

static void b_ready(void* user) {
    (void)user;
    g_ready_calls++;
}

static const fsbt_ops_t g_bops = {b_answer_info, b_ready};

static int32_t b_on_open(wasmos_sys_chan_service_t* svc, wasmos_sys_chan_svc_chan_t* chan,
                         uint32_t context, void* user) {
    (void)svc, (void)user;
    return fsbt_on_open(&g_trust, chan, context);
}

static int32_t b_on_request(wasmos_sys_chan_service_t* svc, const wasmos_sys_chan_req_t* req,
                            void* user) {
    (void)user;
    if (req->opcode == FSMGR_IPC_BACKEND_INFO_REQ) {
        fsbt_info_t info;
        memset(&info, 0, sizeof(info));
        info.kind = FSBT_INFO_CHAN;
        info.context = req->client_context;
        info.ref = req->ref;
        (void)fsbt_backend_info(&g_trust, &info);
        return 0;
    }
    /* Any other request is served only from the holder (fsbt_may_serve): it
     * waits in its SQ while `fs.vfs` is unbound and is refused from any other
     * context. Served, it reports the opener it would believe (the claimed
     * context is the payload's first word) and whether UNMOUNT is honoured. */
    int32_t serve = fsbt_may_serve(&g_trust, req->client_context);
    if (serve == WASMOS_SYS_CHAN_DEFER) {
        return serve;
    }
    if (serve != 0) {
        (void)wasmos_sys_chan_complete(svc, req->ref, serve, 0, 0, 0);
        return 0;
    }
    uint32_t claimed = 0;
    if (req->length >= 4u) {
        memcpy(&claimed, req->payload, 4);
    }
    uint32_t reply[4] = {fsbt_opener_of(&g_trust, req->client_context, claimed),
                         (uint32_t)fsbt_may_unmount(&g_trust, req->client_context),
                         0,
                         0};
    (void)wasmos_sys_chan_complete(svc, req->ref, 0, reply, 0, 0);
    return 0;
}

static void b_on_drop(wasmos_sys_chan_service_t* svc, wasmos_sys_chan_svc_chan_t* chan,
                      uint32_t context, void* user) {
    (void)svc, (void)context, (void)user;
    g_drops++;
    fsbt_on_drop(&g_trust, chan);
}

static const wasmos_sys_chan_service_ops_t g_bsvc_ops = {b_on_open, b_on_request, b_on_drop, 0};

static int g_dead[8];

static party_t* party_new(int service) {
    party_t* p = &g_party[g_nparty];
    p->kp.s = &g_sim;
    p->kp.ctx = (uint32_t)(g_nparty + 1);
    p->ep = sim_ep_create(&g_sim, p->kp.ctx, 0);
    g_nparty++;
    if (service) {
        wasmos_sys_chan_limits_t l;
        memset(&l, 0, sizeof(l));
        l.protocol = PROTO;
        l.channels = FSBT_RESERVE_SYSFS;
        p->is_service = 1;
        CHECK(wasmos_sys_chan_service_init_ops(&p->svc, &g_kops, &p->kp, &l, &g_bsvc_ops, 0) == 0,
              "backend service init");
    } else {
        CHECK(wasmos_sys_chan_client_init_ops(&p->cl, &g_kops, &p->kp, p->ep) == 0, "client init");
    }
    return p;
}

static void party_turn(party_t* p) {
    if (g_dead[p->kp.ctx]) {
        return;
    }
    sep_t* e = sim_ep(&g_sim, p->ep);
    while (e && e->n) {
        wasmos_sys_chan_msg_t m = e->inbox[e->head];
        e->head = (e->head + 1) % SIM_INBOX;
        e->n--;
        if (p->is_service) {
            if (m.type == WASMOS_IPC_HANGUP) {
                fsbt_on_hangup(&g_trust, m.arg0, m.arg1);
            }
            (void)wasmos_sys_chan_service_on_message(&p->svc, &m);
        } else {
            (void)wasmos_sys_chan_client_on_message(&p->cl, &m);
        }
    }
    if (p->is_service) {
        wasmos_sys_chan_service_poll(&p->svc);
    } else {
        wasmos_sys_chan_client_poll(&p->cl);
    }
}

static void pump(void) {
    for (int round = 0; round < 12; ++round) {
        for (int i = 0; i < g_nparty; ++i) {
            party_turn(&g_party[i]);
        }
    }
}

typedef struct {
    int calls;
    int32_t status;
} st_t;

static void st_cb(void* user, int32_t status) {
    st_t* s = user;
    s->calls++;
    s->status = status;
}

typedef struct {
    int calls;
    int32_t status;
    uint32_t reply[4];
} rec_t;

static void rec_cb(void* user, wasmos_sys_chan_op_t* op) {
    rec_t* r = user;
    r->calls++;
    r->status = op->status;
    memcpy(r->reply, op->reply, sizeof(r->reply));
}

static void offer(party_t* c, wasmos_sys_chan_t* ch, st_t* st) {
    memset(st, 0, sizeof(*st));
    CHECK(wasmos_sys_chan_open_cb(&c->cl, ch, g_party[0].ep, PROTO, 0, 0, st_cb, st) == 0,
          "an offer is made");
}

/* Submit one request on `ch` (payload: the claimed opener) and pump. */
static void ask(party_t* c, wasmos_sys_chan_t* ch, uint32_t opcode, uint32_t claimed, rec_t* r) {
    (void)c;
    memset(r, 0, sizeof(*r));
    CHECK(wasmos_sys_chan_submit_cb(
              ch, 0, opcode, &claimed, (uint32_t)sizeof(claimed), 64, 0, 0, rec_cb, r) == 0,
          "a request is submitted");
    wasmos_sys_chan_flush(ch);
    pump();
}

static void reset(void) {
    sim_clear();
    memset(g_party, 0, sizeof(g_party));
    memset(g_dead, 0, sizeof(g_dead));
    g_nparty = 0;
    g_nsent = 0;
    g_refuse_sends = 0;
    g_live_buffers = 0;
    g_answers = 0;
    g_answers_from_holder = 0;
    g_ready_calls = 0;
    g_drops = 0;
    g_watch_starts = 0;
    g_watch_stops = 0;
    g_watch_refuse = 0;
    g_watch = 0;
    party_t* b = party_new(1);
    fsbt_init(&g_trust, &g_bops, 0, &b->svc, 0);
}

static const sent_t* last_sent(int32_t type) {
    for (uint32_t i = g_nsent < SENT_CAP ? g_nsent : SENT_CAP; i > 0; --i) {
        if (g_sent[i - 1u].type == type) {
            return &g_sent[i - 1u];
        }
    }
    return 0;
}

static int count_sent(int32_t type) {
    int n = 0;
    for (uint32_t i = 0; i < g_nsent && i < SENT_CAP; ++i) {
        n += g_sent[i].type == type;
    }
    return n;
}

static void deliver(int32_t type, int32_t request_id, int32_t a0, int32_t a1, int32_t a2) {
    wasmos_ipc_message_t m;
    memset(&m, 0, sizeof(m));
    m.type = type;
    m.request_id = request_id;
    m.arg0 = a0;
    m.arg1 = a1;
    m.arg2 = a2;
    m.source = PROC_EP;
    CHECK(fsbt_hand_on_message(&g_trust, &m) == 1, "the resolution takes its message");
    fsbt_hand_turn(&g_trust);
}

/* Subscribe, answer the subscription, and return the lookup's request id. */
static int32_t hand_subscribed(void) {
    fsbt_hand_start(&g_trust, PROC_EP, REPLY_EP);
    const sent_t* sub = last_sent(SVC_IPC_SUBSCRIBE_NAME_REQ);
    CHECK(sub && sub->dest == PROC_EP && sub->src == REPLY_EP, "the subscription is sent");
    deliver(SVC_IPC_SUBSCRIBE_NAME_RESP, sub ? sub->request_id : 0, 0, 0, 0);
    const sent_t* look = last_sent(SVC_IPC_LOOKUP_REQ);
    CHECK(look != 0, "the lookup follows the accepted subscription");
    return look ? look->request_id : 0;
}

/* --- cases --------------------------------------------------------------- */

/* Before fs.vfs binds, every offer is deferred and every opener reads 0. */
static void test_unbound_defers_offers_and_believes_no_opener(void) {
    reset();
    party_t* fsm = party_new(0);
    wasmos_sys_chan_t ch;
    st_t st;
    offer(fsm, &ch, &st);
    pump();
    CHECK(st.calls == 0, "the offer stays unanswered while the name is unbound");
    CHECK(g_party[0].svc.deferred != 0, "...deferred in the library");
    CHECK(fsbt_opener_of(&g_trust, fsm->kp.ctx, 77) == 0, "no opener is believed");
    CHECK(!fsbt_may_unmount(&g_trust, fsm->kp.ctx), "no UNMOUNT is honoured");
    fsbt_bind(&g_trust, (int32_t)fsm->ep);
    pump();
    CHECK(st.calls == 1 && st.status == 0, "the bind admits the deferred offer");
    rec_t r;
    ask(fsm, &ch, FS_IPC_OPEN_REQ, 77, &r);
    CHECK(r.calls == 1 && r.reply[0] == 77, "the holder's opener is believed");
}

/* Round-9 M3: subscribe FIRST, look up SECOND. fs-manager registered before
 * the backend started: the subscription is answered, no event comes, and the
 * lookup binds. */
static void test_registered_before_binds_from_the_lookup(void) {
    reset();
    party_t* fsm = party_new(0);
    fsbt_hand_start(&g_trust, PROC_EP, REPLY_EP);
    CHECK(count_sent(SVC_IPC_SUBSCRIBE_NAME_REQ) == 1, "the subscription goes first");
    CHECK(count_sent(SVC_IPC_LOOKUP_REQ) == 0, "...and no lookup before it is accepted");
    const sent_t* sub = last_sent(SVC_IPC_SUBSCRIBE_NAME_REQ);
    CHECK(sub && sub->arg0 > 0 && sub->arg2 == (int32_t)sizeof(svc_name_subscribe_desc_t),
          "the descriptor travels in the backend's own buffer");
    deliver(SVC_IPC_SUBSCRIBE_NAME_RESP, sub ? sub->request_id : 0, 0, 0, 0);
    CHECK(g_live_buffers == 0, "the descriptor's buffer is released at the answer");
    const sent_t* look = last_sent(SVC_IPC_LOOKUP_REQ);
    CHECK(look != 0, "the lookup follows");
    int32_t name[4];
    wasmos_ipc_pack_name16("fs.vfs", name);
    CHECK(look && look->arg0 == name[0] && look->arg1 == name[1], "...for fs.vfs");
    CHECK(!fsbt_bound(&g_trust), "unbound until the lookup answers");
    deliver(SVC_IPC_LOOKUP_RESP, look ? look->request_id : 0, (int32_t)fsm->ep, 0, 0);
    CHECK(fsbt_bound(&g_trust) && g_trust.holder_context == fsm->kp.ctx,
          "the lookup's endpoint binds, its owner trusted");
}

/* Registered after: the lookup answers not-found and the registration event
 * binds. A later event naming a different endpoint rebinds. */
static void test_registered_after_binds_from_the_event_and_rebinds(void) {
    reset();
    party_t* fsm = party_new(0);
    party_t* fsm2 = party_new(0);
    int32_t look = hand_subscribed();
    deliver(SVC_IPC_LOOKUP_RESP, look, (int32_t)0xFFFFFFFF, 0, 0);
    CHECK(!fsbt_bound(&g_trust), "not found binds nothing");
    deliver(
        SVC_IPC_NAME_EVENT, 0, SVC_NAME_EVENT_BIND, (int32_t)FSBT_HAND_COOKIE, (int32_t)fsm->ep);
    CHECK(g_trust.holder_context == fsm->kp.ctx, "the registration event binds");
    deliver(
        SVC_IPC_NAME_EVENT, 0, SVC_NAME_EVENT_BIND, (int32_t)FSBT_HAND_COOKIE, (int32_t)fsm2->ep);
    CHECK(g_trust.holder_context == fsm2->kp.ctx, "a later event naming another endpoint rebinds");
    wasmos_ipc_message_t other;
    memset(&other, 0, sizeof(other));
    other.type = SVC_IPC_NAME_EVENT;
    other.arg0 = SVC_NAME_EVENT_BIND;
    other.arg1 = 12345;
    other.arg2 = (int32_t)fsm->ep;
    CHECK(fsbt_hand_on_message(&g_trust, &other) == 0, "an event of another cookie is not taken");
    CHECK(g_trust.holder_context == fsm2->kp.ctx, "...and binds nothing");
}

/* A message as `from` sent it to the reply endpoint. */
static int deliver_from(uint32_t from, int32_t type, int32_t request_id, int32_t a0, int32_t a1,
                        int32_t a2) {
    wasmos_ipc_message_t m;
    memset(&m, 0, sizeof(m));
    m.type = type;
    m.request_id = request_id;
    m.arg0 = a0;
    m.arg1 = a1;
    m.arg2 = a2;
    m.source = (int32_t)from;
    return fsbt_hand_on_message(&g_trust, &m);
}

/* SVC_IPC_NAME_EVENT and the lookup's answer come from the process manager
 * alone: the cookie is public (FSBT_HAND_COOKIE) and the request ids are
 * predictable, so a stranger that sends either to the backend's reply
 * endpoint naming its own endpoint is not believed. The holder stays bound,
 * and the stranger is still refused every request but BACKEND_INFO. */
static void test_a_forged_event_or_answer_binds_nothing(void) {
    reset();
    party_t* fsm = party_new(0);
    party_t* evil = party_new(0);
    int32_t look = hand_subscribed();
    CHECK(deliver_from(evil->ep, SVC_IPC_LOOKUP_RESP, look, (int32_t)evil->ep, 0, 0) == 0,
          "a stranger's answer to the lookup is not the resolution's");
    CHECK(!fsbt_bound(&g_trust), "...and binds nothing");
    deliver(SVC_IPC_LOOKUP_RESP, look, (int32_t)fsm->ep, 0, 0);
    CHECK(g_trust.holder_context == fsm->kp.ctx, "the process manager's answer binds");
    CHECK(deliver_from(evil->ep,
                       SVC_IPC_NAME_EVENT,
                       0,
                       SVC_NAME_EVENT_BIND,
                       (int32_t)FSBT_HAND_COOKIE,
                       (int32_t)evil->ep) == 0,
          "a stranger's NAME_EVENT is not the resolution's");
    CHECK(g_trust.holder_context == fsm->kp.ctx && g_trust.holder_endpoint == (int32_t)fsm->ep,
          "the holder stays bound");
    CHECK(fsbt_may_serve(&g_trust, evil->kp.ctx) == WASMOS_ERR_FS_NOT_AUTHORIZED,
          "the stranger is still refused");
    CHECK(fsbt_may_serve(&g_trust, fsm->kp.ctx) == 0, "the holder is still served");
}

/* Round-9 MINOR 12: a name bound to a dead endpoint stays unbound until the
 * next event. */
static void test_a_dead_endpoint_binds_nothing(void) {
    reset();
    party_t* fsm = party_new(0);
    int32_t look = hand_subscribed();
    deliver(SVC_IPC_LOOKUP_RESP, look, 55 /* no such endpoint */, 0, 0);
    CHECK(!fsbt_bound(&g_trust), "a dead endpoint (owner query fails) binds nothing");
    deliver(
        SVC_IPC_NAME_EVENT, 0, SVC_NAME_EVENT_BIND, (int32_t)FSBT_HAND_COOKIE, (int32_t)fsm->ep);
    CHECK(fsbt_bound(&g_trust), "the next event binds");
}

/* A subscribe or lookup the process manager refuses (its endpoint FULL) is
 * sent again on the next turn; an error answer is resent, but not from the
 * turn it arrived in. */
static void test_refused_requests_are_resent_on_the_next_turn(void) {
    reset();
    g_refuse_sends = 1;
    fsbt_hand_start(&g_trust, PROC_EP, REPLY_EP);
    CHECK(count_sent(SVC_IPC_SUBSCRIBE_NAME_REQ) == 0, "the refused subscription is not sent");
    CHECK(g_live_buffers == 0, "...and its buffer released");
    fsbt_hand_turn(&g_trust);
    const sent_t* sub = last_sent(SVC_IPC_SUBSCRIBE_NAME_REQ);
    CHECK(sub != 0, "the next turn sends it");
    g_refuse_sends = 1;
    deliver(SVC_IPC_SUBSCRIBE_NAME_RESP, sub ? sub->request_id : 0, 0, 0, 0);
    CHECK(count_sent(SVC_IPC_LOOKUP_REQ) == 0, "the refused lookup is not sent");
    fsbt_hand_turn(&g_trust);
    const sent_t* look = last_sent(SVC_IPC_LOOKUP_REQ);
    CHECK(look != 0, "the next turn sends the lookup");
    deliver(SVC_IPC_ERROR, look ? look->request_id : 0, 0, WASMOS_ERR_PROC_PM_NOT_AUTHORIZED, 0);
    CHECK(count_sent(SVC_IPC_LOOKUP_REQ) == 1, "an error answer is not resent from its own turn");
    fsbt_hand_turn(&g_trust);
    CHECK(count_sent(SVC_IPC_LOOKUP_REQ) == 2, "...but from the next");
}

/* Round-9 MINOR 11: a watch that fails restarts from on_fail on the loop's
 * timer, not inline; a start that fails is retried the same way. */
static void test_a_failed_watch_restarts_from_the_timer(void) {
    reset();
    wasmos_sys_event_loop_t loop;
    memset(&loop, 0, sizeof(loop));
    wasmos_sys_svc_watch_set_t set;
    memset(&set, 0, sizeof(set));
    set.loop = &loop;
    g_watch_refuse = 1;
    CHECK(fsbt_watch_start(&g_trust, &set) == 0, "the watch is started");
    CHECK(g_watch_starts == 1, "one start, refused");
    CHECK(g_trust.watch_retry.armed && loop.timers == &g_trust.watch_retry,
          "the refused start arms the loop's timer");
    wasmos_sys_timer_t* timer = loop.timers;
    wasmos_sys_event_loop_cancel_timer(&loop, timer);
    timer->on_expire(timer->user);
    CHECK(g_watch_starts == 2 && g_watch && g_watch->active, "the timer starts it again");
    g_watch->active = 0;
    g_watch->on_fail(g_watch->user, g_watch, WASMOS_PEER_GONE);
    CHECK(g_watch_starts == 2, "a failure does not restart inline");
    CHECK(g_trust.watch_retry.armed, "...but from the timer");
    party_t* fsm = party_new(0);
    timer = loop.timers;
    wasmos_sys_event_loop_cancel_timer(&loop, timer);
    timer->on_expire(timer->user);
    CHECK(g_watch_starts == 3, "restarted");
    g_watch->on_bind(g_watch->user, g_watch, (int32_t)fsm->ep);
    CHECK(g_trust.holder_context == fsm->kp.ctx, "the watch's bind binds");
}

/* A lender's fifth deferred offer is NOMEM (the library's cap, which the unit
 * relies on: a deferred offer is the backend's to bound). */
static void test_a_lenders_fifth_deferred_offer_is_nomem(void) {
    reset();
    party_t* c = party_new(0);
    wasmos_sys_chan_t ch[5];
    st_t st[5];
    for (int i = 0; i < 5; ++i) {
        offer(c, &ch[i], &st[i]);
    }
    pump();
    CHECK(st[4].calls == 1 && st[4].status == WASMOS_NOMEM, "the fifth deferred offer is NOMEM");
    CHECK(st[0].calls == 0 && st[3].calls == 0, "four stay deferred");
}

/* Round-9 M4: a BACKEND_INFO received before the bind is held and answered at
 * the bind -- from the holder it names the mount owner and signals ready, from
 * another context it is answered as not the holder's. One after the bind is
 * answered at once. IPC and channel alike. */
static void test_backend_info_before_the_bind_is_held(void) {
    reset();
    party_t* fsm = party_new(0);
    party_t* probe = party_new(0);
    fsbt_info_t ipc;
    memset(&ipc, 0, sizeof(ipc));
    ipc.kind = FSBT_INFO_IPC;
    ipc.context = fsm->kp.ctx;
    ipc.msg.type = FSMGR_IPC_BACKEND_INFO_REQ;
    ipc.msg.request_id = 9;
    CHECK(fsbt_backend_info(&g_trust, &ipc) == 0, "an IPC BACKEND_INFO is held");
    fsbt_info_t stranger = ipc;
    stranger.context = probe->kp.ctx;
    CHECK(fsbt_backend_info(&g_trust, &stranger) == 0, "another context's is held");
    CHECK(g_answers == 0 && g_ready_calls == 0, "nothing is answered before the bind");
    fsbt_bind(&g_trust, (int32_t)fsm->ep);
    CHECK(g_answers == 2, "both are answered at the bind");
    CHECK(g_answered_context[0] == fsm->kp.ctx && g_answered_context[1] == probe->kp.ctx,
          "...in arrival order");
    CHECK(g_answers_from_holder == 1, "...only the holder's as the holder's");
    CHECK(g_ready_calls == 1, "ready is signalled after the holder's");
    CHECK(fsbt_may_unmount(&g_trust, fsm->kp.ctx), "the holder is the mount owner");
    CHECK(!fsbt_may_unmount(&g_trust, probe->kp.ctx), "...not the other context");
    CHECK(fsbt_backend_info(&g_trust, &ipc) == 0 && g_answers == 3,
          "one after the bind is answered at once");
    CHECK(g_ready_calls == 1, "ready is signalled once");

    /* On a channel: the offer is deferred until the bind, so the channel
     * BACKEND_INFO a holder sends there arrives after it. One the library holds
     * a reference for before the bind is answered at the bind. */
    reset();
    fsm = party_new(0);
    wasmos_sys_chan_t ch;
    st_t st;
    fsbt_bind(&g_trust, (int32_t)fsm->ep);
    offer(fsm, &ch, &st);
    pump();
    CHECK(st.calls == 1 && st.status == 0, "the holder's channel opens");
    party_t* fsm2 = party_new(0);
    /* fs-manager restarts: the new holder is bound by its event, and the old
     * holder's BACKEND_INFO on its still-open channel is answered as a
     * stranger's. */
    rec_t r;
    fsbt_bind(&g_trust, (int32_t)fsm2->ep);
    ask(fsm, &ch, FSMGR_IPC_BACKEND_INFO_REQ, 0, &r);
    CHECK(r.calls == 1 && r.reply[0] == 0, "a former holder's channel BACKEND_INFO names nobody");
}

/* Before the bind a context's BACKEND_INFOs are held newest only: a sender of
 * many keeps one held, and each one it replaces is answered at once (as not
 * from the holder, as any answer before the bind would be). */
static void test_only_a_contexts_newest_backend_info_is_held(void) {
    reset();
    party_t* fsm = party_new(0);
    party_t* flood = party_new(0);
    fsbt_info_t ipc;
    memset(&ipc, 0, sizeof(ipc));
    ipc.kind = FSBT_INFO_IPC;
    ipc.context = fsm->kp.ctx;
    ipc.msg.type = FSMGR_IPC_BACKEND_INFO_REQ;
    CHECK(fsbt_backend_info(&g_trust, &ipc) == 0, "the holder-to-be's is held");
    for (int i = 0; i < 1000; ++i) {
        fsbt_info_t f = ipc;
        f.context = flood->kp.ctx;
        f.msg.request_id = 100 + i;
        CHECK(fsbt_backend_info(&g_trust, &f) == 0, "a flooder's is taken");
    }
    CHECK(g_trust.held_count == 2u, "one held per context");
    CHECK(g_answers == 999 && g_answers_from_holder == 0, "each replaced one is answered at once");
    fsbt_bind(&g_trust, (int32_t)fsm->ep);
    CHECK(g_answers == 1001 && g_answers_from_holder == 1, "the held two are answered at the bind");
    CHECK(fsbt_may_unmount(&g_trust, fsm->kp.ctx), "the holder is the mount owner");
}

/* After binding: the holder up to the reserve, every other context from a
 * shared pool of 2; the opener and UNMOUNT believed only from the holder. */
static void test_admission_reserve_and_pool(void) {
    reset();
    party_t* fsm = party_new(0);
    party_t* probe = party_new(0);
    party_t* probe2 = party_new(0);
    fsbt_bind(&g_trust, (int32_t)fsm->ep);
    CHECK(FSBT_RESERVE_DEFAULT == 3u, "the reserve is control, data and a spare");
    wasmos_sys_chan_t h[FSBT_RESERVE_DEFAULT + 1u];
    st_t hs[FSBT_RESERVE_DEFAULT + 1u];
    for (uint32_t i = 0; i <= FSBT_RESERVE_DEFAULT; ++i) {
        offer(fsm, &h[i], &hs[i]);
    }
    pump();
    for (uint32_t i = 0; i < FSBT_RESERVE_DEFAULT; ++i) {
        CHECK(hs[i].calls == 1 && hs[i].status == 0, "the holder is admitted up to its reserve");
    }
    CHECK(hs[FSBT_RESERVE_DEFAULT].calls == 1 && hs[FSBT_RESERVE_DEFAULT].status == WASMOS_NOMEM,
          "...and refused past it");
    wasmos_sys_chan_t p[3];
    st_t ps[3];
    offer(probe, &p[0], &ps[0]);
    offer(probe2, &p[1], &ps[1]);
    offer(probe, &p[2], &ps[2]);
    pump();
    CHECK(ps[0].calls == 1 && ps[0].status == 0 && ps[1].calls == 1 && ps[1].status == 0,
          "two other contexts share the pool");
    CHECK(ps[2].calls == 1 && ps[2].status == WASMOS_NOMEM, "a third is NOMEM");
    rec_t r;
    CHECK(fsbt_opener_of(&g_trust, probe->kp.ctx, 5) == 0,
          "a forged opener from another context reads as 0");
    ask(fsm, &h[0], FS_IPC_OPEN_REQ, 5, &r);
    CHECK(r.calls == 1 && r.reply[0] == 5, "the holder's opener is believed");
    CHECK(!fsbt_may_unmount(&g_trust, fsm->kp.ctx), "no mount owner before a BACKEND_INFO");
    ask(fsm, &h[1], FSMGR_IPC_BACKEND_INFO_REQ, 0, &r);
    CHECK(r.calls == 1 && r.reply[0] == 1, "the holder's BACKEND_INFO names it the mount owner");
    ask(probe, &p[0], FSMGR_IPC_BACKEND_INFO_REQ, 0, &r);
    CHECK(r.calls == 1 && r.reply[0] == 0, "another context's names nobody");
    ask(fsm, &h[0], FS_IPC_OPEN_REQ, 0, &r);
    CHECK(r.reply[1] == 1, "UNMOUNT is honoured from the mount owner");
    CHECK(!fsbt_may_unmount(&g_trust, probe->kp.ctx), "...and from no other context");

    /* sysfs's reserve: control, data, a spare and 16 stream channels. */
    reset();
    fsbt_init(&g_trust, &g_bops, 0, &g_party[0].svc, FSBT_RESERVE_SYSFS);
    fsm = party_new(0);
    fsbt_bind(&g_trust, (int32_t)fsm->ep);
    wasmos_sys_chan_t s[FSBT_RESERVE_SYSFS + 1u];
    st_t ss[FSBT_RESERVE_SYSFS + 1u];
    for (uint32_t i = 0; i <= FSBT_RESERVE_SYSFS; ++i) {
        offer(fsm, &s[i], &ss[i]);
        if (i % 4 == 3) {
            pump(); /* within the library's per-lender offer window */
        }
    }
    pump();
    int opened = 0;
    for (uint32_t i = 0; i <= FSBT_RESERVE_SYSFS; ++i) {
        opened += ss[i].calls == 1 && ss[i].status == 0;
    }
    CHECK(FSBT_RESERVE_SYSFS == 19u && opened == (int)FSBT_RESERVE_SYSFS,
          "sysfs admits the holder's 19");
}

/* Part of #690: a backend serves FS requests only to fs-manager. A channel
 * from another context opens from the shared pool and is answered
 * BACKEND_INFO, but every other request on it completes FS_NOT_AUTHORIZED; a
 * request that arrives while `fs.vfs` is unbound waits in its SQ and is
 * judged at the bind. */
static void test_requests_are_served_only_from_the_holder(void) {
    reset();
    party_t* fsm = party_new(0);
    party_t* probe = party_new(0);
    fsbt_bind(&g_trust, (int32_t)fsm->ep);
    wasmos_sys_chan_t h, p;
    st_t hs, ps;
    offer(fsm, &h, &hs);
    offer(probe, &p, &ps);
    pump();
    CHECK(hs.status == 0 && ps.status == 0, "both channels open");
    rec_t r;
    ask(fsm, &h, FS_IPC_STAT_REQ, 5, &r);
    CHECK(r.calls == 1 && r.status == 0 && r.reply[0] == 5, "the holder's request is served");
    ask(probe, &p, FS_IPC_STAT_REQ, 5, &r);
    CHECK(r.calls == 1 && r.status == WASMOS_ERR_FS_NOT_AUTHORIZED, "another context's is refused");
    ask(probe, &p, WASMOS_IPC_SHUTDOWN_REQ, 0, &r);
    CHECK(r.calls == 1 && r.status == WASMOS_ERR_FS_NOT_AUTHORIZED, "...an UNMOUNT included");
    ask(probe, &p, FSMGR_IPC_BACKEND_INFO_REQ, 0, &r);
    CHECK(r.calls == 1 && r.status == 0 && r.reply[0] == 0,
          "its BACKEND_INFO is answered and names nobody");

    /* The holder ends: the probe's next request waits, and the probe's
     * context, bound as the next holder, is served. */
    g_dead[fsm->kp.ctx] = 1;
    sim_kill(&g_sim, fsm->kp.ctx);
    pump();
    CHECK(!fsbt_bound(&g_trust), "the holder's end unbinds");
    ask(probe, &p, FS_IPC_STAT_REQ, 7, &r);
    CHECK(r.calls == 0, "a request while unbound waits");
    fsbt_bind(&g_trust, (int32_t)probe->ep);
    pump();
    CHECK(r.calls == 1 && r.status == 0 && r.reply[0] == 7, "...and is served at the bind");
}

/* The holder's hangup clears the owner and restarts the resolution; a new
 * holder's offer is deferred until the old holder's channels drop; a former
 * holder's late hangup changes nothing. */
static void test_holder_hangup_and_the_next_holder(void) {
    reset();
    party_t* fsm = party_new(0);
    int32_t look = hand_subscribed();
    deliver(SVC_IPC_LOOKUP_RESP, look, (int32_t)fsm->ep, 0, 0);
    wasmos_sys_chan_t ch;
    st_t st;
    offer(fsm, &ch, &st);
    pump();
    rec_t r;
    ask(fsm, &ch, FSMGR_IPC_BACKEND_INFO_REQ, 0, &r);
    CHECK(fsbt_may_unmount(&g_trust, fsm->kp.ctx), "the holder owns the mount");

    /* A new fs-manager registers before the old one's channels are gone. */
    party_t* fsm2 = party_new(0);
    deliver(
        SVC_IPC_NAME_EVENT, 0, SVC_NAME_EVENT_BIND, (int32_t)FSBT_HAND_COOKIE, (int32_t)fsm2->ep);
    CHECK(g_trust.holder_context == fsm2->kp.ctx, "the new holder is bound");
    wasmos_sys_chan_t ch2;
    st_t st2;
    offer(fsm2, &ch2, &st2);
    pump();
    CHECK(st2.calls == 0, "its offer waits while the old holder's channels hold the reserve");
    int subs = count_sent(SVC_IPC_SUBSCRIBE_NAME_REQ);
    g_dead[fsm->kp.ctx] = 1;
    sim_kill(&g_sim, fsm->kp.ctx);
    pump();
    CHECK(st2.calls == 1 && st2.status == 0, "the old holder's channels dropped: it opens");
    CHECK(g_trust.holder_context == fsm2->kp.ctx, "a former holder's hangup changes nothing");
    CHECK(count_sent(SVC_IPC_SUBSCRIBE_NAME_REQ) == subs, "...and restarts no resolution");

    /* The holder itself ends. */
    g_dead[fsm2->kp.ctx] = 1;
    sim_kill(&g_sim, fsm2->kp.ctx);
    pump();
    CHECK(!fsbt_bound(&g_trust), "the holder's hangup unbinds");
    CHECK(!fsbt_may_unmount(&g_trust, fsm2->kp.ctx), "...and clears the mount owner");
    CHECK(count_sent(SVC_IPC_SUBSCRIBE_NAME_REQ) == subs + 1, "the resolution subscribes again");
    const sent_t* sub = last_sent(SVC_IPC_SUBSCRIBE_NAME_REQ);
    deliver(SVC_IPC_SUBSCRIBE_NAME_RESP, sub ? sub->request_id : 0, 0, 0, 0);
    CHECK(count_sent(SVC_IPC_LOOKUP_REQ) == 2, "...and looks up again once accepted");
}

/* The watch form: the holder's hangup stops the watch and starts a new one,
 * which subscribes and looks up again. */
static void test_holder_hangup_restarts_the_watch(void) {
    reset();
    wasmos_sys_event_loop_t loop;
    memset(&loop, 0, sizeof(loop));
    wasmos_sys_svc_watch_set_t set;
    memset(&set, 0, sizeof(set));
    set.loop = &loop;
    party_t* fsm = party_new(0);
    (void)set;
    CHECK(fsbt_watch_start_loop(&g_trust, &loop, PROC_EP) == 0,
          "the watch is started on a set of the unit's own");
    CHECK(g_watch && g_watch->set == &g_trust.own_set && g_trust.own_set.loop == &loop &&
              g_trust.own_set.proc_endpoint == PROC_EP,
          "...bound to the loop and the process manager");
    g_watch->on_bind(g_watch->user, g_watch, (int32_t)fsm->ep);
    CHECK(fsbt_bound(&g_trust), "bound");
    fsbt_on_hangup(&g_trust, WASMOS_SYS_CHAN_NO_ENDPOINT, fsm->kp.ctx);
    CHECK(!fsbt_bound(&g_trust), "the holder's hangup unbinds");
    CHECK(g_watch_stops == 1 && g_watch_starts == 2, "the watch is stopped and started again");
}

int main(void) {
    test_unbound_defers_offers_and_believes_no_opener();
    test_registered_before_binds_from_the_lookup();
    test_registered_after_binds_from_the_event_and_rebinds();
    test_a_forged_event_or_answer_binds_nothing();
    test_a_dead_endpoint_binds_nothing();
    test_refused_requests_are_resent_on_the_next_turn();
    test_a_failed_watch_restarts_from_the_timer();
    test_a_lenders_fifth_deferred_offer_is_nomem();
    test_backend_info_before_the_bind_is_held();
    test_only_a_contexts_newest_backend_info_is_held();
    test_admission_reserve_and_pool();
    test_requests_are_served_only_from_the_holder();
    test_holder_hangup_and_the_next_holder();
    test_holder_hangup_restarts_the_watch();
    printf("test_fs_backend_trust: %d checks, %d failures\n", g_checks, g_failures);
    return g_failures == 0 ? 0 : 1;
}
