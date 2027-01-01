/* test_libsys_chan.c -- host tests for the completion-channel library
 * (wasmos/chan.h, src/libsys/common/chan.c;
 * docs/architecture/33-completion-ports.md).
 *
 * The client and service cores reach the kernel only through the
 * wasmos_sys_chan_kops_t table, so this file runs them unmodified over a
 * simulated kernel of several parties: transfer objects whose bytes both sides
 * share (a mapping returns the same memory), borrows with lender, borrower,
 * rights and an upstream borrow, notification endpoints with ring grants,
 * message endpoints with inboxes, the owed BORROW_OFFER notice of an OFFER
 * borrow together with the context watch on its lender, peer-await hangups,
 * and the end of a party (its objects released, every borrow of it revoked by
 * cascade, its hangups posted). Injection flags make a mapping, a grant or an
 * unborrow fail the way the kernel does.
 *
 * MODELLING NOTE. Every party runs on this one thread and pump() takes the
 * turns: it hands each party its queued messages and then runs its poll, for a
 * fixed number of rounds. A step another CPU would take concurrently happens
 * at the next turn instead. The ring index ordering (wasmos/ringbuf.h) is
 * covered by test_ringbuf; this file covers the protocol above it. */

#include "chan_sim.h"
#include "wasmos/chan.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "wasmos_constants.h"
#include "wasmos_opcodes.h"

static int g_failures;
static int g_checks;

/* The ASan arm (test_libsys_chan_asan) checks every access of the library's
 * ops, handles and channels. Client and service cores live as long as their
 * process and have no teardown, so the cores each case leaves behind are not
 * leaks; leak detection is off. */
const char* __asan_default_options(void);  // NOLINT(bugprone-reserved-identifier): ASan's hook
const char* __asan_default_options(void) { // NOLINT(bugprone-reserved-identifier)
    return "detect_leaks=0";
}

#define CHECK(cond, msg)                                                                           \
    do {                                                                                           \
        g_checks++;                                                                                \
        if (!(cond)) {                                                                             \
            g_failures++;                                                                          \
            printf("  [FAIL] %s (%s:%d)\n", (msg), __FILE__, __LINE__);                            \
        }                                                                                          \
    } while (0)

typedef struct {
    kparty_t kp;
    uint32_t ep; /* the party's message endpoint */
    wasmos_sys_chan_client_t cl;
    wasmos_sys_chan_service_t svc;
    int is_client;
    int is_service;
} party_t;

static party_t g_party[4];
static int g_nparty;

/* The service's test behaviour. */
#define REQ_ECHO 0  /* complete at once: the payload as the result, reply[0] = opcode + 1 */
#define REQ_HOLD 1  /* keep the reference; the test completes it */
#define REQ_DEFER 2 /* answer DEFER */

typedef struct {
    /* Run inside on_request before it answers (a nested poll). */
    void (*hook)(wasmos_sys_chan_service_t* svc, const wasmos_sys_chan_req_t* req);
    wasmos_sys_chan_svc_chan_t* dropped[16];
    wasmos_sys_chan_svc_chan_t* held_chan[64];
    int req_mode;
    int open_defer; /* on_open answers DEFER while set */
    int32_t open_rc;
    int nheld;
    int norder;
    int opens, drops, unmaps;
    int drop_completes; /* on_drop completes every held request (a relay's cancels) */
    uint32_t held_token[64];
    uint32_t held_opcode[64];
    wasmos_sys_chan_req_ref_t held[64];
    char next_tag; /* tag the next accepted channel gets */
    uint8_t last_payload[16];
    char order[128]; /* the channel tag (svc_chan->user) of every record taken */
} tsvc_t;

static tsvc_t g_tsvc[4];
static int g_dead[8]; /* parties killed: they take no more turns */

static int32_t t_on_open(wasmos_sys_chan_service_t* svc, wasmos_sys_chan_svc_chan_t* chan,
                         uint32_t context, void* user) {
    tsvc_t* t = user;
    (void)svc;
    (void)context;
    if (t->open_defer) {
        return WASMOS_SYS_CHAN_DEFER;
    }
    if (t->open_rc) {
        return t->open_rc;
    }
    t->opens++;
    chan->user = (void*)(uintptr_t)(t->next_tag ? t->next_tag++ : 'A');
    return 0;
}

static int32_t t_on_request(wasmos_sys_chan_service_t* svc, const wasmos_sys_chan_req_t* req,
                            void* user) {
    tsvc_t* t = user;
    if (t->hook) {
        t->hook(svc, req);
    }
    if (t->req_mode == REQ_DEFER) {
        return WASMOS_SYS_CHAN_DEFER;
    }
    if (t->norder < (int)sizeof(t->order) - 1) {
        t->order[t->norder++] = (char)(uintptr_t)req->chan->user;
    }
    memcpy(t->last_payload, req->payload, req->length < 16 ? req->length : 16);
    if (t->req_mode == REQ_HOLD) {
        t->held[t->nheld] = req->ref;
        t->held_token[t->nheld] = req->token;
        t->held_opcode[t->nheld] = req->opcode;
        t->held_chan[t->nheld] = req->chan;
        t->nheld++;
        return 0;
    }
    uint32_t reply[4] = {req->opcode + 1u, req->length, req->result_target, 0};
    uint32_t n = req->length < req->result_max ? req->length : req->result_max;
    (void)wasmos_sys_chan_complete(svc, req->ref, 0, reply, req->payload, n);
    return 0;
}

static void t_on_drop(wasmos_sys_chan_service_t* svc, wasmos_sys_chan_svc_chan_t* chan,
                      uint32_t context, void* user) {
    tsvc_t* t = user;
    (void)svc;
    (void)context;
    if (t->drops < 16) {
        t->dropped[t->drops] = chan;
    }
    t->drops++;
    if (t->drop_completes) {
        for (int i = 0; i < t->nheld; ++i) {
            (void)wasmos_sys_chan_complete(svc, t->held[i], WASMOS_ERR_CHAN_CANCELLED, 0, 0, 0);
        }
        t->nheld = 0;
    }
}

static void t_on_unmap(wasmos_sys_chan_service_t* svc, wasmos_sys_chan_svc_chan_t* chan,
                       uint32_t context, void* user) {
    tsvc_t* t = user;
    (void)svc;
    (void)chan;
    (void)context;
    t->unmaps++;
}

static const wasmos_sys_chan_service_ops_t g_tops = {
    t_on_open, t_on_request, t_on_drop, t_on_unmap};

static void sim_reset(void) {
    sim_clear();
    memset(g_party, 0, sizeof(g_party));
    memset(g_tsvc, 0, sizeof(g_tsvc));
    memset(g_dead, 0, sizeof(g_dead));
    g_nparty = 0;
}

static party_t* party_new(void) {
    party_t* p = &g_party[g_nparty];
    p->kp.s = &g_sim;
    p->kp.ctx = (uint32_t)(g_nparty + 1);
    p->ep = sim_ep_create(&g_sim, p->kp.ctx, 0);
    g_nparty++;
    return p;
}

static party_t* client_new(void) {
    party_t* p = party_new();
    p->is_client = 1;
    CHECK(wasmos_sys_chan_client_init_ops(&p->cl, &g_kops, &p->kp, p->ep) == 0, "client init");
    return p;
}

static void service_start(party_t* p, const wasmos_sys_chan_limits_t* limits) {
    p->is_service = 1;
    tsvc_t* t = &g_tsvc[p - g_party];
    CHECK(wasmos_sys_chan_service_init_ops(&p->svc, &g_kops, &p->kp, limits, &g_tops, t) == 0,
          "service init");
}

static party_t* service_new(uint32_t protocol) {
    party_t* p = party_new();
    wasmos_sys_chan_limits_t l;
    memset(&l, 0, sizeof(l));
    l.protocol = protocol;
    service_start(p, &l);
    return p;
}

static tsvc_t* tsvc_of(party_t* p) {
    return &g_tsvc[p - g_party];
}

/* One party's turn: its messages, then its polls. */
static void party_turn(party_t* p) {
    if (g_dead[p->kp.ctx]) {
        return;
    }
    sep_t* e = sim_ep(&g_sim, p->ep);
    while (e && e->n) {
        wasmos_sys_chan_msg_t m = e->inbox[e->head];
        e->head = (e->head + 1) % SIM_INBOX;
        e->n--;
        int taken = 0;
        if (p->is_service) {
            taken = wasmos_sys_chan_service_on_message(&p->svc, &m);
        }
        if (!taken && p->is_client) {
            (void)wasmos_sys_chan_client_on_message(&p->cl, &m);
        }
    }
    if (p->is_service) {
        wasmos_sys_chan_service_poll(&p->svc);
    }
    if (p->is_client) {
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

static void kill_party(party_t* p) {
    g_dead[p->kp.ctx] = 1;
    sim_kill(&g_sim, p->kp.ctx);
}

/* --- client-side recorders --- */

typedef struct {
    int calls;
    int32_t status;
    uint32_t reply[4];
    uint32_t len;
    uint8_t data[1024];
    wasmos_sys_chan_op_t* op; /* kept only while it holds a slice */
    int borrow_live_at_cb;    /* a probe the callback fills (attachment tests) */
    uint32_t probe_borrow;
} rec_t;

static void rec_cb(void* user, wasmos_sys_chan_op_t* op) {
    rec_t* r = user;
    r->calls++;
    r->status = op->status;
    memcpy(r->reply, op->reply, sizeof(r->reply));
    r->len = op->result_length;
    if (op->result && op->result_length <= sizeof(r->data)) {
        memcpy(r->data, op->result, op->result_length);
    }
    r->op = op->holds_slice ? op : 0;
    if (r->probe_borrow) {
        r->borrow_live_at_cb = sim_borrow(&g_sim, r->probe_borrow) != 0;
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

static int open_chan(party_t* c, wasmos_sys_chan_t* chan, party_t* s, uint32_t protocol,
                     const wasmos_sys_chan_params_t* params, st_t* st) {
    int32_t rc = wasmos_sys_chan_open_cb(&c->cl, chan, s->ep, protocol, params, 0, st_cb, st);
    if (rc != 0) {
        return rc;
    }
    pump();
    return st->calls == 1 ? st->status : WASMOS_ERR_CHAN_PENDING;
}

static int live_bufs_of(uint32_t ctx) {
    int n = 0;
    for (int i = 0; i < g_sim.nbufs; ++i) {
        n += g_sim.bufs[i].live && g_sim.bufs[i].owner == ctx;
    }
    return n;
}

static int live_borrows_to(uint32_t ctx) {
    int n = 0;
    for (int i = 0; i < g_sim.nborrows; ++i) {
        n += g_sim.borrows[i].live && g_sim.borrows[i].borrower == ctx;
    }
    return n;
}

static int mapped_by(uint32_t ctx) {
    int n = 0;
    for (int i = 0; i < g_sim.nborrows; ++i) {
        if (g_sim.borrows[i].borrower == ctx) {
            n += g_sim.borrows[i].mapped;
        }
    }
    return n;
}

static uint32_t notifies(uint32_t ep) {
    return g_sim.eps[ep - EP_BASE].notifies;
}

#define PROTO 0x51u

/* ===================================================================== */
/* Opening                                                               */
/* ===================================================================== */

/* An open the service accepts: the service maps both rings, grants a ring on
 * its doorbell, answers 0 with its doorbell; the client releases the
 * descriptor and is OPEN. One request then makes the round trip with its
 * inline result, opcode and reply words. */
static void test_open_and_inline_round_trip(void) {
    sim_reset();
    party_t* c = client_new();
    party_t* s = service_new(PROTO);
    wasmos_sys_chan_t chan;
    st_t st = {0, 1};
    CHECK(open_chan(c, &chan, s, PROTO, 0, &st) == 0, "open accepted");
    CHECK(chan.state == WASMOS_SYS_CHAN_OPEN, "channel is open");
    CHECK(chan.service_doorbell == s->svc.doorbell, "service doorbell taken from the answer");
    CHECK(chan.desc_id == 0, "descriptor released after the answer");
    CHECK(mapped_by(s->kp.ctx) == 2, "service maps exactly the two rings");
    CHECK(tsvc_of(s)->opens == 1, "on_open ran once");
    CHECK(s->svc.chan_count == 1, "service keeps one channel");

    rec_t r;
    memset(&r, 0, sizeof(r));
    CHECK(wasmos_sys_chan_submit_cb(&chan, 0, 0x77, "hello", 5, 64, 0, 0, rec_cb, &r) == 0,
          "submit inline");
    pump();
    CHECK(r.calls == 1, "callback ran once");
    CHECK(r.status == 0, "status 0");
    CHECK(r.reply[0] == 0x78 && r.reply[1] == 5, "reply words carried");
    CHECK(r.reply[2] == WASMOS_CHAN_RESULT_INLINE, "small result goes inline");
    CHECK(r.len == 5 && memcmp(r.data, "hello", 5) == 0, "inline result carried");
    CHECK(chan.outstanding == 0, "slot given back");
    pump();
    CHECK(r.calls == 1, "callback never runs twice");
}

/* A refused open: the service's code reaches on_open and every buffer the
 * open made is released. BAD_OPEN carries the service's limits. */
static void test_open_refusals(void) {
    sim_reset();
    party_t* c = client_new();
    party_t* s = service_new(PROTO);
    wasmos_sys_chan_t chan;
    st_t st = {0, 1};
    CHECK(open_chan(c, &chan, s, PROTO + 1, 0, &st) == WASMOS_ERR_CHAN_WRONG_PROTOCOL,
          "wrong protocol refused");
    CHECK(chan.state == WASMOS_SYS_CHAN_CLOSED, "refused channel is closed");
    CHECK(live_bufs_of(c->kp.ctx) == 0, "refused open releases every buffer");
    CHECK(mapped_by(s->kp.ctx) == 0, "service mapped nothing");

    wasmos_sys_chan_params_t p;
    memset(&p, 0, sizeof(p));
    p.sq_bytes = 128u * 1024u;
    st.calls = 0;
    CHECK(open_chan(c, &chan, s, PROTO, &p, &st) == WASMOS_ERR_CHAN_BAD_OPEN,
          "over the limits refused");
    CHECK(chan.answer.limit_sq_bytes == WASMOS_CHAN_LIMIT_DEFAULT_SQ_BYTES,
          "BAD_OPEN writes the service's limits");
    CHECK(chan.answer.limit_channels == WASMOS_CHAN_LIMIT_DEFAULT_CHANNELS, "channel limit too");
    CHECK(live_bufs_of(c->kp.ctx) == 0, "buffers released");

    p.sq_bytes = 100; /* not a power of two */
    CHECK(wasmos_sys_chan_open_cb(&c->cl, &chan, s->ep, PROTO, &p, 0, st_cb, &st) ==
              WASMOS_ERR_CHAN_BAD_OPEN,
          "params that do not fit each other are refused at the call");

    tsvc_of(s)->open_rc = WASMOS_NOMEM;
    st.calls = 0;
    CHECK(open_chan(c, &chan, s, PROTO, 0, &st) == WASMOS_NOMEM,
          "on_open's refusal reaches on_open");
    tsvc_of(s)->open_rc = 0;

    g_sim.fail_map = 1;
    st.calls = 0;
    CHECK(open_chan(c, &chan, s, PROTO, 0, &st) == WASMOS_NOMEM, "a mapping failure is NOMEM");
    CHECK(mapped_by(s->kp.ctx) == 0, "the failed open unmapped what it mapped");
    CHECK(tsvc_of(s)->drops == 1, "the failed open is reported dropped to the service");

    st.calls = 0;
    CHECK(open_chan(c, &chan, s, PROTO, 0, &st) == 0, "a later open succeeds");
}

/* A descriptor whose client doorbell another context owns is refused
 * NOT_LENT: a client cannot direct the service's rings at someone else. The
 * client writes its descriptor as it likes, so the forgery is made in it. */
static void test_open_foreign_doorbell(void) {
    sim_reset();
    party_t* c = client_new();
    party_t* other = client_new();
    party_t* s = service_new(PROTO);
    wasmos_sys_chan_t chan;
    st_t st = {0, 1};
    CHECK(wasmos_sys_chan_open_cb(&c->cl, &chan, s->ep, PROTO, 0, 0, st_cb, &st) == 0, "open");
    wasmos_chan_open_t* d = (wasmos_chan_open_t*)chan.desc_base;
    d->client_doorbell = other->cl.doorbell;
    pump();
    CHECK(st.calls == 1 && st.status == WASMOS_ERR_CHAN_NOT_LENT, "foreign doorbell refused");
    CHECK(mapped_by(s->kp.ctx) == 0, "nothing mapped");
}

/* A grant the kernel refuses after the service accepted is answered NOMEM and
 * reported dropped, with the mapping undone. */
static void test_open_grant_full(void) {
    sim_reset();
    party_t* c = client_new();
    party_t* s = service_new(PROTO);
    wasmos_sys_chan_t chan;
    st_t st = {0, 1};
    CHECK(wasmos_sys_chan_open_cb(&c->cl, &chan, s->ep, PROTO, 0, 0, st_cb, &st) == 0, "open");
    g_sim.fail_grant_full = 1;
    pump();
    CHECK(st.calls == 1 && st.status == WASMOS_NOMEM, "grant FULL answers NOMEM");
    CHECK(mapped_by(s->kp.ctx) == 0, "mapping undone");
    CHECK(tsvc_of(s)->drops == 1, "accepted then failed: on_drop runs");
    CHECK(live_bufs_of(c->kp.ctx) == 0, "client released everything");
}

/* ===================================================================== */
/* Result space and backlog                                              */
/* ===================================================================== */

/* A result over inline_bytes goes to a slice of the result buffer, readable
 * until released; with the buffer exhausted a SLICE request waits while an
 * INLINE request behind it is admitted. */
static void test_slice_results_and_backlog(void) {
    sim_reset();
    party_t* c = client_new();
    party_t* s = service_new(PROTO);
    wasmos_sys_chan_params_t p;
    memset(&p, 0, sizeof(p));
    p.inline_bytes = 16;
    p.result_bytes = 256;
    wasmos_sys_chan_t chan;
    st_t st = {0, 1};
    CHECK(open_chan(c, &chan, s, PROTO, &p, &st) == 0, "open with a result buffer");
    char big[200];
    memset(big, 'x', sizeof(big));
    rec_t a, b, d;
    memset(&a, 0, sizeof(a));
    memset(&b, 0, sizeof(b));
    memset(&d, 0, sizeof(d));
    CHECK(wasmos_sys_chan_submit_cb(&chan, 0, 1, big, sizeof(big), 200, 0, 0, rec_cb, &a) == 0,
          "slice submit");
    pump();
    CHECK(a.calls == 1 && a.status == 0 && a.len == 200, "slice result delivered");
    CHECK(a.reply[2] == WASMOS_CHAN_RESULT_SLICE, "the request went SLICE");
    CHECK(a.op != 0 && a.op->result == chan.res_base + a.op->result_offset,
          "result points into the result buffer");
    CHECK(memcmp(a.data, big, 200) == 0, "slice bytes");

    /* 56 bytes left: a second 200-byte slice waits; an inline one passes. */
    tsvc_of(s)->req_mode = REQ_ECHO;
    CHECK(wasmos_sys_chan_submit_cb(&chan, 0, 2, big, 100, 200, 0, 0, rec_cb, &b) == 0,
          "second slice submit");
    CHECK(wasmos_sys_chan_submit_cb(&chan, 0, 3, "hi", 2, 8, 0, 0, rec_cb, &d) == 0,
          "inline submit behind it");
    pump();
    CHECK(b.calls == 0, "slice request waits for space");
    CHECK(d.calls == 1 && d.status == 0, "inline request is not blocked by the slice queue");
    wasmos_sys_chan_release_result(&chan, a.op);
    pump();
    CHECK(b.calls == 1 && b.status == 0 && b.len == 100, "released slice admits the waiter");
    wasmos_sys_chan_release_result(&chan, b.op);
    CHECK(chan.hole_count == 1 && chan.holes[0].length == 256, "holes merge back to one");

    CHECK(wasmos_sys_chan_submit_cb(&chan, 0, 4, 0, 0, 300, 0, 0, rec_cb, &d) ==
              WASMOS_ERR_CHAN_NO_CAPACITY,
          "a result over result_bytes can never be admitted");
    CHECK(wasmos_sys_chan_submit_cb(&chan, 0, 4, big, 2000, 8, 0, 0, rec_cb, &d) ==
              WASMOS_ERR_CHAN_NO_CAPACITY,
          "a payload over max_request can never be admitted");
}

/* A callback that reads its SLICE result and releases it at once, as the
 * header allows: the release gives the slice back and the op is freed once,
 * after the callback returns -- never under it (the library reads the op when
 * the callback returns). The same through a caller's record (the futures
 * form's view). ASan (test_libsys_chan_asan) catches a use after free. */
typedef struct {
    wasmos_sys_chan_t* chan;
    int calls;
    uint8_t first;
} rel_t;

static void release_in_cb(void* user, wasmos_sys_chan_op_t* op) {
    rel_t* r = user;
    r->calls++;
    r->first = op->result && op->result_length ? op->result[0] : 0;
    wasmos_sys_chan_release_result(r->chan, op);
}

static void test_release_result_inside_the_callback(void) {
    sim_reset();
    party_t* c = client_new();
    party_t* s = service_new(PROTO);
    wasmos_sys_chan_params_t p;
    memset(&p, 0, sizeof(p));
    p.inline_bytes = 16;
    p.result_bytes = 256;
    wasmos_sys_chan_t chan;
    st_t st = {0, 1};
    CHECK(open_chan(c, &chan, s, PROTO, &p, &st) == 0, "open with a result buffer");
    char big[200];
    memset(big, 'q', sizeof(big));
    rel_t r = {&chan, 0, 0};
    for (int i = 0; i < 3; ++i) {
        CHECK(wasmos_sys_chan_submit_cb(
                  &chan, 0, 1, big, sizeof(big), 200, 0, 0, release_in_cb, &r) == 0,
              "slice submit (library op)");
        pump();
    }
    CHECK(r.calls == 3 && r.first == 'q', "each result read in its callback");
    CHECK(chan.done_slices == 0 && chan.hole_count == 1 && chan.holes[0].length == 256,
          "every slice given back");
    rel_t v = {&chan, 0, 0};
    wasmos_sys_chan_op_t view;
    for (int i = 0; i < 3; ++i) {
        CHECK(wasmos_sys_chan_submit_cb(
                  &chan, &view, 1, big, sizeof(big), 200, 0, 0, release_in_cb, &v) == 0,
              "slice submit (caller's record)");
        pump();
    }
    CHECK(v.calls == 3 && v.first == 'q', "each viewed result read in its callback");
    CHECK(chan.done_slices == 0 && chan.hole_count == 1 && chan.holes[0].length == 256,
          "every viewed slice given back");
}

/* A callback that submits again on the channel whose end it reports: during
 * the channel's end (the service died) the submission is refused with
 * WASMOS_ERR_CHAN_CLOSED, so the end runs each callback once and finishes. */
typedef struct {
    wasmos_sys_chan_t* chan;
    int calls;
    int32_t last_rc;
} resub_t;

static void resubmit_cb(void* user, wasmos_sys_chan_op_t* op) {
    resub_t* r = user;
    (void)op;
    if (++r->calls < 1000) {
        r->last_rc = wasmos_sys_chan_submit_cb(r->chan, 0, 1, "x", 1, 8, 0, 0, resubmit_cb, r);
    }
}

static void test_resubmit_while_the_channel_ends(void) {
    sim_reset();
    party_t* c = client_new();
    party_t* s = service_new(PROTO);
    wasmos_sys_chan_t chan;
    st_t st = {0, 1};
    CHECK(open_chan(c, &chan, s, PROTO, 0, &st) == 0, "open");
    tsvc_of(s)->req_mode = REQ_HOLD;
    resub_t r = {&chan, 0, 0};
    CHECK(wasmos_sys_chan_submit_cb(&chan, 0, 1, "x", 1, 8, 0, 0, resubmit_cb, &r) == 0, "submit");
    pump();
    CHECK(tsvc_of(s)->nheld == 1, "the service holds it");
    kill_party(s);
    party_turn(c);
    CHECK(r.calls == 1, "one end, one callback");
    CHECK(r.last_rc == WASMOS_ERR_CHAN_CLOSED, "its resubmission is refused");
    CHECK(chan.state == WASMOS_SYS_CHAN_CLOSED && !chan.admitted && !chan.wait_head,
          "the channel ended holding nothing");
}

/* A service that completes a request, publishes it and ends before the client
 * reads its CQ: the client takes the service's hangup first (one turn: messages
 * before polls), and the completion already in the client's own CQ still
 * reaches the request -- status 0 and its reply, not WASMOS_PEER_GONE (doc 33,
 * "Teardown"). fs-manager's unmount relies on it: the backend answers the
 * quiesce and exits. */
static void test_a_completion_published_before_the_service_ends_is_delivered(void) {
    sim_reset();
    party_t* c = client_new();
    party_t* s = service_new(PROTO);
    wasmos_sys_chan_t chan;
    st_t st = {0, 1};
    CHECK(open_chan(c, &chan, s, PROTO, 0, &st) == 0, "open");
    tsvc_of(s)->req_mode = REQ_HOLD;
    rec_t a;
    memset(&a, 0, sizeof(a));
    CHECK(wasmos_sys_chan_submit_cb(&chan, 0, 1, "x", 1, 8, 0, 0, rec_cb, &a) == 0, "submit");
    pump();
    CHECK(tsvc_of(s)->nheld == 1, "the service holds it");
    const uint32_t reply[4] = {7u, 0u, 0u, 0u};
    CHECK(wasmos_sys_chan_complete(&s->svc, tsvc_of(s)->held[0], 0, reply, 0, 0) == 0,
          "the service completes it");
    tsvc_of(s)->nheld = 0;
    wasmos_sys_chan_service_flush(&s->svc);
    kill_party(s);
    party_turn(c);
    CHECK(a.calls == 1, "the request ends once");
    CHECK(a.status == 0 && a.reply[0] == 7u, "with the published completion, not PEER_GONE");
    CHECK(chan.state == WASMOS_SYS_CHAN_CLOSED, "and the channel ends at the hangup");
}

/* A service that moves the SQ read index it owns out of range: the channel
 * closes with WASMOS_ERR_CHAN_PROTOCOL, and the request it was admitting ends
 * with that status through its callback, held by no queue. */
static void test_a_corrupt_sq_read_ends_the_waiting_request(void) {
    sim_reset();
    party_t* c = client_new();
    party_t* s = service_new(PROTO);
    wasmos_sys_chan_t chan;
    st_t st = {0, 1};
    CHECK(open_chan(c, &chan, s, PROTO, 0, &st) == 0, "open");
    chan.sq.hdr->read = chan.sq.my_write + 3u * chan.sq.capacity;
    rec_t a;
    memset(&a, 0, sizeof(a));
    int32_t rc = wasmos_sys_chan_submit_cb(&chan, 0, 1, "x", 1, 8, 0, 0, rec_cb, &a);
    CHECK(rc == 0 || rc == WASMOS_ERR_CHAN_PROTOCOL, "submit taken or refused as protocol");
    CHECK(chan.state != WASMOS_SYS_CHAN_OPEN, "the channel closes");
    CHECK(!chan.wait_head && !chan.slice_head, "no request is left queued");
    CHECK(rc != 0 || (a.calls == 1 && a.status == WASMOS_ERR_CHAN_PROTOCOL),
          "a taken request ends with PROTOCOL");
    pump();
    CHECK(rc != 0 || a.calls == 1, "and ends once");
}

/* A client's hangup reaches the service outside a scan, and on_drop completes
 * the channel's held requests (a relay cancelling its forwarded work): the
 * last completion leaves the channel without handles while svc_drop still
 * runs, and the channel is freed once, after on_drop returns. ASan
 * (test_libsys_chan_asan) catches a use after free. */
static void test_on_drop_completes_outside_a_scan(void) {
    sim_reset();
    party_t* c = client_new();
    party_t* s = service_new(PROTO);
    wasmos_sys_chan_t chan;
    st_t st = {0, 1};
    CHECK(open_chan(c, &chan, s, PROTO, 0, &st) == 0, "open");
    tsvc_of(s)->req_mode = REQ_HOLD;
    tsvc_of(s)->drop_completes = 1;
    rec_t a, b;
    memset(&a, 0, sizeof(a));
    memset(&b, 0, sizeof(b));
    CHECK(wasmos_sys_chan_submit_cb(&chan, 0, 1, "x", 1, 8, 0, 0, rec_cb, &a) == 0, "submit a");
    CHECK(wasmos_sys_chan_submit_cb(&chan, 0, 2, "y", 1, 8, 0, 0, rec_cb, &b) == 0, "submit b");
    pump();
    CHECK(tsvc_of(s)->nheld == 2, "the service holds both");
    kill_party(c);
    party_turn(s);
    CHECK(tsvc_of(s)->drops == 1 && tsvc_of(s)->nheld == 0, "dropped once, both completed");
    CHECK(s->svc.chan_count == 0u, "the channel is gone");
}

/* A client that moves its SQ write index back while the service handles a
 * record, and forward again before that channel's next turn (here: while the
 * service handles another channel's record in the same pass), makes the
 * record's consume fail: the service drops the channel rather than take the
 * same record again. */
static uint32_t g_saved_write;
static wasmos_sys_chan_svc_chan_t* g_moved_chan;
static int g_restored;
static void move_write_back(wasmos_sys_chan_service_t* svc, const wasmos_sys_chan_req_t* req) {
    (void)svc;
    char tag = (char)(uintptr_t)req->chan->user;
    if (tag == 'A' && !g_moved_chan) {
        g_moved_chan = req->chan;
        g_saved_write = req->chan->sq.hdr->write;
        req->chan->sq.hdr->write = req->chan->sq.my_read + 2u;
    } else if (tag == 'B' && g_moved_chan && !g_restored) {
        g_restored = 1;
        g_moved_chan->sq.hdr->write = g_saved_write;
    }
}

static void test_a_record_whose_consume_fails_is_not_taken_again(void) {
    sim_reset();
    g_moved_chan = 0;
    g_restored = 0;
    party_t* c = client_new();
    party_t* s = service_new(PROTO);
    tsvc_of(s)->next_tag = 'A';
    wasmos_sys_chan_t ca, cb;
    st_t sa = {0, 1}, sb = {0, 1};
    CHECK(open_chan(c, &ca, s, PROTO, 0, &sa) == 0, "open A");
    CHECK(open_chan(c, &cb, s, PROTO, 0, &sb) == 0, "open B");
    tsvc_of(s)->req_mode = REQ_HOLD;
    tsvc_of(s)->hook = move_write_back;
    rec_t a, b;
    memset(&a, 0, sizeof(a));
    memset(&b, 0, sizeof(b));
    CHECK(wasmos_sys_chan_submit_cb(&ca, 0, 1, "x", 1, 8, 0, 0, rec_cb, &a) == 0, "submit A");
    CHECK(wasmos_sys_chan_submit_cb(&cb, 0, 2, "y", 1, 8, 0, 0, rec_cb, &b) == 0, "submit B");
    wasmos_sys_chan_flush(&ca);
    wasmos_sys_chan_flush(&cb);
    party_turn(s);
    CHECK(g_moved_chan && g_restored, "A's index moved back and forward around B's record");
    int a_taken = 0;
    for (int i = 0; i < tsvc_of(s)->nheld; ++i) {
        a_taken += tsvc_of(s)->held_opcode[i] == 1u;
    }
    CHECK(a_taken == 1, "A's record is taken once");
    CHECK(tsvc_of(s)->drops == 1 && tsvc_of(s)->dropped[0] == g_moved_chan,
          "A's channel is dropped");
}

/* A request too large for the SQ room left after the service's wake arms
 * the wait again: the wake answered the first wait, so without a new one the
 * service would never ring for the space it frees next (ringbuf.h,
 * wasmos_ringbuf_arm_space: "arm again if the ring fills"). */
static int g_space_taken;
static tsvc_t* g_space_svc;
static void hold_first_defer_rest(wasmos_sys_chan_service_t* svc,
                                  const wasmos_sys_chan_req_t* req) {
    (void)svc;
    (void)req;
    g_space_svc->req_mode = g_space_taken++ == 0 ? REQ_HOLD : REQ_DEFER;
}

static void test_a_woken_producer_still_short_of_room_arms_again(void) {
    sim_reset();
    g_space_taken = 0;
    party_t* c = client_new();
    party_t* s = service_new(PROTO);
    wasmos_sys_chan_params_t p;
    memset(&p, 0, sizeof(p));
    p.sq_bytes = 256;
    p.max_request = 200;
    wasmos_sys_chan_t chan;
    st_t st = {0, 1};
    CHECK(open_chan(c, &chan, s, PROTO, &p, &st) == 0, "open with a 256-byte SQ");
    g_space_svc = tsvc_of(s);
    tsvc_of(s)->hook = hold_first_defer_rest;
    static char payload[200];
    rec_t a, b, d;
    memset(&a, 0, sizeof(a));
    memset(&b, 0, sizeof(b));
    memset(&d, 0, sizeof(d));
    /* A 132 bytes and B 92 bytes leave 32; C needs 182. */
    CHECK(wasmos_sys_chan_submit_cb(&chan, 0, 1, payload, 100, 8, 0, 0, rec_cb, &a) == 0, "A");
    CHECK(wasmos_sys_chan_submit_cb(&chan, 0, 2, payload, 60, 8, 0, 0, rec_cb, &b) == 0, "B");
    CHECK(wasmos_sys_chan_submit_cb(&chan, 0, 3, payload, 150, 8, 0, 0, rec_cb, &d) == 0, "C");
    CHECK(chan.wait_head != 0, "C waits for room");
    wasmos_sys_chan_flush(&chan);
    /* The service takes A (164 free) and defers B, then rings for the wait. */
    party_turn(s);
    CHECK(tsvc_of(s)->nheld == 1, "A taken, B deferred");
    party_turn(c);
    CHECK(chan.wait_head != 0, "C still waits: 164 bytes free");
    CHECK(chan.sq.hdr->space_wanted != chan.sq.hdr->space_answered,
          "and a wait for room is armed again");
}

/* Fixed chunks: each SLICE takes one chunk whatever its size. */
static void test_fixed_chunks(void) {
    sim_reset();
    party_t* c = client_new();
    party_t* s = service_new(PROTO);
    wasmos_sys_chan_params_t p;
    memset(&p, 0, sizeof(p));
    p.inline_bytes = 16;
    p.result_bytes = 256;
    p.result_chunk = 128;
    wasmos_sys_chan_t chan;
    st_t st = {0, 1};
    CHECK(open_chan(c, &chan, s, PROTO, &p, &st) == 0, "open with chunks");
    tsvc_of(s)->req_mode = REQ_HOLD;
    rec_t r[3];
    memset(r, 0, sizeof(r));
    for (int i = 0; i < 3; ++i) {
        CHECK(wasmos_sys_chan_submit_cb(&chan, 0, 1, "x", 1, 64, 0, 0, rec_cb, &r[i]) == 0,
              "chunk submit");
    }
    pump();
    CHECK(tsvc_of(s)->nheld == 2, "two chunks, two admitted");
    CHECK(chan.slice_head != 0, "third waits for a chunk");
    CHECK(wasmos_sys_chan_submit_cb(&chan, 0, 1, "x", 1, 200, 0, 0, rec_cb, &r[0]) ==
              WASMOS_ERR_CHAN_NO_CAPACITY,
          "a result over the chunk is never admitted");
    CHECK(wasmos_sys_chan_complete(&s->svc, tsvc_of(s)->held[0], 0, 0, 0, 0) == 0, "complete");
    pump();
    CHECK(r[0].calls == 1 && r[0].len == 0, "empty slice result");
    CHECK(tsvc_of(s)->nheld == 3, "a chunk freed by an empty result admits the waiter");
}

/* At most cq_entries - 1 requests are outstanding; the rest wait and are
 * admitted as completions free slots. */
static void test_cq_backlog(void) {
    sim_reset();
    party_t* c = client_new();
    party_t* s = service_new(PROTO);
    wasmos_sys_chan_params_t p;
    memset(&p, 0, sizeof(p));
    p.cq_entries = 4;
    wasmos_sys_chan_t chan;
    st_t st = {0, 1};
    CHECK(open_chan(c, &chan, s, PROTO, &p, &st) == 0, "open");
    tsvc_of(s)->req_mode = REQ_HOLD;
    rec_t r[5];
    memset(r, 0, sizeof(r));
    for (int i = 0; i < 5; ++i) {
        CHECK(wasmos_sys_chan_submit_cb(&chan, 0, 9, "q", 1, 4, 0, 0, rec_cb, &r[i]) == 0,
              "submit");
    }
    pump();
    CHECK(chan.outstanding == 3, "outstanding capped at cq_entries - 1");
    CHECK(tsvc_of(s)->nheld == 3, "service saw three");
    for (int i = 0; i < 3; ++i) {
        (void)wasmos_sys_chan_complete(&s->svc, tsvc_of(s)->held[i], 0, 0, 0, 0);
    }
    wasmos_sys_chan_service_flush(&s->svc);
    pump();
    CHECK(r[0].calls == 1 && r[2].calls == 1, "first three ended");
    CHECK(tsvc_of(s)->nheld == 5, "backlog admitted in order");
    CHECK(tsvc_of(s)->held_token[3] != 0 && tsvc_of(s)->held_token[4] != 0, "tokens non-zero");
}

/* A full SQ: the request waits and the ring's wait for room is armed; the
 * service's drain answers it with a ring, which admits the waiter. */
static void test_sq_full_arms_space(void) {
    sim_reset();
    party_t* c = client_new();
    party_t* s = service_new(PROTO);
    wasmos_sys_chan_params_t p;
    memset(&p, 0, sizeof(p));
    p.sq_bytes = 256;
    p.max_request = 160;
    p.cq_entries = 16;
    wasmos_sys_chan_t chan;
    st_t st = {0, 1};
    CHECK(open_chan(c, &chan, s, PROTO, &p, &st) == 0, "open");
    char pay[150];
    memset(pay, 'p', sizeof(pay));
    rec_t r[2];
    memset(r, 0, sizeof(r));
    CHECK(wasmos_sys_chan_submit_cb(&chan, 0, 1, pay, 150, 4, 0, 0, rec_cb, &r[0]) == 0, "first");
    CHECK(wasmos_sys_chan_submit_cb(&chan, 0, 1, pay, 150, 4, 0, 0, rec_cb, &r[1]) == 0, "second");
    CHECK(chan.outstanding == 1 && chan.wait_head != 0, "second waits for SQ room");
    CHECK(chan.sq.hdr->space_wanted != 0, "wait for room armed");
    uint32_t before = notifies(c->cl.doorbell);
    pump();
    CHECK(notifies(c->cl.doorbell) > before, "service rang the client");
    CHECK(r[0].calls == 1 && r[1].calls == 1, "both ended once the SQ drained");
}

/* NO_RING stores without ringing; one flush publishes all and rings once.
 * The service publishes a scan's completions and rings its client once. */
static void test_batching(void) {
    sim_reset();
    party_t* c = client_new();
    party_t* s = service_new(PROTO);
    wasmos_sys_chan_t chan;
    st_t st = {0, 1};
    CHECK(open_chan(c, &chan, s, PROTO, 0, &st) == 0, "open");
    rec_t r[3];
    memset(r, 0, sizeof(r));
    uint32_t sbell = notifies(s->svc.doorbell);
    for (int i = 0; i < 3; ++i) {
        CHECK(wasmos_sys_chan_submit_cb(
                  &chan, 0, 5, "b", 1, 4, 0, WASMOS_SYS_CHAN_NO_RING, rec_cb, &r[i]) == 0,
              "stored");
    }
    CHECK(notifies(s->svc.doorbell) == sbell, "no ring before the flush");
    CHECK(chan.sq.hdr->write == 0, "nothing published before the flush");
    wasmos_sys_chan_flush(&chan);
    CHECK(notifies(s->svc.doorbell) == sbell + 1, "one ring for the batch");
    uint32_t cbell = notifies(c->cl.doorbell);
    party_turn(s);
    CHECK(notifies(c->cl.doorbell) == cbell + 1, "one ring for the scan's three completions");
    party_turn(c);
    CHECK(r[0].calls == 1 && r[1].calls == 1 && r[2].calls == 1, "all three ended");
}

/* ===================================================================== */
/* Service scan                                                          */
/* ===================================================================== */

/* Round-robin passes, one record per channel per pass (A B A B), and a cursor
 * that persists across scans: after a scan whose last record came from A,
 * the next starts at B. */
static void test_scan_cursor(void) {
    sim_reset();
    party_t* c = client_new();
    party_t* s = service_new(PROTO);
    tsvc_of(s)->next_tag = 'A';
    wasmos_sys_chan_t a, b;
    st_t st = {0, 1};
    CHECK(open_chan(c, &a, s, PROTO, 0, &st) == 0, "open A");
    st.calls = 0;
    CHECK(open_chan(c, &b, s, PROTO, 0, &st) == 0, "open B");
    rec_t r[8];
    memset(r, 0, sizeof(r));
    tsvc_of(s)->req_mode = REQ_HOLD;
    (void)wasmos_sys_chan_submit_cb(&a, 0, 1, "1", 1, 4, 0, 0, rec_cb, &r[0]);
    (void)wasmos_sys_chan_submit_cb(&a, 0, 1, "2", 1, 4, 0, 0, rec_cb, &r[1]);
    (void)wasmos_sys_chan_submit_cb(&b, 0, 1, "3", 1, 4, 0, 0, rec_cb, &r[2]);
    (void)wasmos_sys_chan_submit_cb(&b, 0, 1, "4", 1, 4, 0, 0, rec_cb, &r[3]);
    party_turn(s);
    CHECK(tsvc_of(s)->norder == 4 && memcmp(tsvc_of(s)->order, "ABAB", 4) == 0,
          "one record per channel per pass");

    /* Only A has a record: the cursor follows it to B. */
    (void)wasmos_sys_chan_submit_cb(&a, 0, 1, "5", 1, 4, 0, 0, rec_cb, &r[4]);
    party_turn(s);
    (void)wasmos_sys_chan_submit_cb(&a, 0, 1, "6", 1, 4, 0, 0, rec_cb, &r[5]);
    (void)wasmos_sys_chan_submit_cb(&b, 0, 1, "7", 1, 4, 0, 0, rec_cb, &r[6]);
    party_turn(s);
    CHECK(tsvc_of(s)->norder == 7 && memcmp(tsvc_of(s)->order + 4, "ABA", 3) == 0,
          "the next scan starts after the channel last taken");
}

/* A DEFER leaves the record in the SQ and stops taking from that channel for
 * the rest of the scan; other channels are still served; after a resume the
 * same record is copied afresh. */
static int g_defer_a;

static void defer_a_hook(wasmos_sys_chan_service_t* svc, const wasmos_sys_chan_req_t* req) {
    (void)svc;
    tsvc_t* t = &g_tsvc[1];
    t->req_mode = (g_defer_a && (char)(uintptr_t)req->chan->user == 'A') ? REQ_DEFER : REQ_HOLD;
}

static void test_request_defer(void) {
    sim_reset();
    party_t* c = client_new();
    party_t* s = service_new(PROTO);
    tsvc_of(s)->next_tag = 'A';
    tsvc_of(s)->hook = defer_a_hook;
    wasmos_sys_chan_t a, b;
    st_t st = {0, 1};
    CHECK(open_chan(c, &a, s, PROTO, 0, &st) == 0, "open A");
    st.calls = 0;
    CHECK(open_chan(c, &b, s, PROTO, 0, &st) == 0, "open B");
    rec_t r[4];
    memset(r, 0, sizeof(r));
    g_defer_a = 1;
    (void)wasmos_sys_chan_submit_cb(&a, 0, 1, "1", 1, 4, 0, 0, rec_cb, &r[0]);
    (void)wasmos_sys_chan_submit_cb(&a, 0, 1, "2", 1, 4, 0, 0, rec_cb, &r[1]);
    (void)wasmos_sys_chan_submit_cb(&b, 0, 1, "3", 1, 4, 0, 0, rec_cb, &r[2]);
    (void)wasmos_sys_chan_submit_cb(&b, 0, 1, "4", 1, 4, 0, 0, rec_cb, &r[3]);
    party_turn(s);
    CHECK(tsvc_of(s)->norder == 2 && memcmp(tsvc_of(s)->order, "BB", 2) == 0,
          "A deferred, B served");
    CHECK(tsvc_of(s)->nheld == 2, "deferred records hold no handle");
    party_turn(s);
    CHECK(tsvc_of(s)->norder == 2, "deferred channel is not retaken until resumed");
    g_defer_a = 0;
    wasmos_sys_chan_service_resume(&s->svc);
    party_turn(s);
    CHECK(tsvc_of(s)->norder == 4 && memcmp(tsvc_of(s)->order + 2, "AA", 2) == 0,
          "resumed: A's records served in order");
    CHECK(tsvc_of(s)->held_token[2] != tsvc_of(s)->held_token[3], "distinct tokens");
}

/* on_open DEFER: up to max_deferred_offers (4) offers per lender are kept
 * unanswered; the next is answered NOMEM; resume opens the kept ones. */
static void test_open_defer_cap(void) {
    sim_reset();
    party_t* c = client_new();
    party_t* s = service_new(PROTO);
    tsvc_of(s)->open_defer = 1;
    wasmos_sys_chan_t ch[5];
    st_t st[5];
    memset(st, 0, sizeof(st));
    for (int i = 0; i < 5; ++i) {
        CHECK(wasmos_sys_chan_open_cb(&c->cl, &ch[i], s->ep, PROTO, 0, 0, st_cb, &st[i]) == 0,
              "open started");
    }
    pump();
    int deferred = 0;
    for (wasmos_sys_chan_offer_t* o = s->svc.deferred; o; o = o->next) {
        deferred++;
    }
    CHECK(deferred == 4, "four offers kept");
    CHECK(st[4].calls == 1 && st[4].status == WASMOS_NOMEM, "the fifth is answered NOMEM");
    CHECK(st[0].calls == 0 && st[3].calls == 0, "kept offers unanswered");
    CHECK(mapped_by(s->kp.ctx) == 0, "nothing mapped for a deferred offer");
    tsvc_of(s)->open_defer = 0;
    wasmos_sys_chan_service_resume(&s->svc);
    pump();
    for (int i = 0; i < 4; ++i) {
        CHECK(st[i].calls == 1 && st[i].status == 0, "resumed offer opened");
    }
    CHECK(s->svc.deferred == 0, "no offer left deferred");
}

/* A deferred offer is dropped by its lender's end. */
static void test_open_defer_dropped_by_hangup(void) {
    sim_reset();
    party_t* c = client_new();
    party_t* s = service_new(PROTO);
    tsvc_of(s)->open_defer = 1;
    wasmos_sys_chan_t ch;
    st_t st = {0, 1};
    CHECK(wasmos_sys_chan_open_cb(&c->cl, &ch, s->ep, PROTO, 0, 0, st_cb, &st) == 0, "open");
    pump();
    CHECK(s->svc.deferred != 0, "offer deferred");
    kill_party(c);
    pump();
    CHECK(s->svc.deferred == 0, "lender's hangup drops the deferred offer");
    tsvc_of(s)->open_defer = 0;
    wasmos_sys_chan_service_resume(&s->svc);
    pump();
    CHECK(s->svc.chan_count == 0 && tsvc_of(s)->opens == 0, "nothing opened for a dead client");
}

/* ===================================================================== */
/* Attachments                                                           */
/* ===================================================================== */

/* An app buffer of the client's own, attached once: ATTACHED results land in
 * their range; overlapping and out-of-extent ranges are refused; detach_now
 * with a submission outstanding keeps the borrow, which the library undoes
 * with the submission's reference, before the callback runs. */
static void test_attach_and_detach_now(void) {
    sim_reset();
    party_t* c = client_new();
    party_t* s = service_new(PROTO);
    wasmos_sys_chan_t chan;
    st_t st = {0, 1};
    CHECK(open_chan(c, &chan, s, PROTO, 0, &st) == 0, "open");
    uint32_t x = 0, xs = 0;
    void* xb = 0;
    k_acquire(&c->kp, 4096, &x, &xb, &xs);
    CHECK(wasmos_sys_chan_attach_buffer(&chan, x, 4096, WASMOS_SYS_CHAN_WRITE) == 0, "attach");
    uint32_t xborrow = c->cl.atts->borrow_id;
    CHECK(sim_borrow(&g_sim, xborrow) != 0, "borrow made");
    tsvc_of(s)->req_mode = REQ_HOLD;
    rec_t r;
    memset(&r, 0, sizeof(r));
    r.probe_borrow = xborrow;
    wasmos_sys_chan_target_t t = {x, 0, 0, 512, WASMOS_SYS_CHAN_WRITE, 0};
    CHECK(wasmos_sys_chan_submit_to_cb(&chan, 0, 3, "r", 1, &t, 0, 0, rec_cb, &r) == 0,
          "attached submit");
    wasmos_sys_chan_target_t ov = {x, 0, 256, 512, WASMOS_SYS_CHAN_WRITE, 0};
    rec_t r2;
    memset(&r2, 0, sizeof(r2));
    CHECK(wasmos_sys_chan_submit_to_cb(&chan, 0, 3, "r", 1, &ov, 0, 0, rec_cb, &r2) ==
              WASMOS_ERR_CHAN_NOT_ATTACHED,
          "overlapping range refused");
    wasmos_sys_chan_target_t out = {x, 0, 4000, 600, WASMOS_SYS_CHAN_WRITE, 0};
    CHECK(wasmos_sys_chan_submit_to_cb(&chan, 0, 3, "r", 1, &out, 0, 0, rec_cb, &r2) ==
              WASMOS_ERR_CHAN_NO_CAPACITY,
          "range outside the extent refused");
    wasmos_sys_chan_target_t none = {x + 77, 0, 0, 512, WASMOS_SYS_CHAN_WRITE, 0};
    CHECK(wasmos_sys_chan_submit_to_cb(&chan, 0, 3, "r", 1, &none, 0, 0, rec_cb, &r2) ==
              WASMOS_ERR_CHAN_NOT_ATTACHED,
          "unattached buffer refused");
    pump();
    CHECK(tsvc_of(s)->nheld == 1, "service holds the attached request");
    CHECK(wasmos_sys_chan_detach_now(&chan, x) == 0, "detach with a request outstanding");
    CHECK(sim_borrow(&g_sim, xborrow) != 0, "the submission's reference keeps the borrow");
    char res[400];
    memset(res, 'R', sizeof(res));
    CHECK(wasmos_sys_chan_complete(&s->svc, tsvc_of(s)->held[0], 0, 0, res, sizeof(res)) == 0,
          "complete into the range");
    pump();
    CHECK(r.calls == 1 && r.status == 0 && r.len == 400, "attached result reported");
    CHECK(memcmp(xb, res, 400) == 0, "bytes landed in the client's buffer");
    CHECK(r.borrow_live_at_cb == 0, "the last reference was unborrowed before the callback");
    CHECK(c->cl.atts == 0, "attachment forgotten");
    CHECK(wasmos_sys_chan_detach_now(&chan, x) == WASMOS_ERR_CHAN_NOT_ATTACHED,
          "nothing left to detach");
    CHECK(r2.calls == 0, "refused submissions never call back");
}

/* Attachments are the service's: two channels to one service share one
 * borrow; a target at most inline_bytes rides inline and is copied into the
 * range by the library. */
static void test_attach_shared_and_inline_copy(void) {
    sim_reset();
    party_t* c = client_new();
    party_t* s = service_new(PROTO);
    wasmos_sys_chan_t a, b;
    st_t st = {0, 1};
    CHECK(open_chan(c, &a, s, PROTO, 0, &st) == 0, "open A");
    st.calls = 0;
    CHECK(open_chan(c, &b, s, PROTO, 0, &st) == 0, "open B");
    uint32_t x = 0, xs = 0;
    void* xb = 0;
    k_acquire(&c->kp, 1024, &x, &xb, &xs);
    CHECK(wasmos_sys_chan_attach_buffer(&a, x, 1024, WASMOS_SYS_CHAN_WRITE) == 0, "attach on A");
    CHECK(wasmos_sys_chan_attach_buffer(&b, x, 1024, WASMOS_SYS_CHAN_WRITE) == 0, "attach on B");
    CHECK(live_borrows_to(s->kp.ctx) == 2 + 2 + 1, "one borrow of x besides the rings");
    CHECK(wasmos_sys_chan_attach_buffer(&b, x, 1024, WASMOS_SYS_CHAN_READ) ==
              WASMOS_ERR_XFER_BUFFER_RIGHTS_AMPLIFICATION,
          "more rights than the attachment refused");
    rec_t r;
    memset(&r, 0, sizeof(r));
    wasmos_sys_chan_target_t t = {x, 0, 100, 16, WASMOS_SYS_CHAN_WRITE, 0};
    CHECK(wasmos_sys_chan_submit_to_cb(&b, 0, 4, "inline!", 7, &t, 0, 0, rec_cb, &r) == 0,
          "small target");
    pump();
    CHECK(r.calls == 1 && r.status == 0 && r.len == 7, "small target completed");
    CHECK(r.reply[2] == WASMOS_CHAN_RESULT_INLINE, "small target went inline");
    CHECK(memcmp((uint8_t*)xb + 100, "inline!", 7) == 0, "library copied it into the range");
    CHECK(wasmos_sys_chan_detach_now(&a, x) == 0, "detach once");
    CHECK(c->cl.atts != 0, "still attached for B");
    CHECK(wasmos_sys_chan_detach_now(&b, x) == 0, "detach twice");
    CHECK(c->cl.atts == 0 && live_borrows_to(s->kp.ctx) == 4, "last detach unborrows");
}

/* A refused last unborrow (DMA_MAPPED) is returned by detach_now, kept with no
 * reference, and retried on every poll until it succeeds. */
static void test_detach_dma_mapped_retry(void) {
    sim_reset();
    party_t* c = client_new();
    party_t* s = service_new(PROTO);
    wasmos_sys_chan_t chan;
    st_t st = {0, 1};
    CHECK(open_chan(c, &chan, s, PROTO, 0, &st) == 0, "open");
    uint32_t x = 0, xs = 0;
    void* xb = 0;
    k_acquire(&c->kp, 1024, &x, &xb, &xs);
    CHECK(wasmos_sys_chan_attach_buffer(&chan, x, 1024, WASMOS_SYS_CHAN_WRITE) == 0, "attach");
    uint32_t xborrow = c->cl.atts->borrow_id;
    g_sim.borrows[xborrow - BORROW_BASE].dma_mapped = 1;
    CHECK(wasmos_sys_chan_detach_now(&chan, x) == WASMOS_ERR_XFER_BUFFER_DMA_MAPPED,
          "detach_now returns the refusal");
    CHECK(c->cl.atts != 0 && c->cl.atts->retry && c->cl.atts->refs == 0, "kept for retry");
    uint32_t calls = g_sim.unborrow_calls;
    wasmos_sys_chan_client_poll(&c->cl);
    wasmos_sys_chan_client_poll(&c->cl);
    CHECK(g_sim.unborrow_calls == calls + 2, "retried on every poll");
    /* Attaching it again reuses the record, with no new borrow. */
    CHECK(wasmos_sys_chan_attach_buffer(&chan, x, 1024, WASMOS_SYS_CHAN_WRITE) == 0, "re-attach");
    CHECK(c->cl.atts->borrow_id == xborrow && !c->cl.atts->retry, "record reused");
    calls = g_sim.unborrow_calls;
    wasmos_sys_chan_client_poll(&c->cl);
    CHECK(g_sim.unborrow_calls == calls, "no retry while referenced");
    g_sim.borrows[xborrow - BORROW_BASE].dma_mapped = 0;
    CHECK(wasmos_sys_chan_detach_now(&chan, x) == 0, "detach succeeds");
    CHECK(c->cl.atts == 0 && sim_borrow(&g_sim, xborrow) == 0, "unborrowed");
}

/* A detach waiting for a refused unborrow (DMA_MAPPED) when the service ends:
 * the borrow went with the service, so the detach callback runs with
 * WASMOS_PEER_GONE and the record is forgotten. */
static void test_detach_waiting_for_a_retry_ends_at_the_hangup(void) {
    sim_reset();
    party_t* c = client_new();
    party_t* s = service_new(PROTO);
    wasmos_sys_chan_t chan;
    st_t st = {0, 1};
    CHECK(open_chan(c, &chan, s, PROTO, 0, &st) == 0, "open");
    uint32_t x = 0, xs = 0;
    void* xb = 0;
    k_acquire(&c->kp, 1024, &x, &xb, &xs);
    CHECK(wasmos_sys_chan_attach_buffer(&chan, x, 1024, WASMOS_SYS_CHAN_WRITE) == 0, "attach");
    uint32_t xborrow = c->cl.atts->borrow_id;
    g_sim.borrows[xborrow - BORROW_BASE].dma_mapped = 1;
    st_t detached = {0, 1};
    CHECK(wasmos_sys_chan_detach_cb(&chan, x, st_cb, &detached) == 0, "detach_cb");
    CHECK(detached.calls == 0 && c->cl.atts != 0 && c->cl.atts->retry, "waiting for the retry");
    kill_party(s);
    pump();
    CHECK(detached.calls == 1, "the detach callback ran once");
    CHECK(detached.status == WASMOS_PEER_GONE, "with PEER_GONE");
    CHECK(c->cl.atts == 0, "the record is forgotten");
}

/* ===================================================================== */
/* Relay: a client lends R a buffer; R forwards targets to B             */
/* ===================================================================== */

typedef struct {
    int used;
    wasmos_sys_chan_req_ref_t ref;
    wasmos_sys_chan_svc_chan_t* from;
    wasmos_sys_chan_op_t op;
    int calls;
    int32_t status;
    int32_t complete_rc;
    int reborrows_at_cb;
} fwd_t;

static struct {
    party_t* r;
    party_t* b;
    wasmos_sys_chan_t down; /* R -> B */
    fwd_t fwd[16];
    int nfwd;
    int drops;
    int cancels_in_drop;
} g_relay;

static int reborrows_r_to_b(void) {
    int n = 0;
    for (int i = 0; i < g_sim.nborrows; ++i) {
        sborrow_t* b = &g_sim.borrows[i];
        n += b->live && b->upstream != 0 && b->lender == g_relay.r->kp.ctx &&
             b->borrower == g_relay.b->kp.ctx;
    }
    return n;
}

static void fwd_cb(void* user, wasmos_sys_chan_op_t* op) {
    fwd_t* f = user;
    f->calls++;
    f->status = op->status;
    f->reborrows_at_cb = reborrows_r_to_b();
    f->complete_rc = wasmos_sys_chan_complete(
        &g_relay.r->svc, f->ref, op->status, op->reply, op->result, op->result_length);
}

static int32_t relay_on_request(wasmos_sys_chan_service_t* svc, const wasmos_sys_chan_req_t* req,
                                void* user) {
    (void)svc;
    (void)user;
    fwd_t* f = &g_relay.fwd[g_relay.nfwd++];
    f->used = 1;
    f->ref = req->ref;
    f->from = req->chan;
    if (req->result_target == WASMOS_CHAN_RESULT_INLINE) {
        CHECK(wasmos_sys_chan_submit_cb(&g_relay.down,
                                        &f->op,
                                        req->opcode,
                                        req->payload,
                                        req->length,
                                        req->result_max,
                                        0,
                                        0,
                                        fwd_cb,
                                        f) == 0,
              "relay forwards inline");
    } else {
        wasmos_sys_chan_target_t t = {req->result_buffer_id,
                                      req->result_borrow_id,
                                      req->result_offset,
                                      req->result_max,
                                      WASMOS_SYS_CHAN_WRITE,
                                      req->client_context};
        CHECK(wasmos_sys_chan_submit_to_cb(&g_relay.down,
                                           &f->op,
                                           req->opcode,
                                           req->payload,
                                           req->length,
                                           &t,
                                           0,
                                           0,
                                           fwd_cb,
                                           f) == 0,
              "relay forwards the target");
    }
    return 0;
}

static void relay_on_drop(wasmos_sys_chan_service_t* svc, wasmos_sys_chan_svc_chan_t* chan,
                          uint32_t context, void* user) {
    (void)svc;
    (void)context;
    (void)user;
    g_relay.drops++;
    for (int i = 0; i < g_relay.nfwd; ++i) {
        fwd_t* f = &g_relay.fwd[i];
        if (f->from == chan) {
            int before = f->calls;
            wasmos_sys_chan_cancel(&f->op);
            wasmos_sys_chan_cancel(&f->op); /* an abort that came first: no-op */
            g_relay.cancels_in_drop += f->calls - before;
        }
    }
}

static const wasmos_sys_chan_service_ops_t g_relay_ops = {0, relay_on_request, relay_on_drop, 0};

/* C -> R -> B with R's channel to B given `down_cq` entries. */
static party_t* relay_setup(uint32_t down_cq) {
    sim_reset();
    memset(&g_relay, 0, sizeof(g_relay));
    party_t* c = client_new();
    party_t* r = party_new();
    party_t* b = service_new(PROTO);
    g_relay.r = r;
    g_relay.b = b;
    r->is_client = 1;
    r->is_service = 1;
    CHECK(wasmos_sys_chan_client_init_ops(&r->cl, &g_kops, &r->kp, r->ep) == 0, "relay client");
    wasmos_sys_chan_limits_t l;
    memset(&l, 0, sizeof(l));
    l.protocol = PROTO;
    CHECK(wasmos_sys_chan_service_init_ops(&r->svc, &g_kops, &r->kp, &l, &g_relay_ops, 0) == 0,
          "relay service");
    wasmos_sys_chan_params_t p;
    memset(&p, 0, sizeof(p));
    p.cq_entries = down_cq;
    st_t st = {0, 1};
    CHECK(open_chan(r, &g_relay.down, b, PROTO, &p, &st) == 0, "R opens B");
    tsvc_of(b)->req_mode = REQ_HOLD;
    return c;
}

/* A relay forwards its client's result slices to the backend by upstream
 * borrow: one reborrow serves both requests, and it is undone with the last
 * reference, before that request's callback runs. */
static void test_relay_upstream_targets(void) {
    party_t* c = relay_setup(8);
    party_t* r = g_relay.r;
    party_t* b = g_relay.b;
    wasmos_sys_chan_params_t p;
    memset(&p, 0, sizeof(p));
    p.inline_bytes = 16;
    p.result_bytes = 1024;
    wasmos_sys_chan_t chan;
    st_t st = {0, 1};
    CHECK(open_chan(c, &chan, r, PROTO, &p, &st) == 0, "C opens R");
    rec_t x, y;
    memset(&x, 0, sizeof(x));
    memset(&y, 0, sizeof(y));
    CHECK(wasmos_sys_chan_submit_cb(&chan, 0, 1, "a", 1, 300, 0, 0, rec_cb, &x) == 0, "slice 1");
    CHECK(wasmos_sys_chan_submit_cb(&chan, 0, 1, "b", 1, 300, 0, 0, rec_cb, &y) == 0, "slice 2");
    pump();
    CHECK(tsvc_of(b)->nheld == 2, "backend holds both");
    CHECK(reborrows_r_to_b() == 1, "one reborrow serves both");
    CHECK(r->cl.atts && r->cl.atts->upstream != 0 && r->cl.atts->refs == 2,
          "the attachment is keyed by upstream borrow and counts the submissions");
    char data[300];
    memset(data, 'Z', sizeof(data));
    CHECK(wasmos_sys_chan_complete(&b->svc, tsvc_of(b)->held[0], 0, 0, data, 200) == 0, "B 1");
    pump();
    CHECK(x.calls == 1 && x.status == 0 && x.len == 200, "first forwarded result reported");
    CHECK(memcmp(x.data, data, 200) == 0, "backend wrote straight into C's slice");
    CHECK(g_relay.fwd[0].reborrows_at_cb == 1, "reborrow stays while another holds it");
    CHECK(wasmos_sys_chan_complete(&b->svc, tsvc_of(b)->held[1], 0, 0, data, 300) == 0, "B 2");
    pump();
    CHECK(y.calls == 1 && y.len == 300, "second reported");
    CHECK(g_relay.fwd[1].reborrows_at_cb == 0, "last reference undone before the callback");
    CHECK(r->cl.atts == 0, "attachment forgotten");
    wasmos_sys_chan_release_result(&chan, x.op);
    wasmos_sys_chan_release_result(&chan, y.op);
}

/* The relay's last unborrow is refused DMA_MAPPED: kept, retried on every
 * poll; a re-lent buffer under the same id is a new upstream borrow and a new
 * attachment; an attachment whose upstream ended is forgotten by its retry. */
static void test_relay_dma_mapped_and_keying(void) {
    party_t* c = relay_setup(8);
    party_t* r = g_relay.r;
    party_t* b = g_relay.b;
    (void)c;
    /* C lends R an app buffer directly; R forwards it as a target. */
    uint32_t x = 0, xs = 0;
    void* xb = 0;
    k_acquire(&c->kp, 2048, &x, &xb, &xs);
    int32_t up1 = k_borrow(&c->kp, r->ep, x, WASMOS_SYS_CHAN_WRITE);
    CHECK(up1 > 0, "C lends R");
    fwd_t f;
    memset(&f, 0, sizeof(f));
    rec_t rr;
    memset(&rr, 0, sizeof(rr));
    wasmos_sys_chan_target_t t = {x, (uint32_t)up1, 0, 1024, WASMOS_SYS_CHAN_WRITE, c->kp.ctx};
    CHECK(wasmos_sys_chan_submit_to_cb(&g_relay.down, 0, 2, "z", 1, &t, 0, 0, rec_cb, &rr) == 0,
          "R submits with the upstream borrow");
    pump();
    CHECK(reborrows_r_to_b() == 1, "reborrowed");
    wasmos_sys_chan_att_t* att = r->cl.atts;
    uint32_t down = att->borrow_id;
    g_sim.borrows[down - BORROW_BASE].dma_mapped = 1;
    CHECK(wasmos_sys_chan_complete(&b->svc, tsvc_of(b)->held[0], 0, 0, 0, 10) == 0, "B done");
    pump();
    CHECK(rr.calls == 1 && rr.len == 10, "third-party length reported");
    CHECK(r->cl.atts == att && att->retry && att->refs == 0, "refused unborrow kept");
    uint32_t calls = g_sim.unborrow_calls;
    wasmos_sys_chan_client_poll(&r->cl);
    CHECK(g_sim.unborrow_calls == calls + 1, "retried by the poll");

    /* C releases x (the cascade ends up1 and the reborrow) and lends a new
     * object under the same id: a new upstream borrow. */
    k_release(&c->kp, x);
    g_sim.reuse_buffer_id = (int)x;
    uint32_t x2 = 0;
    k_acquire(&c->kp, 2048, &x2, &xb, &xs);
    CHECK(x2 == x, "same id reused");
    int32_t up2 = k_borrow(&c->kp, r->ep, x, WASMOS_SYS_CHAN_WRITE);
    CHECK(up2 > 0 && up2 != up1, "a new upstream borrow");
    rec_t r2;
    memset(&r2, 0, sizeof(r2));
    wasmos_sys_chan_target_t t2 = {x, (uint32_t)up2, 0, 1024, WASMOS_SYS_CHAN_WRITE, c->kp.ctx};
    CHECK(wasmos_sys_chan_submit_to_cb(&g_relay.down, 0, 2, "z", 1, &t2, 0, 0, rec_cb, &r2) == 0,
          "new upstream: new attachment, not the stale one");
    CHECK(r->cl.atts != att && r->cl.atts->upstream == (uint32_t)up2, "keyed by upstream");
    /* The stale record's retry now finds its borrow gone and forgets it. */
    wasmos_sys_chan_client_poll(&r->cl);
    int n = 0;
    for (wasmos_sys_chan_att_t* a = r->cl.atts; a; a = a->next) {
        n++;
    }
    CHECK(n == 1 && r->cl.retry_count == 0, "an ended upstream is forgotten by its retry");
    pump();
    CHECK(wasmos_sys_chan_complete(&b->svc, tsvc_of(b)->held[1], 0, 0, 0, 0) == 0, "B done 2");
    pump();
    CHECK(r2.calls == 1 && r2.status == 0, "new attachment served");
    CHECK(r->cl.atts == 0, "and released");
}

/* A client channel dropped at the relay: on_drop cancels the relay's
 * submissions still in its backlog (their CANCELLED callbacks run at once and
 * end the records); the one the backend took ends CANCELLED only when the
 * backend completes it; a second cancel changes nothing; the client's close
 * acknowledgement waits for the last handle. */
static void test_relay_on_drop_cancels(void) {
    party_t* c = relay_setup(2); /* one outstanding at B, the rest in R's backlog */
    party_t* r = g_relay.r;
    party_t* b = g_relay.b;
    wasmos_sys_chan_params_t p;
    memset(&p, 0, sizeof(p));
    p.inline_bytes = 16;
    p.result_bytes = 2048;
    wasmos_sys_chan_t chan;
    st_t st = {0, 1};
    CHECK(open_chan(c, &chan, r, PROTO, &p, &st) == 0, "C opens R");
    rec_t q[3];
    memset(q, 0, sizeof(q));
    for (int i = 0; i < 3; ++i) {
        CHECK(wasmos_sys_chan_submit_cb(&chan, 0, 1, "q", 1, 400, 0, 0, rec_cb, &q[i]) == 0,
              "submit");
    }
    pump();
    CHECK(g_relay.nfwd == 3 && tsvc_of(b)->nheld == 1, "one at B, two in R's backlog");
    st_t closed = {0, 1};
    CHECK(wasmos_sys_chan_close_cb(&chan, 0, st_cb, &closed) == 0, "C closes");
    CHECK(q[0].calls == 1 && q[0].status == WASMOS_ERR_CHAN_CLOSED, "C's requests end CLOSED");
    pump();
    CHECK(g_relay.drops == 1, "on_drop once");
    CHECK(g_relay.cancels_in_drop == 2, "two backlogged submissions ended in their callbacks");
    CHECK(g_relay.fwd[1].status == WASMOS_ERR_CHAN_CANCELLED &&
              g_relay.fwd[2].status == WASMOS_ERR_CHAN_CANCELLED,
          "ended CANCELLED");
    CHECK(g_relay.fwd[1].complete_rc == WASMOS_ERR_CHAN_CLOSED, "their complete writes nothing");
    CHECK(g_relay.fwd[0].calls == 0, "the submission B took waits for B");
    CHECK(closed.calls == 0, "close acknowledgement waits for the last handle");
    CHECK(wasmos_sys_chan_complete(&b->svc, tsvc_of(b)->held[0], 0, 0, 0, 100) == 0, "B done");
    pump();
    CHECK(g_relay.fwd[0].calls == 1 && g_relay.fwd[0].status == WASMOS_ERR_CHAN_CANCELLED,
          "taken submission ends CANCELLED at B's completion");
    CHECK(g_relay.fwd[0].reborrows_at_cb == 0, "its reborrow undone before the callback");
    CHECK(closed.calls == 1 && closed.status == 0, "acknowledged once the handles are done");
    for (int i = 0; i < 3; ++i) {
        CHECK(g_relay.fwd[i].calls == 1, "each record ended exactly once");
    }
    CHECK(r->svc.chan_count == 0, "relay freed the dropped channel");
    CHECK(live_bufs_of(c->kp.ctx) == 0, "client released its buffers");
}

/* What the backend saw of the last request it took (input-target cases). */
static struct {
    uint32_t target;
    uint32_t result_max;
    uint32_t length;
} g_seen;

static void seen_hook(wasmos_sys_chan_service_t* svc, const wasmos_sys_chan_req_t* req) {
    (void)svc;
    g_seen.target = req->result_target;
    g_seen.result_max = req->result_max;
    g_seen.length = req->length;
}

/* An INPUT target (rights READ alone; a WRITE's data the relay forwards): the
 * backend is lent the range with READ whatever its size -- a large one is not
 * sent as a result target the backend would have to hold WRITE on, a small one
 * is not copied into -- the request carries no result, and a cancelled one
 * keeps its range and grant until the backend can no longer read it. */
static void test_input_targets(void) {
    party_t* c = relay_setup(8);
    party_t* r = g_relay.r;
    party_t* b = g_relay.b;
    tsvc_of(b)->hook = seen_hook;
    uint32_t x = 0, xs = 0;
    void* xb = 0;
    k_acquire(&c->kp, 8192, &x, &xb, &xs);
    memset(xb, 'D', 8192);
    int32_t up = k_borrow(&c->kp, r->ep, x, WASMOS_SYS_CHAN_READ | WASMOS_SYS_CHAN_WRITE);
    CHECK(up > 0, "C lends R its buffer");
    rec_t big, small;
    memset(&big, 0, sizeof(big));
    memset(&small, 0, sizeof(small));
    wasmos_sys_chan_op_t big_op;
    wasmos_sys_chan_target_t tb = {x, (uint32_t)up, 0, 6000, WASMOS_SYS_CHAN_READ, c->kp.ctx};
    wasmos_sys_chan_target_t ts = {x, (uint32_t)up, 6000, 100, WASMOS_SYS_CHAN_READ, c->kp.ctx};
    CHECK(wasmos_sys_chan_submit_to_cb(
              &g_relay.down, &big_op, 3, "w", 1, &tb, 0, 0, rec_cb, &big) == 0,
          "a large input target is submitted");
    pump();
    CHECK(big.calls == 0, "the backend took it (not answered NOT_LENT by the library)");
    CHECK(tsvc_of(b)->nheld == 1, "backend holds the large input request");
    CHECK(g_seen.target == WASMOS_CHAN_RESULT_INLINE && g_seen.result_max == 0u,
          "an input request names no result target");
    int32_t grant = k_lent_borrow(&b->kp, x, r->kp.ctx, WASMOS_SYS_CHAN_READ);
    CHECK(grant > 0, "the backend holds the relay's READ grant of the input buffer");
    char got[8] = {0};
    CHECK(k_read(&b->kp, x, (uint32_t)grant, 5000, got, sizeof(got)) >= 0 && got[0] == 'D',
          "and reads the data through it");
    CHECK(wasmos_sys_chan_submit_to_cb(&g_relay.down, 0, 3, "w", 1, &ts, 0, 0, rec_cb, &small) == 0,
          "a small input target is submitted");
    pump();
    CHECK(tsvc_of(b)->nheld == 2 && g_seen.result_max == 0u, "backend holds the small one too");
    CHECK(reborrows_r_to_b() == 1, "one READ grant serves both");
    wasmos_sys_chan_cancel(&big_op);
    CHECK(big.calls == 0, "a cancelled input request waits while the backend may read");
    CHECK(reborrows_r_to_b() == 1, "and its grant stays");
    CHECK(wasmos_sys_chan_complete(&b->svc, tsvc_of(b)->held[1], 0, 0, 0, 0) == 0, "B small");
    pump();
    CHECK(small.calls == 1 && small.status == 0 && small.len == 0, "small ends with no result");
    CHECK(memcmp((uint8_t*)xb + 6000, "DDDDDDDD", 8) == 0, "nothing is copied into an input range");
    CHECK(reborrows_r_to_b() == 1, "the cancelled one still holds the grant");
    CHECK(wasmos_sys_chan_complete(&b->svc, tsvc_of(b)->held[0], 0, 0, 0, 0) == 0, "B big");
    pump();
    CHECK(big.calls == 1 && big.status == WASMOS_ERR_CHAN_CANCELLED,
          "the cancelled one ends at the backend's completion");
    CHECK(reborrows_r_to_b() == 0 && r->cl.atts == 0, "grant undone with the last reference");
}

/* A relay names its client's buffer by (buffer, upstream borrow, lender), and
 * the library has the kernel confirm the borrow is that lender's grant of that
 * buffer before it reborrows anything or copies into it: a client naming
 * another client's buffer with its own grant gets nothing lent or written. */
static void test_target_names_the_lenders_grant(void) {
    party_t* c = relay_setup(8);
    party_t* r = g_relay.r;
    party_t* v = client_new(); /* the victim: another client of the relay */
    uint32_t cx = 0, vx = 0, sz = 0;
    void* cb = 0;
    void* vb = 0;
    k_acquire(&c->kp, 4096, &cx, &cb, &sz);
    k_acquire(&v->kp, 4096, &vx, &vb, &sz);
    memset(vb, 'V', 4096);
    int32_t upc = k_borrow(&c->kp, r->ep, cx, WASMOS_SYS_CHAN_READ | WASMOS_SYS_CHAN_WRITE);
    int32_t upv = k_borrow(&v->kp, r->ep, vx, WASMOS_SYS_CHAN_READ | WASMOS_SYS_CHAN_WRITE);
    CHECK(upc > 0 && upv > 0, "both clients lend R a buffer");
    rec_t rr;
    memset(&rr, 0, sizeof(rr));
    const uint32_t w = WASMOS_SYS_CHAN_WRITE;
    wasmos_sys_chan_target_t forged = {vx, (uint32_t)upc, 0, 1024, w, c->kp.ctx};
    CHECK(wasmos_sys_chan_submit_to_cb(&g_relay.down, 0, 2, "z", 1, &forged, 0, 0, rec_cb, &rr) ==
              WASMOS_ERR_CHAN_NOT_LENT,
          "the victim's buffer under the client's grant is refused");
    wasmos_sys_chan_target_t posed = {vx, (uint32_t)upc, 0, 1024, w, v->kp.ctx};
    CHECK(wasmos_sys_chan_submit_to_cb(&g_relay.down, 0, 2, "z", 1, &posed, 0, 0, rec_cb, &rr) ==
              WASMOS_ERR_CHAN_NOT_LENT,
          "naming the victim as lender does not make the client's grant its");
    wasmos_sys_chan_target_t inl = {vx, (uint32_t)upc, 0, 64, w, c->kp.ctx};
    CHECK(wasmos_sys_chan_submit_to_cb(&g_relay.down, 0, 2, "z", 1, &inl, 0, 0, rec_cb, &rr) ==
              WASMOS_ERR_CHAN_NOT_LENT,
          "an inline-sized target the library would copy into is refused the same way");
    wasmos_sys_chan_target_t input = {vx, (uint32_t)upc, 0, 1024, WASMOS_SYS_CHAN_READ, c->kp.ctx};
    CHECK(wasmos_sys_chan_submit_to_cb(&g_relay.down, 0, 2, "z", 1, &input, 0, 0, rec_cb, &rr) ==
              WASMOS_ERR_CHAN_NOT_LENT,
          "an input target is refused the same way");
    CHECK(wasmos_sys_chan_attach_lent(&g_relay.down, vx, c->kp.ctx, (uint32_t)upc, w) ==
              WASMOS_ERR_CHAN_NOT_LENT,
          "attach_lent confirms the pair too");
    CHECK(reborrows_r_to_b() == 0 && r->cl.atts == 0, "nothing was reborrowed or recorded");
    CHECK(wasmos_sys_chan_submit_to_cb(
              &g_relay.down,
              0,
              2,
              "z",
              1,
              &(wasmos_sys_chan_target_t){cx, (uint32_t)upc, 0, 1024, w, c->kp.ctx},
              0,
              0,
              rec_cb,
              &rr) == 0,
          "the client's own buffer under its own grant is forwarded");
    /* Regression (PR #1149 review): the attachment the forwarded request holds
     * was handed to any request naming the same (buffer, upstream), whatever
     * lender it named. */
    rec_t lied;
    memset(&lied, 0, sizeof(lied));
    CHECK(wasmos_sys_chan_submit_to_cb(
              &g_relay.down,
              0,
              2,
              "z",
              1,
              &(wasmos_sys_chan_target_t){cx, (uint32_t)upc, 2048, 1024, w, v->kp.ctx},
              0,
              0,
              rec_cb,
              &lied) == WASMOS_ERR_CHAN_NOT_LENT,
          "a live attachment is not reused for a request naming another lender");
    CHECK(r->cl.atts && r->cl.atts->refs == 1, "the refused request took no reference");
    pump();
    CHECK(wasmos_sys_chan_complete(&g_relay.b->svc, tsvc_of(g_relay.b)->held[0], 0, 0, 0, 0) == 0,
          "B done");
    pump();
    CHECK(rr.calls == 1 && rr.status == 0 && lied.calls == 0, "served");
    CHECK(memchr(vb, 0, 4096) == 0 && ((uint8_t*)vb)[0] == 'V', "the victim's buffer untouched");
}

/* The rights of the live reborrow of `upstream`, or 0 for none. */
static uint32_t reborrow_rights(int32_t upstream) {
    for (int i = 0; i < g_sim.nborrows; ++i) {
        sborrow_t* bb = &g_sim.borrows[i];
        if (bb->live && bb->upstream == (uint32_t)upstream) {
            return bb->rights;
        }
    }
    return 0u;
}

/* A relay forwards a result target and an input target of one client buffer
 * lent READ|WRITE. The reborrow carries exactly the rights of the request that
 * made it; while it is held, a target of the other direction -- or an
 * attach_lent needing the other right -- is refused RIGHTS_BUSY, in either
 * order, and is admitted once the reborrow is undone. The same holds for a
 * record kept after a refused (DMA_MAPPED) unborrow. A right the client never
 * lent is NOT_LENT, held reborrow or not. */
static void test_input_and_result_targets_share_a_lent_attachment(void) {
    party_t* c = relay_setup(8);
    party_t* r = g_relay.r;
    party_t* b = g_relay.b;
    const uint32_t rd = WASMOS_SYS_CHAN_READ;
    const uint32_t w = WASMOS_SYS_CHAN_WRITE;
    uint32_t x = 0, sz = 0;
    void* xb = 0;
    k_acquire(&c->kp, 4096, &x, &xb, &sz);
    int32_t up = k_borrow(&c->kp, r->ep, x, rd | w);
    CHECK(up > 0, "the client lends R its buffer READ|WRITE");
    for (int order = 0; order < 2; ++order) {
        wasmos_sys_chan_target_t res = {x, (uint32_t)up, 0, 1024, w, c->kp.ctx};
        wasmos_sys_chan_target_t in = {x, (uint32_t)up, 1024, 1024, rd, c->kp.ctx};
        const wasmos_sys_chan_target_t* t1 = order ? &in : &res;
        const wasmos_sys_chan_target_t* t2 = order ? &res : &in;
        rec_t first, second;
        memset(&first, 0, sizeof(first));
        memset(&second, 0, sizeof(second));
        int held = tsvc_of(b)->nheld;
        CHECK(wasmos_sys_chan_submit_to_cb(&g_relay.down, 0, 2, "z", 1, t1, 0, 0, rec_cb, &first) ==
                  0,
              order ? "an input target is forwarded" : "a result target is forwarded");
        CHECK(reborrows_r_to_b() == 1 && reborrow_rights(up) == t1->rights,
              "the reborrow carries exactly the first request's rights");
        CHECK(
            wasmos_sys_chan_submit_to_cb(&g_relay.down, 0, 2, "z", 1, t2, 0, 0, rec_cb, &second) ==
                WASMOS_ERR_CHAN_RIGHTS_BUSY,
            "a target of the other direction is RIGHTS_BUSY while the first holds the reborrow");
        CHECK(wasmos_sys_chan_attach_lent(&g_relay.down, x, c->kp.ctx, (uint32_t)up, t2->rights) ==
                  WASMOS_ERR_CHAN_RIGHTS_BUSY,
              "attach_lent of the other right is RIGHTS_BUSY the same way");
        CHECK(r->cl.atts && r->cl.atts->refs == 1, "neither refusal took a reference");
        pump();
        CHECK(tsvc_of(b)->nheld == held + 1, "the backend holds the first alone");
        CHECK(wasmos_sys_chan_complete(&b->svc, tsvc_of(b)->held[held], 0, 0, 0, 0) == 0, "B 1");
        pump();
        CHECK(first.calls == 1 && first.status == 0, "the first served");
        CHECK(reborrows_r_to_b() == 0 && r->cl.atts == 0, "its reborrow undone");
        CHECK(wasmos_sys_chan_submit_to_cb(
                  &g_relay.down, 0, 2, "z", 1, t2, 0, 0, rec_cb, &second) == 0,
              "the other direction is forwarded once the reborrow is undone");
        CHECK(reborrow_rights(up) == t2->rights, "with a reborrow of exactly its own rights");
        pump();
        CHECK(wasmos_sys_chan_complete(&b->svc, tsvc_of(b)->held[held + 1], 0, 0, 0, 0) == 0,
              "B 2");
        pump();
        CHECK(second.calls == 1 && second.status == 0, "the second served");
        CHECK(reborrows_r_to_b() == 0 && r->cl.atts == 0, "and its reborrow undone");
    }

    /* A record kept after a refused unborrow holds its reborrow too. */
    rec_t kept, other;
    memset(&kept, 0, sizeof(kept));
    memset(&other, 0, sizeof(other));
    int held = tsvc_of(b)->nheld;
    wasmos_sys_chan_target_t res = {x, (uint32_t)up, 0, 1024, w, c->kp.ctx};
    wasmos_sys_chan_target_t in = {x, (uint32_t)up, 1024, 1024, rd, c->kp.ctx};
    CHECK(wasmos_sys_chan_submit_to_cb(&g_relay.down, 0, 2, "z", 1, &res, 0, 0, rec_cb, &kept) == 0,
          "a result target is forwarded");
    wasmos_sys_chan_att_t* att = r->cl.atts;
    uint32_t down = att->borrow_id;
    g_sim.borrows[down - BORROW_BASE].dma_mapped = 1;
    pump();
    CHECK(wasmos_sys_chan_complete(&b->svc, tsvc_of(b)->held[held], 0, 0, 0, 0) == 0, "B 3");
    pump();
    CHECK(kept.calls == 1 && r->cl.atts == att && att->retry && att->refs == 0,
          "the refused unborrow keeps the record");
    CHECK(wasmos_sys_chan_submit_to_cb(&g_relay.down, 0, 2, "z", 1, &in, 0, 0, rec_cb, &other) ==
              WASMOS_ERR_CHAN_RIGHTS_BUSY,
          "an input target meeting the kept WRITE reborrow is RIGHTS_BUSY");
    CHECK(att->retry && att->refs == 0, "and leaves the kept record as it was");
    g_sim.borrows[down - BORROW_BASE].dma_mapped = 0;
    wasmos_sys_chan_client_poll(&r->cl);
    CHECK(r->cl.atts == 0 && reborrows_r_to_b() == 0, "the poll's retry undoes the reborrow");
    CHECK(wasmos_sys_chan_submit_to_cb(&g_relay.down, 0, 2, "z", 1, &in, 0, 0, rec_cb, &other) == 0,
          "the input target is forwarded after the retry");
    CHECK(reborrow_rights(up) == rd, "with a READ reborrow");
    pump();
    CHECK(wasmos_sys_chan_complete(&b->svc, tsvc_of(b)->held[held + 1], 0, 0, 0, 0) == 0, "B 4");
    pump();
    CHECK(other.calls == 1 && other.status == 0 && r->cl.atts == 0, "served and released");

    /* A right the client never lent is NOT_LENT, whether or not a reborrow is
     * held. */
    uint32_t wx = 0;
    k_acquire(&c->kp, 4096, &wx, &xb, &sz);
    int32_t wup = k_borrow(&c->kp, r->ep, wx, w);
    CHECK(wup > 0, "the client lends R a second buffer WRITE only");
    wasmos_sys_chan_target_t win = {wx, (uint32_t)wup, 1024, 1024, rd, c->kp.ctx};
    rec_t wres, wrd;
    memset(&wres, 0, sizeof(wres));
    memset(&wrd, 0, sizeof(wrd));
    CHECK(wasmos_sys_chan_submit_to_cb(&g_relay.down, 0, 2, "z", 1, &win, 0, 0, rec_cb, &wrd) ==
              WASMOS_ERR_CHAN_NOT_LENT,
          "an input target of a buffer not lent READ is NOT_LENT");
    held = tsvc_of(b)->nheld;
    CHECK(wasmos_sys_chan_submit_to_cb(
              &g_relay.down,
              0,
              2,
              "z",
              1,
              &(wasmos_sys_chan_target_t){wx, (uint32_t)wup, 0, 1024, w, c->kp.ctx},
              0,
              0,
              rec_cb,
              &wres) == 0,
          "a result target of the WRITE-only buffer is forwarded");
    CHECK(wasmos_sys_chan_submit_to_cb(&g_relay.down, 0, 2, "z", 1, &win, 0, 0, rec_cb, &wrd) ==
              WASMOS_ERR_CHAN_NOT_LENT,
          "and with its reborrow held, still NOT_LENT, never RIGHTS_BUSY");
    pump();
    CHECK(wasmos_sys_chan_complete(&b->svc, tsvc_of(b)->held[held], 0, 0, 0, 0) == 0, "B 5");
    pump();
    CHECK(wres.calls == 1 && wres.status == 0 && wrd.calls == 0, "the result target served");
}

/* ===================================================================== */
/* Cancel                                                                */
/* ===================================================================== */

static void test_cancel(void) {
    sim_reset();
    party_t* c = client_new();
    party_t* s = service_new(PROTO);
    wasmos_sys_chan_params_t p;
    memset(&p, 0, sizeof(p));
    p.cq_entries = 4;
    p.inline_bytes = 16;
    p.result_bytes = 512;
    wasmos_sys_chan_t chan;
    st_t st = {0, 1};
    CHECK(open_chan(c, &chan, s, PROTO, &p, &st) == 0, "open");
    tsvc_of(s)->req_mode = REQ_HOLD;
    wasmos_sys_chan_op_t ops[4];
    rec_t r[4];
    memset(r, 0, sizeof(r));
    uint32_t x = 0, xs = 0;
    void* xb = 0;
    k_acquire(&c->kp, 1024, &x, &xb, &xs);
    CHECK(wasmos_sys_chan_attach_buffer(&chan, x, 1024, WASMOS_SYS_CHAN_WRITE) == 0, "attach");
    wasmos_sys_chan_target_t t = {x, 0, 0, 512, WASMOS_SYS_CHAN_WRITE, 0};
    (void)wasmos_sys_chan_submit_cb(&chan, &ops[0], 1, "i", 1, 8, 0, 0, rec_cb, &r[0]);
    (void)wasmos_sys_chan_submit_cb(&chan, &ops[1], 1, "s", 1, 300, 0, 0, rec_cb, &r[1]);
    (void)wasmos_sys_chan_submit_to_cb(&chan, &ops[2], 1, "a", 1, &t, 0, 0, rec_cb, &r[2]);
    (void)wasmos_sys_chan_submit_cb(&chan, &ops[3], 1, "w", 1, 8, 0, 0, rec_cb, &r[3]);
    pump();
    CHECK(tsvc_of(s)->nheld == 3 && ops[3].peer->state == WASMOS_SYS_CHAN_OP_WAIT &&
              ops[0].peer->state == WASMOS_SYS_CHAN_OP_ADMITTED,
          "three out, one waits");

    wasmos_sys_chan_cancel(&ops[3]);
    CHECK(r[3].calls == 1 && r[3].status == WASMOS_ERR_CHAN_CANCELLED, "waiting op ends at once");
    wasmos_sys_chan_cancel(&ops[0]);
    CHECK(r[0].calls == 1 && r[0].status == WASMOS_ERR_CHAN_CANCELLED, "inline op ends at once");
    wasmos_sys_chan_cancel(&ops[0]);
    CHECK(r[0].calls == 1, "a double cancel is a no-op");
    CHECK(ops[0].peer == 0, "an ended record no longer refers to the library's op");
    /* The caller reuses its record once the request has ended, while the
     * library still holds the request's slot until the late completion. */
    memset(&ops[0], 0xA5, sizeof(ops[0]));
    uint8_t reused[sizeof(ops[0])];
    memcpy(reused, (const uint8_t*)&ops[0], sizeof(reused));
    wasmos_sys_chan_cancel(&ops[1]);
    CHECK(r[1].calls == 1 && r[1].status == WASMOS_ERR_CHAN_CANCELLED, "slice op ends at once");
    CHECK(chan.hole_count == 1 && chan.holes[0].length == 512 - 300,
          "its slice stays held until the late completion");
    wasmos_sys_chan_cancel(&ops[2]);
    CHECK(r[2].calls == 0, "attached op waits until the service can no longer write the range");
    CHECK(chan.outstanding == 3, "every slot still held");
    for (int i = 0; i < 3; ++i) {
        (void)wasmos_sys_chan_complete(&s->svc, tsvc_of(s)->held[i], 0, 0, 0, 0);
    }
    wasmos_sys_chan_service_flush(&s->svc);
    pump();
    CHECK(r[0].calls == 1 && r[1].calls == 1, "late completions call nothing back");
    CHECK(memcmp(reused, (const uint8_t*)&ops[0], sizeof(reused)) == 0,
          "the reused record is untouched");
    CHECK(r[2].calls == 1 && r[2].status == WASMOS_ERR_CHAN_CANCELLED,
          "attached op ends CANCELLED at its completion");
    CHECK(chan.outstanding == 0, "slots given back");
    CHECK(chan.hole_count == 1 && chan.holes[0].length == 512, "slice given back");
    CHECK(c->cl.atts && c->cl.atts->range_count == 0, "range given back");
    CHECK(tsvc_of(s)->nheld == 3, "the cancelled waiter never reached the service");
}

/* ===================================================================== */
/* Close and ends                                                        */
/* ===================================================================== */

static void test_close(void) {
    sim_reset();
    party_t* c = client_new();
    party_t* s = service_new(PROTO);
    wasmos_sys_chan_t chan;
    st_t st = {0, 1};
    CHECK(open_chan(c, &chan, s, PROTO, 0, &st) == 0, "open");
    tsvc_of(s)->req_mode = REQ_HOLD;
    rec_t r;
    memset(&r, 0, sizeof(r));
    (void)wasmos_sys_chan_submit_cb(&chan, 0, 1, "h", 1, 8, 0, 0, rec_cb, &r);
    pump();
    st_t closed = {0, 1};
    CHECK(wasmos_sys_chan_close_cb(&chan, 0, st_cb, &closed) == 0, "close");
    CHECK(r.calls == 1 && r.status == WASMOS_ERR_CHAN_CLOSED, "outstanding ends CLOSED at once");
    rec_t late;
    memset(&late, 0, sizeof(late));
    CHECK(wasmos_sys_chan_submit_cb(&chan, 0, 1, "x", 1, 8, 0, 0, rec_cb, &late) ==
              WASMOS_ERR_CHAN_CLOSED,
          "no submissions while closing");
    pump();
    CHECK(tsvc_of(s)->drops == 1, "service dropped it once");
    CHECK(closed.calls == 0, "ack waits for the held handle");
    CHECK(wasmos_sys_chan_req_live(&s->svc, tsvc_of(s)->held[0]) == 0, "handle no longer live");
    CHECK(wasmos_sys_chan_complete(&s->svc, tsvc_of(s)->held[0], 0, 0, "zz", 2) ==
              WASMOS_ERR_CHAN_CLOSED,
          "complete on a dropped channel writes nothing");
    pump();
    CHECK(closed.calls == 1 && closed.status == 0, "acknowledged");
    CHECK(r.calls == 1, "the request ended once");
    CHECK(chan.state == WASMOS_SYS_CHAN_CLOSED, "closed");
    CHECK(live_bufs_of(c->kp.ctx) == 0, "client released its buffers");
    CHECK(mapped_by(s->kp.ctx) == 0 && s->svc.chan_count == 0, "service unmapped and freed it");
    CHECK(g_sim.eps[s->svc.doorbell - EP_BASE].ngrants == 0, "service revoked the client's ring");
    CHECK(g_sim.eps[c->cl.doorbell - EP_BASE].ngrants == 0, "client revoked the service's ring");
    CHECK(wasmos_sys_chan_complete(&s->svc, tsvc_of(s)->held[0], 0, 0, 0, 0) ==
              WASMOS_ERR_CHAN_CLOSED,
          "a stale reference touches nothing");
}

/* A closed channel whose acknowledgement waits for a held handle keeps its
 * windows mapped, so it keeps its place in limit_channels: a second open from
 * that context is BAD_OPEN until the handle completes and the windows are
 * unmapped. */
static void test_a_closing_channel_keeps_its_place_until_unmapped(void) {
    sim_reset();
    party_t* c = client_new();
    party_t* s = party_new();
    wasmos_sys_chan_limits_t l;
    memset(&l, 0, sizeof(l));
    l.protocol = PROTO;
    l.channels = 1;
    service_start(s, &l);
    wasmos_sys_chan_t chan;
    st_t st = {0, 1};
    CHECK(open_chan(c, &chan, s, PROTO, 0, &st) == 0, "open");
    tsvc_of(s)->req_mode = REQ_HOLD;
    rec_t r;
    memset(&r, 0, sizeof(r));
    (void)wasmos_sys_chan_submit_cb(&chan, 0, 1, "h", 1, 8, 0, 0, rec_cb, &r);
    pump();
    st_t closed = {0, 1};
    CHECK(wasmos_sys_chan_close_cb(&chan, 0, st_cb, &closed) == 0, "close");
    pump();
    CHECK(tsvc_of(s)->drops == 1 && closed.calls == 0, "dropped, acknowledgement held");
    CHECK(mapped_by(s->kp.ctx) == 2 && tsvc_of(s)->unmaps == 0,
          "the closing channel's windows stay mapped");
    wasmos_sys_chan_t second;
    st_t st2 = {0, 1};
    const int32_t early = open_chan(c, &second, s, PROTO, 0, &st2);
    CHECK(early == WASMOS_ERR_CHAN_BAD_OPEN,
          "a channel holding windows counts toward limit_channels");
    (void)wasmos_sys_chan_complete(&s->svc, tsvc_of(s)->held[0], 0, 0, 0, 0);
    pump();
    CHECK(closed.calls == 1 && closed.status == 0, "acknowledged once the handle completed");
    CHECK(mapped_by(s->kp.ctx) == 0 && tsvc_of(s)->unmaps == 1, "and unmapped, once");
    if (early != 0) { /* an accepted early open stays linked: never opened twice */
        st2.calls = 0;
        CHECK(open_chan(c, &second, s, PROTO, 0, &st2) == 0, "then the place is free");
    }
}

static void test_service_ends(void) {
    sim_reset();
    party_t* c = client_new();
    party_t* s = service_new(PROTO);
    wasmos_sys_chan_t chan;
    st_t st = {0, 1};
    CHECK(open_chan(c, &chan, s, PROTO, 0, &st) == 0, "open");
    tsvc_of(s)->req_mode = REQ_HOLD;
    rec_t r[2];
    memset(r, 0, sizeof(r));
    (void)wasmos_sys_chan_submit_cb(&chan, 0, 1, "h", 1, 8, 0, 0, rec_cb, &r[0]);
    pump();
    kill_party(s);
    pump();
    CHECK(r[0].calls == 1 && r[0].status == WASMOS_PEER_GONE, "outstanding ends PEER_GONE");
    CHECK(chan.state == WASMOS_SYS_CHAN_CLOSED && chan.status == WASMOS_PEER_GONE, "channel ended");
    CHECK(live_bufs_of(c->kp.ctx) == 0, "buffers released");
    CHECK(wasmos_sys_chan_submit_cb(&chan, 0, 1, "x", 1, 8, 0, 0, rec_cb, &r[1]) ==
              WASMOS_ERR_CHAN_CLOSED,
          "an ended channel refuses submissions");
}

static void test_client_ends(void) {
    sim_reset();
    party_t* c = client_new();
    party_t* s = service_new(PROTO);
    wasmos_sys_chan_t chan;
    st_t st = {0, 1};
    CHECK(open_chan(c, &chan, s, PROTO, 0, &st) == 0, "open");
    tsvc_of(s)->req_mode = REQ_HOLD;
    rec_t r;
    memset(&r, 0, sizeof(r));
    (void)wasmos_sys_chan_submit_cb(&chan, 0, 1, "h", 1, 8, 0, 0, rec_cb, &r);
    pump();
    kill_party(c);
    pump();
    CHECK(tsvc_of(s)->drops == 1, "client's end drops the channel");
    CHECK(mapped_by(s->kp.ctx) == 0, "unmapped at once");
    CHECK(s->svc.chan_count == 1, "kept while a handle is outstanding");
    CHECK(wasmos_sys_chan_complete(&s->svc, tsvc_of(s)->held[0], 0, 0, 0, 0) ==
              WASMOS_ERR_CHAN_CLOSED,
          "complete returns CLOSED");
    CHECK(s->svc.chan_count == 0, "freed with its last handle");
}

/* A hangup delivered by a nested poll inside a handler drops that channel at
 * once; the scan in progress never touches its mappings again and the other
 * channel is still served. */
static party_t* g_nested_victim;
static int g_nested_done;

static void nested_hangup_hook(wasmos_sys_chan_service_t* svc, const wasmos_sys_chan_req_t* req) {
    if (g_nested_done || (char)(uintptr_t)req->chan->user != 'A') {
        return;
    }
    g_nested_done = 1;
    kill_party(g_nested_victim);
    /* The nested poll: messages, then the doorbell and a scan request. */
    party_t* s = &g_party[2];
    sep_t* e = sim_ep(&g_sim, s->ep);
    while (e->n) {
        wasmos_sys_chan_msg_t m = e->inbox[e->head];
        e->head = (e->head + 1) % SIM_INBOX;
        e->n--;
        (void)wasmos_sys_chan_service_on_message(svc, &m);
    }
    wasmos_sys_chan_service_poll(svc);
    CHECK(tsvc_of(s)->drops == 1, "on_drop ran inside the nested poll");
}

static void test_nested_hangup_during_scan(void) {
    sim_reset();
    party_t* c1 = client_new();
    party_t* c2 = client_new();
    party_t* s = service_new(PROTO);
    tsvc_of(s)->next_tag = 'A';
    tsvc_of(s)->req_mode = REQ_HOLD;
    tsvc_of(s)->hook = nested_hangup_hook;
    g_nested_victim = c1;
    g_nested_done = 0;
    wasmos_sys_chan_t a, b;
    st_t st = {0, 1};
    CHECK(open_chan(c1, &a, s, PROTO, 0, &st) == 0, "open A");
    st.calls = 0;
    CHECK(open_chan(c2, &b, s, PROTO, 0, &st) == 0, "open B");
    rec_t r[4];
    memset(r, 0, sizeof(r));
    (void)wasmos_sys_chan_submit_cb(&a, 0, 1, "1", 1, 4, 0, 0, rec_cb, &r[0]);
    (void)wasmos_sys_chan_submit_cb(&a, 0, 1, "2", 1, 4, 0, 0, rec_cb, &r[1]);
    (void)wasmos_sys_chan_submit_cb(&b, 0, 1, "3", 1, 4, 0, 0, rec_cb, &r[2]);
    (void)wasmos_sys_chan_submit_cb(&b, 0, 1, "4", 1, 4, 0, 0, rec_cb, &r[3]);
    party_turn(s);
    CHECK(tsvc_of(s)->drops == 1, "A dropped once");
    CHECK(tsvc_of(s)->norder == 3 && memcmp(tsvc_of(s)->order, "ABB", 3) == 0,
          "A's second record never taken, B served");
    CHECK(wasmos_sys_chan_complete(&s->svc, tsvc_of(s)->held[0], 0, 0, 0, 0) ==
              WASMOS_ERR_CHAN_CLOSED,
          "the record taken before the drop completes CLOSED");
    CHECK(s->svc.chan_count == 1, "A freed with its last handle");
    CHECK(mapped_by(s->kp.ctx) == 2, "only B's rings stay mapped");
    for (int i = 1; i < 3; ++i) {
        (void)wasmos_sys_chan_complete(&s->svc, tsvc_of(s)->held[i], 0, 0, 0, 0);
    }
    pump();
    CHECK(r[2].calls == 1 && r[3].calls == 1, "B's requests completed");
}

/* ===================================================================== */
/* Violations                                                            */
/* ===================================================================== */

static void test_protocol_violations(void) {
    sim_reset();
    party_t* c = client_new();
    party_t* s = service_new(PROTO);
    wasmos_sys_chan_t chan;
    st_t st = {0, 1};
    CHECK(open_chan(c, &chan, s, PROTO, 0, &st) == 0, "open");

    /* A record that fails validation but has a token is answered BAD_REQUEST. */
    wasmos_chan_request_t bad;
    memset(&bad, 0, sizeof(bad));
    bad.token = 99;
    bad.opcode = 7;
    bad.result_target = WASMOS_CHAN_RESULT_INLINE;
    bad.result_max = 100000;
    CHECK(wasmos_ringbuf_write_record(&chan.sq, &bad, sizeof(bad)) == sizeof(bad), "raw record");
    party_turn(s);
    wasmos_chan_completion_t got;
    memcpy(&got, chan.cq.data, sizeof(got));
    CHECK(got.token == 99 && got.status == WASMOS_ERR_CHAN_BAD_REQUEST, "BAD_REQUEST answered");
    CHECK(tsvc_of(s)->drops == 0, "an answerable record keeps the channel");
    /* The client never sent token 99: an unknown token fails the channel. */
    rec_t r;
    memset(&r, 0, sizeof(r));
    tsvc_of(s)->req_mode = REQ_HOLD;
    party_turn(c);
    CHECK(chan.state == WASMOS_SYS_CHAN_CLOSING && chan.status == WASMOS_ERR_CHAN_PROTOCOL,
          "unknown token fails the client's channel");
    pump();
    CHECK(chan.state == WASMOS_SYS_CHAN_CLOSED, "closed after the acknowledgement");

    /* A record shorter than its header drops the channel at the service; the
     * violating client hears nothing (a close without the acknowledgement). */
    wasmos_sys_chan_t chan2;
    st.calls = 0;
    CHECK(open_chan(c, &chan2, s, PROTO, 0, &st) == 0, "reopen");
    uint8_t junk[8] = {0};
    CHECK(wasmos_ringbuf_write_record(&chan2.sq, junk, sizeof(junk)) == sizeof(junk), "junk");
    int drops = tsvc_of(s)->drops;
    party_turn(s);
    CHECK(tsvc_of(s)->drops == drops + 1, "a dead header drops the channel");
    CHECK(mapped_by(s->kp.ctx) == 0, "and unmaps it");

    /* A result over result_max completes RESULT_TOO_LARGE with no bytes. */
    wasmos_sys_chan_t chan3;
    st.calls = 0;
    CHECK(open_chan(c, &chan3, s, PROTO, 0, &st) == 0, "reopen 2");
    tsvc_of(s)->req_mode = REQ_HOLD;
    tsvc_of(s)->nheld = 0;
    (void)wasmos_sys_chan_submit_cb(&chan3, 0, 1, "x", 1, 4, 0, 0, rec_cb, &r);
    pump();
    CHECK(wasmos_sys_chan_complete(&s->svc, tsvc_of(s)->held[0], 0, 0, "toolong", 7) == 0,
          "complete too large");
    pump();
    CHECK(r.calls == 1 && r.status == WASMOS_ERR_CHAN_RESULT_TOO_LARGE && r.len == 0,
          "RESULT_TOO_LARGE, nothing written");
    CHECK(wasmos_sys_chan_complete(&s->svc, tsvc_of(s)->held[0], 0, 0, 0, 0) ==
              WASMOS_ERR_CHAN_CLOSED,
          "a completed handle's reference is stale");
}

/* A result written in pieces before completion (result_write), into a slice. */
static void test_result_write(void) {
    sim_reset();
    party_t* c = client_new();
    party_t* s = service_new(PROTO);
    wasmos_sys_chan_params_t p;
    memset(&p, 0, sizeof(p));
    p.inline_bytes = 16;
    p.result_bytes = 512;
    wasmos_sys_chan_t chan;
    st_t st = {0, 1};
    CHECK(open_chan(c, &chan, s, PROTO, &p, &st) == 0, "open");
    tsvc_of(s)->req_mode = REQ_HOLD;
    rec_t r[2];
    memset(r, 0, sizeof(r));
    (void)wasmos_sys_chan_submit_cb(&chan, 0, 1, "x", 1, 100, 0, 0, rec_cb, &r[0]);
    (void)wasmos_sys_chan_submit_cb(&chan, 0, 1, "y", 1, 12, 0, 0, rec_cb, &r[1]);
    pump();
    wasmos_sys_chan_req_ref_t h0 = tsvc_of(s)->held[0];
    wasmos_sys_chan_req_ref_t h1 = tsvc_of(s)->held[1];
    wasmos_sys_chan_result_target_t tg;
    CHECK(wasmos_sys_chan_result_target(&s->svc, h0, &tg) == 0 &&
              tg.kind == WASMOS_CHAN_RESULT_SLICE && tg.capacity == 100 && tg.borrow_id != 0,
          "slice target described");
    CHECK(wasmos_sys_chan_result_write(&s->svc, h0, 50, "world", 5) == 0, "piece 2");
    CHECK(wasmos_sys_chan_result_write(&s->svc, h0, 0, "hello", 5) == 0, "piece 1");
    CHECK(wasmos_sys_chan_result_write(&s->svc, h0, 98, "abc", 3) ==
              WASMOS_ERR_CHAN_RESULT_TOO_LARGE,
          "past result_max refused");
    CHECK(wasmos_sys_chan_result_write(&s->svc, h1, 0, "inl", 3) == 0, "inline piece");
    (void)wasmos_sys_chan_complete(&s->svc, h0, 0, 0, 0, 0);
    (void)wasmos_sys_chan_complete(&s->svc, h1, 0, 0, 0, 0);
    wasmos_sys_chan_service_flush(&s->svc);
    pump();
    CHECK(r[0].len == 55 && memcmp(r[0].data, "hello", 5) == 0 &&
              memcmp(r[0].data + 50, "world", 5) == 0,
          "slice result assembled");
    CHECK(r[1].len == 3 && memcmp(r[1].data, "inl", 3) == 0, "inline result assembled");
    wasmos_sys_chan_release_result(&chan, r[0].op);
}

/* ===================================================================== */
/* More open checks, validation and results                              */
/* ===================================================================== */

/* Write one raw record into a channel's SQ, publish it and ring the service:
 * a client that writes what it likes. */
static void raw_submit(party_t* c, wasmos_sys_chan_t* chan, const wasmos_chan_request_t* hdr,
                       const void* payload, uint32_t len) {
    uint8_t rec[256];
    memcpy(rec, hdr, sizeof(*hdr));
    if (len) {
        memcpy(rec + sizeof(*hdr), payload, len);
    }
    CHECK(wasmos_ringbuf_write_record(&chan->sq, rec, (uint32_t)sizeof(*hdr) + len) >= 0,
          "raw record stored");
    (void)k_notify(&c->kp, chan->service_doorbell);
}

static wasmos_chan_completion_t cq_slot(const wasmos_sys_chan_t* chan, uint32_t i) {
    wasmos_chan_completion_t c;
    memcpy(&c,
           chan->cq.data + (size_t)(i & (chan->params.cq_entries - 1u)) * chan->slot_bytes,
           sizeof(c));
    return c;
}

/* An ATTACHED record naming no buffer (result_buffer_id 0) is answered
 * BAD_REQUEST and never reaches on_request: there is no range for a result. */
static void test_an_attached_record_naming_no_buffer_is_bad(void) {
    sim_reset();
    party_t* c = client_new();
    party_t* s = service_new(PROTO);
    wasmos_sys_chan_t chan;
    st_t st = {0, 1};
    CHECK(open_chan(c, &chan, s, PROTO, 0, &st) == 0, "open");
    tsvc_of(s)->req_mode = REQ_HOLD;
    wasmos_chan_request_t hdr;
    memset(&hdr, 0, sizeof(hdr));
    hdr.token = 5;
    hdr.opcode = 3;
    hdr.result_target = WASMOS_CHAN_RESULT_ATTACHED;
    hdr.result_max = chan.params.inline_bytes + 64u;
    hdr.result_buffer_id = 0;
    raw_submit(c, &chan, &hdr, 0, 0);
    party_turn(s);
    wasmos_chan_completion_t got = cq_slot(&chan, 0);
    CHECK(tsvc_of(s)->nheld == 0, "on_request never sees it");
    CHECK(got.token == 5 && got.status == WASMOS_ERR_CHAN_BAD_REQUEST, "answered BAD_REQUEST");
}

/* complete() on a channel whose CQ is full writes nothing and drops the
 * channel: it says so (WASMOS_ERR_CHAN_CLOSED), as for any completion that
 * wrote nothing because the channel is gone. */
static void test_a_completion_into_a_full_cq_reports_closed(void) {
    sim_reset();
    party_t* c = client_new();
    party_t* s = service_new(PROTO);
    wasmos_sys_chan_params_t p;
    memset(&p, 0, sizeof(p));
    p.cq_entries = 16;
    wasmos_sys_chan_t chan;
    st_t st = {0, 1};
    CHECK(open_chan(c, &chan, s, PROTO, &p, &st) == 0, "open with 16 CQ slots");
    tsvc_of(s)->req_mode = REQ_HOLD;
    /* A client that never reads its CQ: 16 requests fill it. */
    for (uint32_t i = 0; i < 17u; ++i) {
        wasmos_chan_request_t hdr;
        memset(&hdr, 0, sizeof(hdr));
        hdr.token = 100u + i;
        hdr.opcode = 3;
        hdr.result_target = WASMOS_CHAN_RESULT_INLINE;
        raw_submit(c, &chan, &hdr, 0, 0);
        party_turn(s);
        CHECK(tsvc_of(s)->nheld == 1, "the request is held");
        int32_t rc = wasmos_sys_chan_complete(&s->svc, tsvc_of(s)->held[0], 0, 0, 0, 0);
        tsvc_of(s)->nheld = 0;
        if (i < 16u) {
            CHECK(rc == 0 && tsvc_of(s)->drops == 0, "a completion with room is written");
        } else {
            CHECK(tsvc_of(s)->drops == 1, "the full CQ dropped the channel");
            CHECK(rc == WASMOS_ERR_CHAN_CLOSED, "the completion that found it full reports CLOSED");
        }
    }
}

static int g_flip_done;

static void flip_descriptor(uint32_t buffer, uint8_t* mem) {
    (void)buffer;
    if (!g_flip_done) {
        g_flip_done = 1;
        wasmos_chan_open_t* d = (wasmos_chan_open_t*)mem;
        d->protocol = PROTO + 9;
        d->sq_bytes = 1u << 20;
    }
}

/* The descriptor is copied once: a peer that changes it the instant after the
 * copy changes nothing. Sizes the objects cannot hold are BAD_RING; sizes
 * that do not fit each other BAD_OPEN; a failed open revokes the grant. */
static void test_open_descriptor_checks(void) {
    sim_reset();
    party_t* c = client_new();
    party_t* s = service_new(PROTO);
    wasmos_sys_chan_t chan;
    st_t st = {0, 1};
    g_flip_done = 0;
    g_sim.after_read = flip_descriptor;
    CHECK(open_chan(c, &chan, s, PROTO, 0, &st) == 0, "the copy is what is checked");
    g_sim.after_read = 0;
    CHECK(g_flip_done == 1, "the peer changed the descriptor after the copy");

    wasmos_sys_chan_t b;
    st.calls = 0;
    CHECK(wasmos_sys_chan_open_cb(&c->cl, &b, s->ep, PROTO, 0, 0, st_cb, &st) == 0, "open B");
    ((wasmos_chan_open_t*)b.desc_base)->sq_bytes = 8192; /* the object holds 4096 */
    pump();
    CHECK(st.calls == 1 && st.status == WASMOS_ERR_CHAN_BAD_RING, "SQ smaller than stated");

    wasmos_sys_chan_t d;
    st.calls = 0;
    CHECK(wasmos_sys_chan_open_cb(&c->cl, &d, s->ep, PROTO, 0, 0, st_cb, &st) == 0, "open D");
    ((wasmos_chan_open_t*)d.desc_base)->cq_entries = 128; /* the object holds 64 slots */
    pump();
    CHECK(st.calls == 1 && st.status == WASMOS_ERR_CHAN_BAD_RING, "CQ smaller than stated");

    wasmos_sys_chan_t e;
    st.calls = 0;
    CHECK(wasmos_sys_chan_open_cb(&c->cl, &e, s->ep, PROTO, 0, 0, st_cb, &st) == 0, "open E");
    ((wasmos_chan_open_t*)e.desc_base)->max_request = 4096 - 16; /* 32 + max > sq_bytes */
    pump();
    CHECK(st.calls == 1 && st.status == WASMOS_ERR_CHAN_BAD_OPEN, "max_request too large");
    CHECK(s->svc.chan_count == 1, "only the first channel opened");
    CHECK(live_bufs_of(c->kp.ctx) == 2,
          "failed opens released their buffers (the open one keeps SQ and CQ)");

    party_t* c2 = client_new();
    wasmos_sys_chan_t f;
    st.calls = 0;
    CHECK(open_chan(c2, &f, s, PROTO + 1, 0, &st) == WASMOS_ERR_CHAN_WRONG_PROTOCOL, "refused");
    CHECK(g_sim.eps[c2->cl.doorbell - EP_BASE].ngrants == 0, "failed open revoked the grant");
}

/* Handles are references, not tokens: two in-flight requests with one token
 * each complete with their own opcode; a completed handle's reference is
 * stale; more in flight than cq_entries fails the channel. */
static void test_token_reuse_and_inflight(void) {
    sim_reset();
    party_t* c = client_new();
    party_t* s = service_new(PROTO);
    wasmos_sys_chan_params_t p;
    memset(&p, 0, sizeof(p));
    p.cq_entries = 4;
    wasmos_sys_chan_t chan;
    st_t st = {0, 1};
    CHECK(open_chan(c, &chan, s, PROTO, &p, &st) == 0, "open");
    tsvc_of(s)->req_mode = REQ_HOLD;
    wasmos_chan_request_t h;
    memset(&h, 0, sizeof(h));
    h.token = 5;
    h.opcode = 1;
    raw_submit(c, &chan, &h, 0, 0);
    h.opcode = 2;
    raw_submit(c, &chan, &h, 0, 0);
    party_turn(s);
    CHECK(tsvc_of(s)->nheld == 2, "both taken");
    (void)wasmos_sys_chan_complete(&s->svc, tsvc_of(s)->held[1], 0, 0, 0, 0);
    (void)wasmos_sys_chan_complete(&s->svc, tsvc_of(s)->held[0], 0, 0, 0, 0);
    wasmos_sys_chan_service_flush(&s->svc);
    CHECK(cq_slot(&chan, 0).opcode == 2 && cq_slot(&chan, 1).opcode == 1,
          "each completion carries its own request's opcode");
    CHECK(wasmos_sys_chan_complete(&s->svc, tsvc_of(s)->held[0], 0, 0, 0, 0) ==
              WASMOS_ERR_CHAN_CLOSED,
          "a completed handle's reference is stale");
    CHECK(wasmos_sys_chan_req_live(&s->svc, tsvc_of(s)->held[0]) == 0, "not live");
    /* Five in flight on a four-slot CQ. */
    for (uint32_t i = 0; i < 5; ++i) {
        h.token = 10 + i;
        raw_submit(c, &chan, &h, 0, 0);
    }
    int drops = tsvc_of(s)->drops;
    party_turn(s);
    CHECK(tsvc_of(s)->drops == drops + 1, "more in flight than the CQ holds fails the channel");
}

/* A DEFERred record is copied afresh: the peer's change in between is what is
 * served. The copy a handler sees is private: the peer's change during the
 * handler is not. A rewound SQ read replays nothing. */
static int g_scribble;
static wasmos_sys_chan_t* g_scribble_chan;

static void scribble_hook(wasmos_sys_chan_service_t* svc, const wasmos_sys_chan_req_t* req) {
    (void)svc;
    (void)req;
    if (g_scribble) {
        memset(g_scribble_chan->sq.data, 'X', g_scribble_chan->sq.capacity);
    }
}

static void test_record_copies(void) {
    sim_reset();
    party_t* c = client_new();
    party_t* s = service_new(PROTO);
    wasmos_sys_chan_t chan;
    st_t st = {0, 1};
    CHECK(open_chan(c, &chan, s, PROTO, 0, &st) == 0, "open");
    tsvc_of(s)->req_mode = REQ_DEFER;
    rec_t r;
    memset(&r, 0, sizeof(r));
    CHECK(wasmos_sys_chan_submit_cb(&chan, 0, 1, "abcd", 4, 8, 0, 0, rec_cb, &r) == 0, "submit");
    party_turn(s);
    CHECK(tsvc_of(s)->norder == 0, "deferred");
    chan.sq.data[4 + WASMOS_CHAN_REQUEST_BYTES] = 'Z'; /* the peer rewrites the payload */
    tsvc_of(s)->req_mode = REQ_ECHO;
    wasmos_sys_chan_service_resume(&s->svc);
    pump();
    CHECK(r.calls == 1 && r.len == 4 && memcmp(r.data, "Zbcd", 4) == 0,
          "the record is copied afresh after a DEFER");

    g_scribble = 1;
    g_scribble_chan = &chan;
    tsvc_of(s)->hook = scribble_hook;
    rec_t r2;
    memset(&r2, 0, sizeof(r2));
    CHECK(wasmos_sys_chan_submit_cb(&chan, 0, 1, "hello", 5, 8, 0, 0, rec_cb, &r2) == 0, "submit");
    pump();
    g_scribble = 0;
    tsvc_of(s)->hook = 0;
    CHECK(r2.calls == 1 && memcmp(r2.data, "hello", 5) == 0,
          "the handler's payload is a private copy");

    int seen = tsvc_of(s)->norder;
    chan.sq.hdr->read = 0; /* the peer rewinds the service's read index */
    (void)k_notify(&c->kp, chan.service_doorbell);
    party_turn(s);
    CHECK(tsvc_of(s)->norder == seen, "a rewound read replays nothing");
}

/* A handler that rings the doorbell from a nested poll gets one rescan from
 * the outer scan, and no record is handled twice. */
static wasmos_sys_chan_t* g_nest_chan;
static rec_t g_nest_rec;
static int g_nest_once;

static void nested_submit_hook(wasmos_sys_chan_service_t* svc, const wasmos_sys_chan_req_t* req) {
    (void)req;
    if (g_nest_once) {
        return;
    }
    g_nest_once = 1;
    CHECK(wasmos_sys_chan_submit_cb(g_nest_chan, 0, 2, "n", 1, 8, 0, 0, rec_cb, &g_nest_rec) == 0,
          "nested submit");
    wasmos_sys_chan_service_poll(svc); /* the nested poll: takes the doorbell, owes a scan */
}

static void test_nested_rescan(void) {
    sim_reset();
    party_t* c = client_new();
    party_t* s = service_new(PROTO);
    wasmos_sys_chan_t chan;
    st_t st = {0, 1};
    CHECK(open_chan(c, &chan, s, PROTO, 0, &st) == 0, "open");
    g_nest_chan = &chan;
    g_nest_once = 0;
    memset(&g_nest_rec, 0, sizeof(g_nest_rec));
    tsvc_of(s)->hook = nested_submit_hook;
    rec_t r;
    memset(&r, 0, sizeof(r));
    (void)wasmos_sys_chan_submit_cb(&chan, 0, 1, "o", 1, 8, 0, 0, rec_cb, &r);
    party_turn(s);
    CHECK(tsvc_of(s)->norder == 2, "the outer scan served the nested submission once");
    pump();
    CHECK(r.calls == 1 && g_nest_rec.calls == 1, "both completed once");
    CHECK(tsvc_of(s)->norder == 2, "nothing handled twice");
}

/* Inline results: the boundary, status-only channels, a negative status with
 * its bytes, and 288-byte slots across the CQ's wrap. */
static void test_inline_results(void) {
    sim_reset();
    party_t* c = client_new();
    party_t* s = service_new(PROTO);
    wasmos_sys_chan_params_t p;
    memset(&p, 0, sizeof(p));
    p.inline_bytes = 16;
    p.result_bytes = 256;
    wasmos_sys_chan_t chan;
    st_t st = {0, 1};
    CHECK(open_chan(c, &chan, s, PROTO, &p, &st) == 0, "open");
    rec_t a, b;
    memset(&a, 0, sizeof(a));
    memset(&b, 0, sizeof(b));
    (void)wasmos_sys_chan_submit_cb(&chan, 0, 1, "x", 1, 16, 0, 0, rec_cb, &a);
    (void)wasmos_sys_chan_submit_cb(&chan, 0, 1, "x", 1, 17, 0, 0, rec_cb, &b);
    pump();
    CHECK(a.reply[2] == WASMOS_CHAN_RESULT_INLINE, "exactly inline_bytes goes inline");
    CHECK(b.reply[2] == WASMOS_CHAN_RESULT_SLICE, "one more takes a slice");
    wasmos_sys_chan_release_result(&chan, b.op);

    tsvc_of(s)->req_mode = REQ_HOLD;
    rec_t n;
    memset(&n, 0, sizeof(n));
    (void)wasmos_sys_chan_submit_cb(&chan, 0, 1, "x", 1, 8, 0, 0, rec_cb, &n);
    pump();
    (void)wasmos_sys_chan_complete(&s->svc, tsvc_of(s)->held[0], WASMOS_NOENT, 0, "abc", 3);
    pump();
    CHECK(n.calls == 1 && n.status == WASMOS_NOENT && n.len == 3 && memcmp(n.data, "abc", 3) == 0,
          "a negative status is delivered with its bytes");

    wasmos_sys_chan_params_t q;
    memset(&q, 0, sizeof(q));
    q.inline_bytes = WASMOS_SYS_CHAN_STATUS_ONLY;
    wasmos_sys_chan_t so;
    st.calls = 0;
    tsvc_of(s)->req_mode = REQ_ECHO;
    CHECK(open_chan(c, &so, s, PROTO, &q, &st) == 0, "status-only channel");
    CHECK(so.slot_bytes == WASMOS_CHAN_COMPLETION_BYTES, "slots carry no inline bytes");
    rec_t z;
    memset(&z, 0, sizeof(z));
    CHECK(wasmos_sys_chan_submit_cb(&so, 0, 3, "p", 1, 0, 0, 0, rec_cb, &z) == 0, "status only");
    CHECK(wasmos_sys_chan_submit_cb(&so, 0, 3, "p", 1, 1, 0, 0, rec_cb, &z) ==
              WASMOS_ERR_CHAN_NO_CAPACITY,
          "no result space at all");
    pump();
    CHECK(z.calls == 1 && z.status == 0 && z.len == 0, "status-only round trip");

    wasmos_sys_chan_params_t w;
    memset(&w, 0, sizeof(w));
    w.cq_entries = 4;
    wasmos_sys_chan_t wr;
    st.calls = 0;
    CHECK(open_chan(c, &wr, s, PROTO, &w, &st) == 0, "4 slots of 288 bytes");
    CHECK(wr.slot_bytes == 288, "288-byte slots");
    char big[256];
    int ok = 1;
    for (int i = 0; i < 11; ++i) {
        memset(big, 'a' + i, sizeof(big));
        rec_t t;
        memset(&t, 0, sizeof(t));
        (void)wasmos_sys_chan_submit_cb(&wr, 0, 4, big, sizeof(big), 256, 0, 0, rec_cb, &t);
        pump();
        ok &= t.calls == 1 && t.status == 0 && t.len == 256 && memcmp(t.data, big, 256) == 0;
    }
    CHECK(ok, "slots across the wrap carry whole results");
}

/* The client fails a channel whose service breaks the CQ rules: an inline
 * length over inline_bytes, a mismatched opcode, a positive status. */
static void test_client_protocol_checks(void) {
    for (int which = 0; which < 3; ++which) {
        sim_reset();
        party_t* c = client_new();
        party_t* s = service_new(PROTO);
        wasmos_sys_chan_params_t p;
        memset(&p, 0, sizeof(p));
        p.inline_bytes = 16;
        wasmos_sys_chan_t chan;
        st_t st = {0, 1};
        CHECK(open_chan(c, &chan, s, PROTO, &p, &st) == 0, "open");
        tsvc_of(s)->req_mode = REQ_HOLD;
        rec_t r;
        memset(&r, 0, sizeof(r));
        (void)wasmos_sys_chan_submit_cb(&chan, 0, 6, "x", 1, 8, 0, 0, rec_cb, &r);
        pump();
        (void)wasmos_sys_chan_complete(&s->svc, tsvc_of(s)->held[0], 0, 0, "ok", 2);
        wasmos_sys_chan_service_flush(&s->svc);
        uint8_t* slot = chan.cq.data;
        wasmos_chan_completion_t cc;
        memcpy(&cc, slot, sizeof(cc));
        if (which == 0) {
            cc.result_length = 9; /* over result_max 8 */
        } else if (which == 1) {
            cc.opcode = 7;
        } else {
            cc.status = 5;
        }
        memcpy(slot, &cc, sizeof(cc));
        party_turn(c);
        CHECK(r.calls == 1 && r.status == WASMOS_ERR_CHAN_PROTOCOL, "the request ends PROTOCOL");
        CHECK(chan.state == WASMOS_SYS_CHAN_CLOSING && chan.status == WASMOS_ERR_CHAN_PROTOCOL,
              "the channel fails");
    }
}

/* Out-of-order completion with variable slices: a slow request is held while
 * later ones complete; a request no single hole fits waits and is admitted on
 * the merge; the holes merge back to one when idle. */
static void test_out_of_order_and_holes(void) {
    sim_reset();
    party_t* c = client_new();
    party_t* s = service_new(PROTO);
    wasmos_sys_chan_params_t p;
    memset(&p, 0, sizeof(p));
    p.inline_bytes = 16;
    p.result_bytes = 300;
    wasmos_sys_chan_t chan;
    st_t st = {0, 1};
    CHECK(open_chan(c, &chan, s, PROTO, &p, &st) == 0, "open");
    tsvc_of(s)->req_mode = REQ_HOLD;
    rec_t r[4];
    memset(r, 0, sizeof(r));
    for (int i = 0; i < 3; ++i) {
        (void)wasmos_sys_chan_submit_cb(&chan, 0, 1, "s", 1, 100, 0, 0, rec_cb, &r[i]);
    }
    (void)wasmos_sys_chan_submit_cb(&chan, 0, 1, "d", 1, 150, 0, 0, rec_cb, &r[3]);
    pump();
    CHECK(tsvc_of(s)->nheld == 3, "three slices out, the fourth waits");
    (void)wasmos_sys_chan_complete(&s->svc, tsvc_of(s)->held[1], 0, 0, "B", 1);
    wasmos_sys_chan_service_flush(&s->svc);
    pump();
    CHECK(r[1].calls == 1 && r[0].calls == 0, "the middle one ends first");
    wasmos_sys_chan_release_result(&chan, r[1].op);
    pump();
    CHECK(tsvc_of(s)->nheld == 3, "a 100-byte hole does not fit 150");
    (void)wasmos_sys_chan_complete(&s->svc, tsvc_of(s)->held[0], 0, 0, "A", 1);
    wasmos_sys_chan_service_flush(&s->svc);
    pump();
    wasmos_sys_chan_release_result(&chan, r[0].op);
    pump();
    CHECK(tsvc_of(s)->nheld == 4, "the merged hole admits the waiter");
    (void)wasmos_sys_chan_complete(&s->svc, tsvc_of(s)->held[3], 0, 0, "D", 1);
    (void)wasmos_sys_chan_complete(&s->svc, tsvc_of(s)->held[2], 0, 0, "C", 1);
    wasmos_sys_chan_service_flush(&s->svc);
    pump();
    CHECK(r[2].calls == 1 && r[3].calls == 1, "reverse order completes");
    CHECK(r[2].data[0] == 'C' && r[3].data[0] == 'D', "matched by token");
    wasmos_sys_chan_release_result(&chan, r[2].op);
    wasmos_sys_chan_release_result(&chan, r[3].op);
    CHECK(chan.hole_count == 1 && chan.holes[0].offset == 0 && chan.holes[0].length == 300,
          "holes merge back to one");
}

/* A service refuses a target buffer another client lent it (NOT_LENT) and
 * writes nothing; attach_lent cannot amplify the upstream rights. */
static void test_foreign_target_and_rights(void) {
    sim_reset();
    party_t* c1 = client_new();
    party_t* c2 = client_new();
    party_t* s = service_new(PROTO);
    wasmos_sys_chan_t chan;
    st_t st = {0, 1};
    CHECK(open_chan(c1, &chan, s, PROTO, 0, &st) == 0, "open");
    uint32_t y = 0, ys = 0;
    void* yb = 0;
    k_acquire(&c2->kp, 4096, &y, &yb, &ys);
    CHECK(k_borrow(&c2->kp, s->ep, y, WASMOS_SYS_CHAN_WRITE) > 0, "c2 lends y to S");
    wasmos_chan_request_t h;
    memset(&h, 0, sizeof(h));
    h.token = 3;
    h.opcode = 1;
    h.result_target = WASMOS_CHAN_RESULT_ATTACHED;
    h.result_max = 1024;
    h.result_buffer_id = y;
    raw_submit(c1, &chan, &h, 0, 0);
    party_turn(s);
    CHECK(cq_slot(&chan, 0).token == 3 && cq_slot(&chan, 0).status == WASMOS_ERR_CHAN_NOT_LENT,
          "another client's buffer is NOT_LENT");
    CHECK(tsvc_of(s)->norder == 0, "the handler never saw it");

    party_t* r = relay_setup(8);
    party_t* rr = g_relay.r;
    party_t* b = g_relay.b;
    uint32_t x = 0, xs = 0;
    void* xb = 0;
    k_acquire(&r->kp, 1024, &x, &xb, &xs);
    int32_t up = k_borrow(&r->kp, rr->ep, x, WASMOS_SYS_CHAN_WRITE);
    CHECK(wasmos_sys_chan_attach_lent(&g_relay.down,
                                      x,
                                      r->kp.ctx,
                                      (uint32_t)up,
                                      WASMOS_SYS_CHAN_READ | WASMOS_SYS_CHAN_WRITE) != 0,
          "rights beyond the upstream borrow refused");
    CHECK(reborrows_r_to_b() == 0, "and nothing reborrowed");
    CHECK(wasmos_sys_chan_attach_lent(
              &g_relay.down, x, r->kp.ctx, (uint32_t)up, WASMOS_SYS_CHAN_WRITE) == 0,
          "attach_lent within the rights");
    CHECK(k_lent_borrow(&b->kp, x, rr->kp.ctx, WASMOS_SYS_CHAN_WRITE) > 0,
          "the third party sees the relay's grant");
    CHECK(wasmos_sys_chan_detach_now(&g_relay.down, x) == 0, "detach");
    CHECK(reborrows_r_to_b() == 0, "reborrow undone");
}

/* A DONE slice stays readable after the close and after the service's end;
 * the result buffer is released with the last release_result. An ATTACHED
 * request closed by the client ends only at the acknowledgement, with its
 * range released. */
static void test_done_slices_and_attached_close(void) {
    for (int end = 0; end < 2; ++end) {
        sim_reset();
        party_t* c = client_new();
        party_t* s = service_new(PROTO);
        wasmos_sys_chan_params_t p;
        memset(&p, 0, sizeof(p));
        p.inline_bytes = 16;
        p.result_bytes = 512;
        wasmos_sys_chan_t chan;
        st_t st = {0, 1};
        CHECK(open_chan(c, &chan, s, PROTO, &p, &st) == 0, "open");
        char data[100];
        memset(data, 'q', sizeof(data));
        rec_t r;
        memset(&r, 0, sizeof(r));
        (void)wasmos_sys_chan_submit_cb(&chan, 0, 1, data, sizeof(data), 100, 0, 0, rec_cb, &r);
        pump();
        CHECK(r.op != 0, "slice held");
        uint32_t res = chan.res_id;
        st_t closed = {0, 1};
        if (end == 0) {
            (void)wasmos_sys_chan_close_cb(&chan, 0, st_cb, &closed);
        } else {
            kill_party(s);
        }
        pump();
        CHECK(chan.state == WASMOS_SYS_CHAN_CLOSED, "channel ended");
        CHECK(sim_buf(&g_sim, res) != 0, "result buffer kept for the DONE slice");
        CHECK(r.op && memcmp(r.op->result, data, 100) == 0, "the slice is still readable");
        wasmos_sys_chan_release_result(&chan, r.op);
        CHECK(sim_buf(&g_sim, res) == 0, "released with the last slice");
        CHECK(live_bufs_of(c->kp.ctx) == 0, "nothing left");
    }

    sim_reset();
    party_t* c = client_new();
    party_t* s = service_new(PROTO);
    wasmos_sys_chan_t chan;
    st_t st = {0, 1};
    CHECK(open_chan(c, &chan, s, PROTO, 0, &st) == 0, "open");
    uint32_t x = 0, xs = 0;
    void* xb = 0;
    k_acquire(&c->kp, 4096, &x, &xb, &xs);
    CHECK(wasmos_sys_chan_attach_buffer(&chan, x, 4096, WASMOS_SYS_CHAN_WRITE) == 0, "attach");
    tsvc_of(s)->req_mode = REQ_HOLD;
    rec_t r;
    memset(&r, 0, sizeof(r));
    wasmos_sys_chan_target_t t = {x, 0, 0, 1024, WASMOS_SYS_CHAN_WRITE, 0};
    (void)wasmos_sys_chan_submit_to_cb(&chan, 0, 1, "a", 1, &t, 0, 0, rec_cb, &r);
    pump();
    st_t closed = {0, 1};
    CHECK(wasmos_sys_chan_close_cb(&chan, 0, st_cb, &closed) == 0, "close");
    pump();
    CHECK(r.calls == 0, "an ATTACHED request does not end before the acknowledgement");
    CHECK(c->cl.atts->range_count == 1, "its range is held");
    CHECK(wasmos_sys_chan_complete(&s->svc, tsvc_of(s)->held[0], 0, 0, "zz", 2) ==
              WASMOS_ERR_CHAN_CLOSED,
          "the service's late complete writes nothing");
    pump();
    CHECK(closed.calls == 1, "acknowledged");
    CHECK(r.calls == 1 && r.status == WASMOS_ERR_CHAN_CLOSED, "ends CLOSED at the acknowledgement");
    CHECK(c->cl.atts->range_count == 0, "range released");
    CHECK(((uint8_t*)xb)[0] == 0, "nothing was written into the range");
}

/* ===================================================================== */
/* Deadlines (doc 33 §"Deadlines and cancellation")                      */
/* ===================================================================== */

/* sched_ticks for a timeout in ms, as the library rounds it (up). */
static uint32_t ms_ticks(uint32_t ms) {
    return (uint32_t)(((uint64_t)ms * WASMOS_SCHED_TICK_HZ + 999u) / 1000u);
}

static void advance(uint32_t ticks) {
    g_sim.ticks += ticks;
}

/* An admitted INLINE or SLICE request ends WASMOS_TIMEOUT at its deadline and
 * not a tick before; its token, slot and slice stay held until the late
 * completion, which is then discarded. Ticks wrap. */
static void test_deadline_admitted(void) {
    sim_reset();
    g_sim.ticks = 0xFFFFFFF0u; /* the deadline lies past the wrap */
    party_t* c = client_new();
    party_t* s = service_new(PROTO);
    wasmos_sys_chan_params_t p;
    memset(&p, 0, sizeof(p));
    p.inline_bytes = 16;
    p.result_bytes = 256;
    wasmos_sys_chan_t chan;
    st_t st = {0, 1};
    CHECK(open_chan(c, &chan, s, PROTO, &p, &st) == 0, "open");
    tsvc_of(s)->req_mode = REQ_HOLD;
    rec_t a, b;
    memset(&a, 0, sizeof(a));
    memset(&b, 0, sizeof(b));
    CHECK(wasmos_sys_chan_submit_cb(&chan, 0, 1, "a", 1, 8, 100, 0, rec_cb, &a) == 0, "inline");
    CHECK(wasmos_sys_chan_submit_cb(&chan, 0, 1, "b", 1, 200, 100, 0, rec_cb, &b) == 0, "slice");
    pump();
    CHECK(tsvc_of(s)->nheld == 2, "both admitted");
    uint32_t tick = 0;
    CHECK(wasmos_sys_chan_client_next_deadline(&c->cl, &tick) == 1 &&
              tick == 0xFFFFFFF0u + ms_ticks(100),
          "next deadline is the requests'");
    advance(ms_ticks(100) - 1u);
    party_turn(c);
    CHECK(a.calls == 0 && b.calls == 0, "not a tick early");
    advance(1);
    party_turn(c);
    CHECK(a.calls == 1 && a.status == WASMOS_TIMEOUT, "INLINE ends TIMEOUT");
    CHECK(b.calls == 1 && b.status == WASMOS_TIMEOUT && b.op == 0, "SLICE ends TIMEOUT, no result");
    CHECK(chan.outstanding == 2, "slots stay held");
    CHECK(chan.hole_count == 1 && chan.holes[0].length == 256 - 200, "the slice stays held");
    CHECK(wasmos_sys_chan_client_next_deadline(&c->cl, &tick) == 0, "no deadline left");
    (void)wasmos_sys_chan_complete(&s->svc, tsvc_of(s)->held[0], 0, 0, "late", 4);
    (void)wasmos_sys_chan_complete(&s->svc, tsvc_of(s)->held[1], 0, 0, "late", 4);
    wasmos_sys_chan_service_flush(&s->svc);
    pump();
    CHECK(a.calls == 1 && b.calls == 1, "late completions are discarded");
    CHECK(chan.outstanding == 0 && chan.holes[0].length == 256, "released at the late completion");
    CHECK(chan.state == WASMOS_SYS_CHAN_OPEN, "the channel stays open");
}

/* A backlogged request is removed at its deadline: it held nothing. A
 * request without a deadline never expires. */
static void test_deadline_backlog(void) {
    sim_reset();
    party_t* c = client_new();
    party_t* s = service_new(PROTO);
    wasmos_sys_chan_params_t p;
    memset(&p, 0, sizeof(p));
    p.cq_entries = 2; /* one request admitted, one slot for the acknowledgement */
    wasmos_sys_chan_t chan;
    st_t st = {0, 1};
    CHECK(open_chan(c, &chan, s, PROTO, &p, &st) == 0, "open");
    tsvc_of(s)->req_mode = REQ_HOLD;
    rec_t a, b;
    memset(&a, 0, sizeof(a));
    memset(&b, 0, sizeof(b));
    (void)wasmos_sys_chan_submit_cb(&chan, 0, 1, "a", 1, 8, 0, 0, rec_cb, &a);
    (void)wasmos_sys_chan_submit_cb(&chan, 0, 1, "b", 1, 8, 40, 0, rec_cb, &b);
    pump();
    CHECK(chan.outstanding == 1 && chan.wait_head != 0, "b waits");
    advance(ms_ticks(40));
    party_turn(c);
    CHECK(b.calls == 1 && b.status == WASMOS_TIMEOUT, "the waiting request ends TIMEOUT");
    CHECK(chan.wait_head == 0 && chan.outstanding == 1, "removed; nothing else changed");
    advance(100000);
    party_turn(c);
    CHECK(a.calls == 0, "no deadline, no expiry");
    (void)wasmos_sys_chan_complete(&s->svc, tsvc_of(s)->held[0], 0, 0, "ok", 2);
    wasmos_sys_chan_service_flush(&s->svc);
    pump();
    CHECK(a.calls == 1 && a.status == 0, "a completes");
    CHECK(tsvc_of(s)->nheld == 1, "b never reached the service");
}

/* An ATTACHED request past its deadline, or cancelled, ends only when the
 * service can no longer write its range: at the late completion, at the
 * close acknowledgement, or at the service's hangup; its range is released
 * first. */
static int g_range_at_cb = -1;
static wasmos_sys_chan_client_t* g_range_cl;

static void range_cb(void* user, wasmos_sys_chan_op_t* op) {
    rec_cb(user, op);
    g_range_at_cb = (int)g_range_cl->atts->range_count;
}

static void test_deadline_attached(void) {
    for (int end = 0; end < 3; ++end) {
        sim_reset();
        party_t* c = client_new();
        party_t* s = service_new(PROTO);
        wasmos_sys_chan_t chan;
        st_t st = {0, 1};
        CHECK(open_chan(c, &chan, s, PROTO, 0, &st) == 0, "open");
        uint32_t x = 0, xs = 0;
        void* xb = 0;
        k_acquire(&c->kp, 4096, &x, &xb, &xs);
        CHECK(wasmos_sys_chan_attach_buffer(&chan, x, 4096, WASMOS_SYS_CHAN_WRITE) == 0, "attach");
        tsvc_of(s)->req_mode = REQ_HOLD;
        g_range_cl = &c->cl;
        g_range_at_cb = -1;
        rec_t t, k;
        memset(&t, 0, sizeof(t));
        memset(&k, 0, sizeof(k));
        wasmos_sys_chan_target_t t1 = {x, 0, 0, 1024, WASMOS_SYS_CHAN_WRITE, 0};
        wasmos_sys_chan_target_t t2 = {x, 0, 1024, 1024, WASMOS_SYS_CHAN_WRITE, 0};
        wasmos_sys_chan_op_t kop;
        CHECK(wasmos_sys_chan_submit_to_cb(&chan, 0, 1, "t", 1, &t1, 40, 0, range_cb, &t) == 0,
              "deadline");
        CHECK(wasmos_sys_chan_submit_to_cb(&chan, &kop, 1, "k", 1, &t2, 0, 0, rec_cb, &k) == 0,
              "to cancel");
        pump();
        advance(ms_ticks(40));
        wasmos_sys_chan_cancel(&kop);
        pump();
        CHECK(t.calls == 0 && k.calls == 0, "neither ends while the service may write");
        CHECK(c->cl.atts->range_count == 2, "both ranges held");
        if (end == 0) {
            (void)wasmos_sys_chan_complete(&s->svc, tsvc_of(s)->held[0], 0, 0, 0, 0);
            (void)wasmos_sys_chan_complete(&s->svc, tsvc_of(s)->held[1], 0, 0, 0, 0);
            wasmos_sys_chan_service_flush(&s->svc);
            pump();
            CHECK(t.calls == 1 && t.status == WASMOS_TIMEOUT, "deadline: ends at completion");
            CHECK(k.calls == 1 && k.status == WASMOS_ERR_CHAN_CANCELLED, "cancel: at completion");
        } else if (end == 1) {
            st_t closed = {0, 1};
            (void)wasmos_sys_chan_close_cb(&chan, 0, st_cb, &closed);
            pump();
            CHECK(t.calls == 0, "the acknowledgement waits for the handles");
            (void)wasmos_sys_chan_complete(&s->svc, tsvc_of(s)->held[0], 0, 0, 0, 0);
            (void)wasmos_sys_chan_complete(&s->svc, tsvc_of(s)->held[1], 0, 0, 0, 0);
            pump();
            CHECK(closed.calls == 1 && closed.status == 0, "acknowledged");
            CHECK(t.calls == 1 && t.status == WASMOS_TIMEOUT, "deadline: ends at the ack");
            CHECK(k.calls == 1 && k.status == WASMOS_ERR_CHAN_CANCELLED, "cancel: at the ack");
        } else {
            kill_party(s);
            pump();
            CHECK(t.calls == 1 && t.status == WASMOS_TIMEOUT, "deadline: ends at the hangup");
            CHECK(k.calls == 1 && k.status == WASMOS_ERR_CHAN_CANCELLED, "cancel: at the hangup");
        }
        CHECK(g_range_at_cb == 0 || (end == 0 && g_range_at_cb <= 1),
              "range released before the end");
        CHECK(kop.peer == 0 && kop.status == WASMOS_ERR_CHAN_CANCELLED, "the record took the end");
    }
}

/* An open the service never answers ends WASMOS_TIMEOUT at its deadline and
 * releases every buffer it made and the grant. */
static void test_deadline_open(void) {
    sim_reset();
    party_t* c = client_new();
    party_t* s = service_new(PROTO);
    tsvc_of(s)->open_defer = 1; /* the service holds the offer */
    wasmos_sys_chan_t chan;
    st_t st = {0, 1};
    CHECK(wasmos_sys_chan_open_cb(&c->cl, &chan, s->ep, PROTO, 0, 250, st_cb, &st) == 0, "open");
    pump();
    CHECK(st.calls == 0 && chan.state == WASMOS_SYS_CHAN_OPENING, "pending");
    uint32_t tick = 0;
    CHECK(wasmos_sys_chan_client_next_deadline(&c->cl, &tick) == 1 &&
              tick == g_sim.ticks + ms_ticks(250),
          "the open's deadline");
    advance(ms_ticks(250));
    party_turn(c);
    CHECK(st.calls == 1 && st.status == WASMOS_TIMEOUT, "the open ends TIMEOUT");
    CHECK(live_bufs_of(c->kp.ctx) == 0, "every buffer released");
    CHECK(g_sim.eps[c->cl.doorbell - EP_BASE].ngrants == 0, "the grant revoked");
    CHECK(c->cl.chans == 0, "unlinked");
    tsvc_of(s)->open_defer = 0;
    pump();
    CHECK(s->svc.chan_count == 0, "the service's late look finds the descriptor gone");
}

/* A close the service never acknowledges ends WASMOS_TIMEOUT at its deadline:
 * the library's buffers are released and the slots given back. An ATTACHED
 * request keeps its range and ends at the service's hangup. */
static void test_deadline_close(void) {
    sim_reset();
    party_t* c = client_new();
    party_t* s = service_new(PROTO);
    wasmos_sys_chan_params_t p;
    memset(&p, 0, sizeof(p));
    p.inline_bytes = 16;
    p.result_bytes = 256;
    wasmos_sys_chan_t chan;
    st_t st = {0, 1};
    CHECK(open_chan(c, &chan, s, PROTO, &p, &st) == 0, "open");
    uint32_t x = 0, xs = 0;
    void* xb = 0;
    k_acquire(&c->kp, 4096, &x, &xb, &xs);
    CHECK(wasmos_sys_chan_attach_buffer(&chan, x, 4096, WASMOS_SYS_CHAN_WRITE) == 0, "attach");
    tsvc_of(s)->req_mode = REQ_HOLD;
    rec_t a, b, t;
    memset(&a, 0, sizeof(a));
    memset(&b, 0, sizeof(b));
    memset(&t, 0, sizeof(t));
    (void)wasmos_sys_chan_submit_cb(&chan, 0, 1, "a", 1, 8, 0, 0, rec_cb, &a);
    (void)wasmos_sys_chan_submit_cb(&chan, 0, 1, "b", 1, 200, 0, 0, rec_cb, &b);
    wasmos_sys_chan_target_t t1 = {x, 0, 0, 1024, WASMOS_SYS_CHAN_WRITE, 0};
    (void)wasmos_sys_chan_submit_to_cb(&chan, 0, 1, "t", 1, &t1, 0, 0, rec_cb, &t);
    pump();
    CHECK(tsvc_of(s)->nheld == 3, "three held");
    st_t closed = {0, 1};
    CHECK(wasmos_sys_chan_close_cb(&chan, 100, st_cb, &closed) == 0, "close");
    pump();
    CHECK(a.calls == 1 && b.calls == 1 && a.status == WASMOS_ERR_CHAN_CLOSED, "ended CLOSED");
    CHECK(closed.calls == 0, "the service never acknowledges (it holds the handles)");
    advance(ms_ticks(100));
    party_turn(c);
    CHECK(closed.calls == 1 && closed.status == WASMOS_TIMEOUT, "the close ends TIMEOUT");
    CHECK(chan.sq_id == 0 && chan.cq_id == 0 && chan.res_id == 0, "the library's buffers released");
    CHECK(live_bufs_of(c->kp.ctx) == 1, "only the application's buffer is left");
    CHECK(chan.outstanding == 1 && t.calls == 0, "the ATTACHED request still waits");
    CHECK(c->cl.atts->range_count == 1, "its range is held");
    CHECK(c->cl.chans == &chan, "the channel waits on the list for the hangup");
    kill_party(s);
    pump();
    CHECK(t.calls == 1 && t.status == WASMOS_ERR_CHAN_CLOSED, "ends at the hangup");
    CHECK(c->cl.chans == 0, "unlinked");
    CHECK(closed.calls == 1, "on_closed ran once");

    /* Without ATTACHED requests the channel leaves the list at the deadline. */
    sim_reset();
    c = client_new();
    s = service_new(PROTO);
    st.calls = 0;
    CHECK(open_chan(c, &chan, s, PROTO, 0, &st) == 0, "open");
    tsvc_of(s)->req_mode = REQ_HOLD;
    memset(&a, 0, sizeof(a));
    (void)wasmos_sys_chan_submit_cb(&chan, 0, 1, "a", 1, 8, 0, 0, rec_cb, &a);
    pump();
    closed.calls = 0;
    (void)wasmos_sys_chan_close_cb(&chan, 100, st_cb, &closed);
    pump();
    advance(ms_ticks(100));
    party_turn(c);
    CHECK(closed.calls == 1 && closed.status == WASMOS_TIMEOUT, "TIMEOUT");
    CHECK(c->cl.chans == 0 && live_bufs_of(c->kp.ctx) == 0, "gone, nothing held");
    CHECK(g_sim.eps[c->cl.doorbell - EP_BASE].ngrants == 0, "the grant revoked");
}

/* An acknowledgement before the close's deadline ends it normally; the
 * deadline then never fires. */
static void test_deadline_close_acked(void) {
    sim_reset();
    party_t* c = client_new();
    party_t* s = service_new(PROTO);
    wasmos_sys_chan_t chan;
    st_t st = {0, 1};
    CHECK(open_chan(c, &chan, s, PROTO, 0, &st) == 0, "open");
    st_t closed = {0, 1};
    (void)wasmos_sys_chan_close_cb(&chan, 100, st_cb, &closed);
    pump();
    CHECK(closed.calls == 1 && closed.status == 0, "acknowledged");
    uint32_t tick = 0;
    CHECK(wasmos_sys_chan_client_next_deadline(&c->cl, &tick) == 0, "no deadline left");
    advance(ms_ticks(100));
    pump();
    CHECK(closed.calls == 1, "the deadline never fires");
}

/* Every deadline wasmos_sys_chan_client_next_deadline names is one the poll
 * at that tick acts on, so a caller that parks until it and polls never finds
 * it named again: a loop bounded by it cannot spin. The case walks a close
 * that expires with an ATTACHED request still admitted -- the one state in
 * which a CLOSED channel stays on the client's list -- whose own deadline
 * lies past the close's: that request ends only at the service's hangup, and
 * no deadline is named for it. */
static void test_named_deadlines_are_acted_on(void) {
    sim_reset();
    party_t* c = client_new();
    party_t* s = service_new(PROTO);
    wasmos_sys_chan_t chan;
    st_t st = {0, 1};
    CHECK(open_chan(c, &chan, s, PROTO, 0, &st) == 0, "open");
    uint32_t x = 0, xs = 0;
    void* xb = 0;
    k_acquire(&c->kp, 4096, &x, &xb, &xs);
    CHECK(wasmos_sys_chan_attach_buffer(&chan, x, 4096, WASMOS_SYS_CHAN_WRITE) == 0, "attach");
    tsvc_of(s)->req_mode = REQ_HOLD;
    rec_t t;
    memset(&t, 0, sizeof(t));
    wasmos_sys_chan_target_t t1 = {x, 0, 0, 1024, WASMOS_SYS_CHAN_WRITE, 0};
    CHECK(wasmos_sys_chan_submit_to_cb(&chan, 0, 1, "t", 1, &t1, 500, 0, rec_cb, &t) == 0,
          "an ATTACHED request with a deadline");
    pump();
    st_t closed = {0, 1};
    CHECK(wasmos_sys_chan_close_cb(&chan, 100, st_cb, &closed) == 0, "close");
    pump();
    int named = 0;
    uint32_t tick = 0;
    for (int step = 0; step < 8 && wasmos_sys_chan_client_next_deadline(&c->cl, &tick); ++step) {
        named++;
        if ((int32_t)(tick - g_sim.ticks) > 0) {
            advance(tick - g_sim.ticks);
        }
        party_turn(c);
        uint32_t again = 0;
        CHECK(!wasmos_sys_chan_client_next_deadline(&c->cl, &again) ||
                  (int32_t)(again - g_sim.ticks) > 0,
              "the poll at a named deadline acts on it");
    }
    CHECK(named == 1, "only the close's deadline is named");
    CHECK(closed.calls == 1 && closed.status == WASMOS_TIMEOUT, "the close expired");
    CHECK(chan.state == WASMOS_SYS_CHAN_CLOSED && c->cl.chans == &chan,
          "the CLOSED channel waits on the list for the hangup");
    advance(ms_ticks(1000));
    party_turn(c);
    CHECK(wasmos_sys_chan_client_next_deadline(&c->cl, &tick) == 0,
          "the request's deadline is not named");
    CHECK(t.calls == 0, "the request waits for the hangup");
    kill_party(s);
    pump();
    CHECK(t.calls == 1 && c->cl.chans == 0, "the hangup ends it and unlinks the channel");
}

/* A poll pass reads the clock once, however many channels the client holds,
 * and that one reading expires every channel's due requests. fs-manager holds
 * channels to every backend and polls each turn of its loop. */
static void test_a_poll_reads_the_clock_once_for_every_channel(void) {
    enum { N = 8 };
    sim_reset();
    party_t* c = client_new();
    party_t* s = service_new(PROTO);
    wasmos_sys_chan_params_t p;
    memset(&p, 0, sizeof(p));
    p.inline_bytes = 16;
    static wasmos_sys_chan_t chans[N];
    rec_t recs[N];
    memset(recs, 0, sizeof(recs));
    tsvc_of(s)->req_mode = REQ_HOLD;
    for (int i = 0; i < N; ++i) {
        st_t st = {0, 1};
        CHECK(open_chan(c, &chans[i], s, PROTO, &p, &st) == 0, "open");
        CHECK(wasmos_sys_chan_submit_cb(&chans[i], 0, 1, "a", 1, 8, 100, 0, rec_cb, &recs[i]) == 0,
              "submit");
    }
    pump();
    CHECK(tsvc_of(s)->nheld == N, "every request admitted");
    uint32_t before = g_sim.tick_reads;
    wasmos_sys_chan_client_poll(&c->cl);
    CHECK(g_sim.tick_reads - before == 1u, "one clock reading for the pass");
    advance(ms_ticks(100));
    before = g_sim.tick_reads;
    wasmos_sys_chan_client_poll(&c->cl);
    CHECK(g_sim.tick_reads - before == 1u, "one clock reading for the expiring pass");
    int ended = 0;
    for (int i = 0; i < N; ++i) {
        ended += recs[i].calls == 1 && recs[i].status == WASMOS_TIMEOUT;
    }
    CHECK(ended == N, "the one reading expires every channel's request");
}

/* A client none of whose channels, opens, closes or requests carries a
 * deadline reads no clock: neither a poll nor the deadline query has anything
 * to compare a reading with, and each reading is a host call on a path a
 * client takes every turn of its loop (fs-manager's, every file call's). */
static void test_no_deadline_reads_no_clock(void) {
    enum { N = 4 };
    sim_reset();
    party_t* c = client_new();
    party_t* s = service_new(PROTO);
    wasmos_sys_chan_params_t p;
    memset(&p, 0, sizeof(p));
    p.inline_bytes = 16;
    static wasmos_sys_chan_t chans[N];
    rec_t recs[N];
    memset(recs, 0, sizeof(recs));
    tsvc_of(s)->req_mode = REQ_HOLD;
    for (int i = 0; i < N; ++i) {
        st_t st = {0, 1};
        CHECK(open_chan(c, &chans[i], s, PROTO, &p, &st) == 0, "open");
        CHECK(wasmos_sys_chan_submit_cb(&chans[i], 0, 1, "a", 1, 8, 0, 0, rec_cb, &recs[i]) == 0,
              "submit without a deadline");
    }
    pump();
    CHECK(tsvc_of(s)->nheld == N, "every request admitted");
    uint32_t before = g_sim.tick_reads;
    wasmos_sys_chan_client_poll(&c->cl);
    CHECK(g_sim.tick_reads == before, "a poll with no deadline reads no clock");
    uint32_t tick = 0;
    CHECK(wasmos_sys_chan_client_next_deadline(&c->cl, &tick) == 0, "no deadline");
    CHECK(g_sim.tick_reads == before, "the deadline query with none reads no clock");
    /* One deadline anywhere brings the reading back, once per pass. */
    rec_t timed;
    memset(&timed, 0, sizeof(timed));
    CHECK(wasmos_sys_chan_submit_cb(&chans[0], 0, 1, "b", 1, 8, 100, 0, rec_cb, &timed) == 0,
          "submit with a deadline");
    pump();
    before = g_sim.tick_reads;
    wasmos_sys_chan_client_poll(&c->cl);
    CHECK(g_sim.tick_reads - before == 1u, "one reading once a deadline exists");
    advance(ms_ticks(100));
    pump();
    CHECK(timed.calls == 1 && timed.status == WASMOS_TIMEOUT, "the deadline still fires");
    int open = 0;
    for (int i = 0; i < N; ++i) {
        open += recs[i].calls == 0;
    }
    CHECK(open == N, "the requests without a deadline stay outstanding");
}

int main(void) {
    printf("test_libsys_chan\n");
    test_open_and_inline_round_trip();
    test_open_refusals();
    test_open_foreign_doorbell();
    test_open_grant_full();
    test_slice_results_and_backlog();
    test_release_result_inside_the_callback();
    test_resubmit_while_the_channel_ends();
    test_a_completion_published_before_the_service_ends_is_delivered();
    test_a_corrupt_sq_read_ends_the_waiting_request();
    test_on_drop_completes_outside_a_scan();
    test_a_record_whose_consume_fails_is_not_taken_again();
    test_a_woken_producer_still_short_of_room_arms_again();
    test_an_attached_record_naming_no_buffer_is_bad();
    test_a_completion_into_a_full_cq_reports_closed();
    test_fixed_chunks();
    test_cq_backlog();
    test_sq_full_arms_space();
    test_batching();
    test_scan_cursor();
    test_request_defer();
    test_open_defer_cap();
    test_open_defer_dropped_by_hangup();
    test_attach_and_detach_now();
    test_attach_shared_and_inline_copy();
    test_detach_dma_mapped_retry();
    test_detach_waiting_for_a_retry_ends_at_the_hangup();
    test_relay_upstream_targets();
    test_relay_dma_mapped_and_keying();
    test_relay_on_drop_cancels();
    test_input_targets();
    test_target_names_the_lenders_grant();
    test_input_and_result_targets_share_a_lent_attachment();
    test_cancel();
    test_close();
    test_a_closing_channel_keeps_its_place_until_unmapped();
    test_service_ends();
    test_client_ends();
    test_nested_hangup_during_scan();
    test_protocol_violations();
    test_result_write();
    test_open_descriptor_checks();
    test_token_reuse_and_inflight();
    test_record_copies();
    test_nested_rescan();
    test_inline_results();
    test_client_protocol_checks();
    test_out_of_order_and_holes();
    test_foreign_target_and_rights();
    test_done_slices_and_attached_close();
    test_deadline_admitted();
    test_deadline_backlog();
    test_deadline_attached();
    test_deadline_open();
    test_deadline_close();
    test_deadline_close_acked();
    test_named_deadlines_are_acted_on();
    test_a_poll_reads_the_clock_once_for_every_channel();
    test_no_deadline_reads_no_clock();
    sim_reset();
    printf("%d checks, %d failures\n", g_checks, g_failures);
    return g_failures ? 1 : 0;
}
