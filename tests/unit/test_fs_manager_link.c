/* test_fs_manager_link.c -- fs-manager's completion channels to its backends
 * (src/services/fs_manager/fs_manager_link.h; docs/architecture/33-completion-
 * ports.md, "The backend link").
 *
 * The link runs unmodified over the channel library (src/libsys/common/chan.c)
 * and the simulated kernel of chan_sim.c. Three kinds of party take turns on
 * this one thread: F, fs-manager's channel client with its link set; one or
 * more backends B, each the library's service core answering per the case;
 * and an application A, whose transfer buffer F names by the borrow A lent it
 * (upstream_borrow). pump() hands every party its messages, polls it, and
 * runs F's fsmgr_links_poll, for a fixed number of rounds.
 *
 * Every case reports through CHECK; main() fails when any did. */

#include "chan_sim.h"
#include "wasmos/chan.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "fs_manager_link.h"
#include "wasmos_constants.h"
#include "wasmos_driver_abi.h"
#include "wasmos_opcodes.h"

static int g_failures;
static int g_checks;

/* Client and service cores live as long as their process and have no
 * teardown, so the cores a case leaves behind are not leaks. */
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

/* --- parties --- */

#define HELD_MAX 256

typedef struct {
    kparty_t kp;
    uint32_t ep;
    int is_client;
    int is_service;
    wasmos_sys_chan_client_t cl;
    wasmos_sys_chan_service_t svc;
    /* As a backend: */
    int hold;        /* keep every request; the case completes them */
    int open_defer;  /* on_open answers DEFER while set */
    int32_t open_rc; /* on_open refuses with this while non-zero */
    int opens;       /* channels accepted */
    int nheld;
    int requests; /* requests taken */
    uint32_t held_opcode[HELD_MAX];
    wasmos_sys_chan_req_ref_t held[HELD_MAX];
    uint32_t closes_seen;
} party_t;

static party_t g_party[6];
static int g_nparty;
static int g_dead[8];

/* F's link set and its clock. */
static fsmgr_links_t g_set;
static party_t* g_f;
static uint32_t g_now_ms;

static int32_t b_on_open(wasmos_sys_chan_service_t* svc, wasmos_sys_chan_svc_chan_t* chan,
                         uint32_t context, void* user) {
    party_t* b = user;
    (void)svc;
    (void)chan;
    (void)context;
    if (b->open_defer) {
        return WASMOS_SYS_CHAN_DEFER;
    }
    if (b->open_rc) {
        return b->open_rc;
    }
    b->opens++;
    return 0;
}

/* A backend's answer: BACKEND_INFO names "/t"; with `hold` every other request
 * is kept for the case to complete; else it completes at once with reply[0] =
 * its opcode and the payload as its result. */
static int32_t b_on_request(wasmos_sys_chan_service_t* svc, const wasmos_sys_chan_req_t* req,
                            void* user) {
    party_t* b = user;
    b->requests++;
    if (req->opcode == FS_IPC_CLOSE_REQ) {
        b->closes_seen++;
    }
    if (req->opcode == FSMGR_IPC_BACKEND_INFO_REQ) {
        const uint32_t reply[4] = {FSMGR_BACKEND_PSEUDO, FS_TYPE_TMPFS, 2, 0};
        (void)wasmos_sys_chan_complete(svc, req->ref, 0, reply, "/t", 2);
        return 0;
    }
    if (b->hold && b->nheld < HELD_MAX) {
        b->held[b->nheld] = req->ref;
        b->held_opcode[b->nheld] = req->opcode;
        b->nheld++;
        return 0;
    }
    const uint32_t reply[4] = {req->opcode, req->length, 0, 0};
    uint32_t n = req->length < req->result_max ? req->length : req->result_max;
    (void)wasmos_sys_chan_complete(svc, req->ref, 0, reply, req->payload, n);
    return 0;
}

static void b_on_drop(wasmos_sys_chan_service_t* svc, wasmos_sys_chan_svc_chan_t* chan,
                      uint32_t context, void* user) {
    (void)svc;
    (void)chan;
    (void)context;
    (void)user;
}

static const wasmos_sys_chan_service_ops_t g_bops = {b_on_open, b_on_request, b_on_drop, 0};

/* --- F's link events --- */

typedef struct {
    int control_up, up, failed, idle, slow;
    int32_t failed_status;
    int refused;
    int open_rest_on_control_up; /* open ipc and data at EV_CONTROL_UP */
} events_t;

static events_t g_ev;

static void f_on_event(void* user, fsmgr_link_t* link, fsmgr_link_event_t ev, int32_t status) {
    (void)user;
    switch (ev) {
    case FSMGR_LINK_EV_CONTROL_UP:
        g_ev.control_up++;
        if (g_ev.open_rest_on_control_up) {
            (void)fsmgr_link_open_rest(link);
        }
        break;
    case FSMGR_LINK_EV_UP:
        g_ev.up++;
        break;
    case FSMGR_LINK_EV_FAILED:
        g_ev.failed++;
        g_ev.failed_status = status;
        break;
    case FSMGR_LINK_EV_IDLE:
        g_ev.idle++;
        break;
    case FSMGR_LINK_EV_SLOW_OPEN:
        g_ev.slow++;
        break;
    }
}

static uint32_t f_now(void* user) {
    (void)user;
    return g_now_ms;
}

static void f_close_refused(void* user, fsmgr_link_t* link, uint32_t fd, int32_t status) {
    (void)user;
    (void)link;
    (void)fd;
    (void)status;
    g_ev.refused++;
}

static const fsmgr_link_ops_t g_fops = {f_on_event, f_now, f_close_refused};

/* --- setup and turns --- */

static void reset(void) {
    sim_clear();
    memset(g_party, 0, sizeof(g_party));
    memset(g_dead, 0, sizeof(g_dead));
    memset(&g_ev, 0, sizeof(g_ev));
    g_ev.open_rest_on_control_up = 1;
    g_nparty = 0;
    g_now_ms = 0;
}

static party_t* party_new(void) {
    party_t* p = &g_party[g_nparty];
    p->kp.s = &g_sim;
    p->kp.ctx = (uint32_t)(g_nparty + 1);
    p->ep = sim_ep_create(&g_sim, p->kp.ctx, 0);
    g_nparty++;
    return p;
}

static party_t* f_new(void) {
    party_t* f = party_new();
    f->is_client = 1;
    CHECK(wasmos_sys_chan_client_init_ops(&f->cl, &g_kops, &f->kp, f->ep) == 0, "client init");
    fsmgr_links_init(&g_set, &f->cl, &g_fops, 0);
    g_f = f;
    return f;
}

/* A backend admitting fs-manager's control, ipc and data channels and a full
 * stream pool, at the sizes the link asks for. */
static party_t* backend_new(void) {
    party_t* b = party_new();
    wasmos_sys_chan_limits_t l;
    memset(&l, 0, sizeof(l));
    l.protocol = CHAN_PROTOCOL_FS;
    l.sq_bytes = 16384;
    l.cq_entries = 64;
    l.inline_bytes = 256;
    l.max_request = 4064;
    l.channels = 3u + FSMGR_STREAM_CHANS_MAX + 1u;
    b->is_service = 1;
    CHECK(wasmos_sys_chan_service_init_ops(&b->svc, &g_kops, &b->kp, &l, &g_bops, b) == 0,
          "service init");
    return b;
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
        int taken = 0;
        if (p->is_service) {
            taken = wasmos_sys_chan_service_on_message(&p->svc, &m);
        }
        if (!taken && p->is_client) {
            (void)wasmos_sys_chan_client_on_message(&p->cl, &m);
            if (m.type == WASMOS_IPC_HANGUP) {
                fsmgr_link_on_hangup(&g_set, m.arg0);
            }
        }
    }
    if (p->is_service) {
        wasmos_sys_chan_service_poll(&p->svc);
    }
    if (p->is_client) {
        wasmos_sys_chan_client_poll(&p->cl);
        fsmgr_links_poll(&g_set);
    }
}

static void pump(void) {
    for (int round = 0; round < 16; ++round) {
        for (int i = 0; i < g_nparty; ++i) {
            party_turn(&g_party[i]);
        }
    }
}

static void kill_party(party_t* p) {
    g_dead[p->kp.ctx] = 1;
    sim_kill(&g_sim, p->kp.ctx);
}

/* Complete the backend's held request `i` with reply[0] = its opcode. */
static void b_complete(party_t* b, int i, int32_t status) {
    const uint32_t reply[4] = {b->held_opcode[i], 0, 0, 0};
    CHECK(wasmos_sys_chan_complete(&b->svc, b->held[i], status, reply, 0, 0) == 0, "complete");
}

/* F's link to `b`, brought UP. */
static fsmgr_link_t* link_up(party_t* b) {
    int32_t rc = 1;
    fsmgr_link_t* link = fsmgr_link_sight(&g_set, b->ep, 7, &rc);
    CHECK(link && rc == 0, "sighting starts the link");
    pump();
    CHECK(link && link->state == FSMGR_LINK_UP, "link up");
    return link;
}

/* --- submissions --- */

typedef struct {
    int calls;
    int32_t status;
    uint32_t reply[4];
    uint32_t len;
    uint8_t data[64];
    int probe_reborrows; /* reborrows of `probe_upstream` live when the callback ran */
    uint32_t probe_upstream;
} rec_t;

static int reborrows_of(uint32_t upstream) {
    int n = 0;
    for (int i = 0; i < g_sim.nborrows; ++i) {
        n += g_sim.borrows[i].live && g_sim.borrows[i].upstream == upstream;
    }
    return n;
}

static void rec_cb(void* user, int32_t status, const uint32_t reply[4], const uint8_t* result,
                   uint32_t result_length) {
    rec_t* r = user;
    r->calls++;
    r->status = status;
    memcpy(r->reply, reply, sizeof(r->reply));
    r->len = result_length;
    if (result && result_length <= sizeof(r->data)) {
        memcpy(r->data, result, result_length);
    }
    if (r->probe_upstream) {
        r->probe_reborrows = reborrows_of(r->probe_upstream);
    }
}

static fsmgr_sub_t* submit(fsmgr_link_t* link, fsmgr_link_kind_t kind, uint32_t opcode,
                           const wasmos_sys_chan_target_t* target, rec_t* r, int32_t* rc) {
    wasmos_fs_fd_req_t req = {3, 0, 0, 0};
    return fsmgr_link_submit(link, kind, opcode, &req, sizeof(req), 64, target, 0, rec_cb, r, rc);
}

/* An application buffer of `size` bytes lent to F with `rights`: *grant is F's
 * borrow, the upstream of every target naming it. */
static uint32_t app_buffer(party_t* a, uint32_t size, uint32_t rights, uint32_t* grant) {
    uint32_t id = 0, got = 0;
    void* base = 0;
    CHECK(k_acquire(&a->kp, size, &id, &base, &got) == 0, "acquire");
    int32_t b = k_borrow(&a->kp, g_f->ep, id, rights);
    CHECK(b > 0, "app lends its buffer to F");
    *grant = (uint32_t)b;
    return id;
}

/* A result target in `a`'s buffer, named by F's grant and lent by `a`. */
static wasmos_sys_chan_target_t target_of(const party_t* a, uint32_t buf, uint32_t grant,
                                          uint32_t off, uint32_t cap) {
    wasmos_sys_chan_target_t t = {buf, grant, off, cap, WASMOS_SYS_CHAN_WRITE, a->kp.ctx};
    return t;
}

/* ===================================================================== */

/* The channel a request rides (doc 33, "The backend link"), and who the
 * process manager is: the owner of the endpoint it sent from, never what its
 * arguments name. */
static void test_channel_choice_and_process_manager(void) {
    CHECK(fsmgr_link_choose(1, 0, 0) == FSMGR_LINK_CONTROL, "the PM's requests ride control");
    CHECK(fsmgr_link_choose(0, 1, 0) == FSMGR_LINK_CONTROL, "fs-manager's own ride control");
    CHECK(fsmgr_link_choose(0, 0, 0) == FSMGR_LINK_IPC, "another client's ride ipc");
    CHECK(fsmgr_link_choose(1, 0, 1) == FSMGR_LINK_STREAM, "a stream READ rides the pool");
    CHECK(fsmgr_link_choose(0, 0, 1) == FSMGR_LINK_STREAM, "anyone's stream READ");
    CHECK(fsmgr_link_is_process_manager(3, 3), "the PM endpoint's owner is the PM");
    CHECK(!fsmgr_link_is_process_manager(4, 3), "a source naming the PM's context is not");
    CHECK(!fsmgr_link_is_process_manager(-1, -1), "an unknown owner is nobody");
}

/* A backend is opened once per endpoint: control at the first sighting, ipc
 * and data after it is answered; a second sighting -- the lookup's result and
 * the ADD in either order -- while the channels open or are open is ignored. A
 * backend at a new endpoint (a restart) is opened again. */
static void test_a_backend_seen_twice_is_opened_once(void) {
    reset();
    (void)f_new();
    party_t* b = backend_new();
    int32_t rc = 1;
    fsmgr_link_t* link = fsmgr_link_sight(&g_set, b->ep, 7, &rc);
    CHECK(link && rc == 0, "first sighting");
    CHECK(fsmgr_link_sight(&g_set, b->ep, 7, &rc) == 0 && rc == 0, "second ignored while opening");
    pump();
    CHECK(g_ev.control_up == 1 && g_ev.up == 1, "control, then ipc and data, once");
    CHECK(b->opens == 3, "three channels opened");
    CHECK(fsmgr_link_sight(&g_set, b->ep, 7, &rc) == 0, "a sighting of an open link is ignored");
    pump();
    CHECK(b->opens == 3, "no second set of opens");

    party_t* b2 = backend_new();
    fsmgr_link_t* again = fsmgr_link_sight(&g_set, b2->ep, 8, &rc);
    CHECK(again && again != link, "a new endpoint is a new link");
    pump();
    CHECK(b2->opens == 3 && g_ev.up == 2, "and is opened");
}

/* An open that is refused fails the link: reported once, its open channels
 * closed, nothing routed to it; a later sighting of the endpoint is ignored. */
static void test_a_refused_open_fails_the_link(void) {
    reset();
    (void)f_new();
    party_t* b = backend_new();
    b->open_rc = WASMOS_NOMEM;
    int32_t rc = 0;
    fsmgr_link_t* link = fsmgr_link_sight(&g_set, b->ep, 7, &rc);
    pump();
    CHECK(g_ev.failed == 1 && g_ev.failed_status == WASMOS_NOMEM, "failed once, with the code");
    CHECK(link->state == FSMGR_LINK_FAILED, "the link is failed");
    rec_t r;
    memset(&r, 0, sizeof(r));
    CHECK(submit(link, FSMGR_LINK_CONTROL, FS_IPC_CLOSE_REQ, 0, &r, &rc) == 0 &&
              rc == WASMOS_ERR_FS_BACKEND_IPC,
          "nothing is routed to a failed link");
    b->open_rc = 0;
    CHECK(fsmgr_link_sight(&g_set, b->ep, 7, &rc) == 0, "a later sighting is ignored");
    pump();
    CHECK(b->opens == 0, "and opens nothing");
}

/* An open still unanswered after 10 s is reported once and keeps waiting
 * (round-9 MINOR 2); the backend's end ends it. */
static void test_a_slow_open_is_logged_once_and_waits(void) {
    reset();
    (void)f_new();
    party_t* b = backend_new();
    b->open_defer = 1;
    int32_t rc = 0;
    fsmgr_link_t* link = fsmgr_link_sight(&g_set, b->ep, 7, &rc);
    pump();
    CHECK(fsmgr_links_next_deadline_ms(&g_set) == (int32_t)FSMGR_LINK_OPEN_LOG_MS,
          "the report bounds the park");
    g_now_ms = FSMGR_LINK_OPEN_LOG_MS - 1u;
    pump();
    CHECK(g_ev.slow == 0, "not before 10 s");
    g_now_ms = FSMGR_LINK_OPEN_LOG_MS;
    pump();
    g_now_ms = 3u * FSMGR_LINK_OPEN_LOG_MS;
    pump();
    CHECK(g_ev.slow == 1, "reported once");
    CHECK(link->state == FSMGR_LINK_OPENING && g_ev.failed == 0, "still waiting");
    CHECK(fsmgr_links_next_deadline_ms(&g_set) < 0, "nothing more bounds the park");
    kill_party(b);
    pump();
    CHECK(g_ev.failed == 1 && g_ev.failed_status == WASMOS_PEER_GONE, "the hangup ends it");
    CHECK(fsmgr_link_find(&g_set, b->ep) == 0, "the link is down");
}

/* At most 16 induced CLOSEs are in flight on one control channel; the rest
 * wait in the link's queue and go as earlier ones complete -- 40 queued for one
 * backend all go (round-9 MINOR 9). A mount counts them as owed. */
static void test_induced_closes_are_capped_and_all_go(void) {
    reset();
    (void)f_new();
    party_t* b = backend_new();
    fsmgr_link_t* link = link_up(b);
    b->hold = 1;
    for (uint32_t i = 0; i < 40u; ++i) {
        fsmgr_link_close_fd(link, i);
    }
    pump();
    CHECK(b->nheld == (int)FSMGR_RELEASE_CLOSES_MAX, "16 in flight");
    CHECK(fsmgr_link_closes_owed(link) == 40u, "40 owed");
    int done = 0;
    while (done < b->nheld) {
        b_complete(b, done++, 0);
        pump();
    }
    CHECK(b->closes_seen == 40u, "all 40 went");
    CHECK(fsmgr_link_closes_owed(link) == 0u, "none owed");
    CHECK(g_ev.refused == 0, "none refused");
}

/* READs naming one application buffer share one reborrow of F's grant; the
 * library undoes it before the last one's callback, where the client is
 * answered, and F makes no attach or detach call (round-8 M-D). */
static void test_requests_on_one_buffer_share_one_reborrow(void) {
    reset();
    (void)f_new();
    party_t* b = backend_new();
    party_t* a = party_new();
    fsmgr_link_t* link = link_up(b);
    b->hold = 1;
    uint32_t grant = 0;
    uint32_t buf = app_buffer(a, 8192, WASMOS_SYS_CHAN_WRITE, &grant);
    wasmos_sys_chan_target_t t1 = target_of(a, buf, grant, 0, 1024);
    wasmos_sys_chan_target_t t2 = target_of(a, buf, grant, 4096, 1024);
    rec_t r1, r2;
    memset(&r1, 0, sizeof(r1));
    memset(&r2, 0, sizeof(r2));
    r1.probe_upstream = grant;
    r2.probe_upstream = grant;
    int32_t rc = 0;
    CHECK(submit(link, FSMGR_LINK_IPC, FS_IPC_READ_REQ, &t1, &r1, &rc) && rc == 0, "read 1");
    CHECK(submit(link, FSMGR_LINK_IPC, FS_IPC_READ_REQ, &t2, &r2, &rc) && rc == 0, "read 2");
    pump();
    CHECK(b->nheld == 2, "backend holds both");
    CHECK(reborrows_of(grant) == 1, "one reborrow serves both");
    b_complete(b, 0, 0);
    pump();
    CHECK(r1.calls == 1 && r1.probe_reborrows == 1, "kept while another holds it");
    b_complete(b, 1, 0);
    pump();
    CHECK(r2.calls == 1 && r2.probe_reborrows == 0, "undone before the last callback");
    CHECK(fsmgr_link_inflight(link) == 0u, "nothing in flight");
}

/* A target of at most inline_bytes goes inline: the library copies the result
 * into the client's range itself, so the backend is lent nothing. */
static void test_an_inline_target_makes_no_reborrow(void) {
    reset();
    (void)f_new();
    party_t* b = backend_new();
    party_t* a = party_new();
    fsmgr_link_t* link = link_up(b);
    b->hold = 1;
    uint32_t grant = 0;
    uint32_t buf = app_buffer(a, 4096, WASMOS_SYS_CHAN_WRITE, &grant);
    wasmos_sys_chan_target_t t = target_of(a, buf, grant, 0, 64);
    rec_t r;
    memset(&r, 0, sizeof(r));
    int32_t rc = 0;
    CHECK(submit(link, FSMGR_LINK_IPC, FS_IPC_READ_REQ, &t, &r, &rc) && rc == 0, "read");
    pump();
    CHECK(b->nheld == 1, "held");
    CHECK(reborrows_of(grant) == 0, "no reborrow for an inline target");
    const uint32_t reply[4] = {5, 0, 0, 0};
    CHECK(wasmos_sys_chan_complete(&b->svc, b->held[0], 0, reply, "hello", 5) == 0, "answer");
    pump();
    CHECK(r.calls == 1 && r.status == 0 && r.reply[0] == 5u, "answered");
    CHECK(memcmp(sim_buf(&g_sim, buf)->mem, "hello", 5) == 0, "copied into the client's range");
}

/* A target overlapping a range an outstanding request holds is refused at
 * submit (round-9 MINOR 8), and nothing reaches the backend. */
static void test_an_overlapping_target_is_refused(void) {
    reset();
    (void)f_new();
    party_t* b = backend_new();
    party_t* a = party_new();
    fsmgr_link_t* link = link_up(b);
    b->hold = 1;
    uint32_t grant = 0;
    uint32_t buf = app_buffer(a, 8192, WASMOS_SYS_CHAN_WRITE, &grant);
    wasmos_sys_chan_target_t t1 = target_of(a, buf, grant, 0, 1024);
    wasmos_sys_chan_target_t t2 = target_of(a, buf, grant, 512, 1024);
    rec_t r1, r2;
    memset(&r1, 0, sizeof(r1));
    memset(&r2, 0, sizeof(r2));
    int32_t rc = 0;
    CHECK(submit(link, FSMGR_LINK_IPC, FS_IPC_READ_REQ, &t1, &r1, &rc) != 0, "first");
    CHECK(submit(link, FSMGR_LINK_IPC, FS_IPC_READ_REQ, &t2, &r2, &rc) == 0 &&
              rc == WASMOS_ERR_CHAN_NOT_ATTACHED,
          "overlap refused NOT_ATTACHED");
    pump();
    CHECK(b->nheld == 1 && r2.calls == 0, "nothing forwarded, no callback");
    CHECK(fsmgr_link_inflight(link) == 1u, "the refusal counts nothing");
}

/* A stream READ waits for a pool channel with room; the pool opens another
 * when every one is full, up to 16, and waiting READs go in order. An extra
 * channel left idle closes; the last one stays. */
static void test_the_stream_pool_grows_and_shrinks(void) {
    reset();
    (void)f_new();
    party_t* b = backend_new();
    party_t* a = party_new();
    fsmgr_link_t* link = link_up(b);
    b->hold = 1;
    uint32_t grant = 0;
    uint32_t buf = app_buffer(a, 70u * 32u, WASMOS_SYS_CHAN_WRITE, &grant);
    static rec_t r[70];
    memset(r, 0, sizeof(r));
    int32_t rc = 0;
    for (uint32_t i = 0; i < 70u; ++i) {
        wasmos_sys_chan_target_t t = target_of(a, buf, grant, i * 32u, 32u);
        CHECK(submit(link, FSMGR_LINK_STREAM, FS_IPC_READ_REQ, &t, &r[i], &rc) && rc == 0,
              "stream read taken");
    }
    pump();
    CHECK(link->stream_count == 2u, "a second channel opened when the first filled");
    CHECK(b->opens == 5, "control, ipc, data and two stream channels");
    CHECK(b->nheld == 70, "every read reached the backend");
    CHECK(fsmgr_link_inflight(link) == 70u, "all in flight");
    for (int i = 0; i < b->nheld; ++i) {
        b_complete(b, i, 0);
    }
    pump();
    int ended = 0;
    for (uint32_t i = 0; i < 70u; ++i) {
        ended += r[i].calls == 1 && r[i].status == 0;
    }
    CHECK(ended == 70, "each read ended once");
    CHECK(link->stream_count == 1u, "the idle extra channel closed, the last stayed");
}

/* A stream READ without a target -- a channel client's INLINE result -- is
 * inline on the stream channel too (inline_bytes 256), also when it waits for
 * the pool to grow; one asking more than a stream channel holds inline is
 * refused. */
static void test_a_stream_read_without_a_target_is_inline(void) {
    reset();
    (void)f_new();
    party_t* b = backend_new();
    fsmgr_link_t* link = link_up(b);
    b->hold = 1;
    static rec_t r[70];
    memset(r, 0, sizeof(r));
    const wasmos_fs_fd_req_t req = {3, 0, 0, 0};
    int32_t rc = 0;
    for (uint32_t i = 0; i < 70u; ++i) {
        CHECK(fsmgr_link_submit(link,
                                FSMGR_LINK_STREAM,
                                FS_IPC_READ_REQ,
                                &req,
                                sizeof(req),
                                64,
                                0,
                                0,
                                rec_cb,
                                &r[i],
                                &rc) != 0 &&
                  rc == 0,
              "an inline stream read is taken");
    }
    pump();
    CHECK(link->stream_count == 2u, "the pool grew for the reads that waited");
    CHECK(b->nheld == 70, "every read reached the backend");
    b->hold = 0;
    for (int i = 0; i < b->nheld; ++i) {
        const uint32_t reply[4] = {16, 0, 0, 0};
        CHECK(wasmos_sys_chan_complete(&b->svc, b->held[i], 0, reply, &req, sizeof(req)) == 0,
              "complete with an inline result");
    }
    pump();
    int ended = 0;
    for (uint32_t i = 0; i < 70u; ++i) {
        ended += r[i].calls == 1 && r[i].status == 0 && r[i].len == sizeof(req) &&
                 memcmp(r[i].data, &req, sizeof(req)) == 0;
    }
    CHECK(ended == 70, "each read ended once with its inline result");
    rc = 0;
    CHECK(fsmgr_link_submit(link,
                            FSMGR_LINK_STREAM,
                            FS_IPC_READ_REQ,
                            &req,
                            sizeof(req),
                            257u,
                            0,
                            0,
                            rec_cb,
                            &r[0],
                            &rc) == 0 &&
              rc == WASMOS_INVAL,
          "a result past a stream channel's inline bytes needs a target");
}

/* A cancelled request ends once, with CANCELLED; the backend's later
 * completion is discarded and reaches no freed submission. */
static void test_a_cancelled_request_ends_once(void) {
    reset();
    (void)f_new();
    party_t* b = backend_new();
    fsmgr_link_t* link = link_up(b);
    b->hold = 1;
    rec_t r;
    memset(&r, 0, sizeof(r));
    int32_t rc = 0;
    fsmgr_sub_t* sub = submit(link, FSMGR_LINK_CONTROL, FS_IPC_STAT_REQ, 0, &r, &rc);
    pump();
    CHECK(sub && b->nheld == 1, "held");
    (void)fsmgr_link_cancel(sub);
    pump();
    CHECK(r.calls == 1 && r.status == WASMOS_ERR_CHAN_CANCELLED, "ended once, CANCELLED");
    b_complete(b, 0, 0);
    pump();
    CHECK(r.calls == 1, "the late completion is discarded");
    CHECK(fsmgr_link_inflight(link) == 0u && g_ev.idle >= 1, "idle again");
}

/* The backend's end ends every outstanding submission once, with PEER_GONE,
 * and the link goes down and is freed; a sighting of the endpoint afterwards
 * is a new backend. */
static void test_a_backend_end_ends_each_submission_once(void) {
    reset();
    (void)f_new();
    party_t* b = backend_new();
    fsmgr_link_t* link = link_up(b);
    b->hold = 1;
    rec_t r[3];
    memset(r, 0, sizeof(r));
    int32_t rc = 0;
    (void)submit(link, FSMGR_LINK_CONTROL, FS_IPC_STAT_REQ, 0, &r[0], &rc);
    (void)submit(link, FSMGR_LINK_IPC, FS_IPC_STAT_REQ, 0, &r[1], &rc);
    fsmgr_link_close_fd(link, 9);
    (void)submit(link, FSMGR_LINK_IPC, FS_IPC_STAT_REQ, 0, &r[2], &rc);
    pump();
    kill_party(b);
    pump();
    for (int i = 0; i < 3; ++i) {
        CHECK(r[i].calls == 1 && r[i].status == WASMOS_PEER_GONE, "ended once, PEER_GONE");
    }
    CHECK(fsmgr_link_find(&g_set, b->ep) == 0, "the link is down");
    CHECK(g_set.links == 0, "and freed once nothing refers to it");
}

/* Taking a link down (an unmount's end, a class REMOVE) ends every outstanding
 * submission once and closes its channels; a quiesce does not count as in
 * flight, so a link whose requests have ended reports IDLE with it
 * outstanding. */
static void test_taking_a_link_down_ends_each_submission_once(void) {
    reset();
    (void)f_new();
    party_t* b = backend_new();
    fsmgr_link_t* link = link_up(b);
    b->hold = 1;
    rec_t r, q;
    memset(&r, 0, sizeof(r));
    memset(&q, 0, sizeof(q));
    int32_t rc = 0;
    (void)submit(link, FSMGR_LINK_IPC, FS_IPC_STAT_REQ, 0, &r, &rc);
    const uint32_t reason = WASMOS_SHUTDOWN_REASON_UNMOUNT;
    CHECK(fsmgr_link_submit(link,
                            FSMGR_LINK_CONTROL,
                            WASMOS_IPC_SHUTDOWN_REQ,
                            &reason,
                            sizeof(reason),
                            0,
                            0,
                            FSMGR_SUB_QUIESCE,
                            rec_cb,
                            &q,
                            &rc) != 0,
          "quiesce");
    CHECK(fsmgr_link_inflight(link) == 1u, "the quiesce is not in flight");
    pump();
    int idle_before = g_ev.idle;
    CHECK(b->nheld == 2, "both held");
    b_complete(b, b->held_opcode[0] == FS_IPC_STAT_REQ ? 0 : 1, 0);
    pump();
    CHECK(r.calls == 1 && g_ev.idle == idle_before + 1, "idle once the request ended");
    fsmgr_link_down(link);
    pump();
    CHECK(q.calls == 1 && q.status == WASMOS_ERR_CHAN_CLOSED, "the quiesce ended once, CLOSED");
    CHECK(fsmgr_link_find(&g_set, b->ep) == 0, "the link is down");
    CHECK(g_set.links != 0, "kept while the backend holds a request on a closing channel");
    /* The backend answers what it still held (the library refuses the answer
     * on a closing channel and lets the request go); the close is then
     * acknowledged, and the late answer reaches no submission. */
    const int i = b->held_opcode[0] == WASMOS_IPC_SHUTDOWN_REQ ? 0 : 1;
    const uint32_t reply[4] = {0, 0, 0, 0};
    (void)wasmos_sys_chan_complete(&b->svc, b->held[i], 0, reply, 0, 0);
    pump();
    CHECK(q.calls == 1, "the late answer is discarded");
    CHECK(g_set.links == 0, "freed once its channels closed");
}

/* A link taken down while its control channel is still opening, and one
 * failed while its ipc and data channels are, closes each channel the backend
 * accepts afterwards: the link is freed once they close, and the backend keeps
 * no channel (no seat of its reserve) for it. */
static void test_a_channel_that_opens_after_the_link_ended_is_closed(void) {
    reset();
    (void)f_new();
    party_t* b = backend_new();
    b->open_defer = 1;
    int32_t rc = 0;
    fsmgr_link_t* link = fsmgr_link_sight(&g_set, b->ep, 7, &rc);
    pump();
    CHECK(link->state == FSMGR_LINK_OPENING, "control channel opening");
    fsmgr_link_down(link);
    b->open_defer = 0;
    wasmos_sys_chan_service_resume(&b->svc);
    pump();
    CHECK(b->opens == 1, "the backend accepted the control channel late");
    CHECK(b->svc.chan_count == 0u, "and the link closed it");
    CHECK(g_set.links == 0, "the down link is freed");

    party_t* b2 = backend_new();
    g_ev.open_rest_on_control_up = 0;
    link = fsmgr_link_sight(&g_set, b2->ep, 8, &rc);
    pump();
    CHECK(link->state == FSMGR_LINK_CONTROL_UP, "control up");
    b2->open_defer = 1;
    CHECK(fsmgr_link_open_rest(link) == 0, "ipc and data opening");
    pump();
    fsmgr_link_fail(link, WASMOS_ERR_FS_BACKEND_IPC);
    b2->open_defer = 0;
    wasmos_sys_chan_service_resume(&b2->svc);
    pump();
    CHECK(b2->opens == 3, "the backend accepted ipc and data late");
    CHECK(b2->svc.chan_count == 0u, "and the failed link closed every channel");
}

/* fs-manager's deadline on the process manager's requests (doc 33, "The
 * Process Manager", D-i) answers and marks the record BEFORE it cancels,
 * because the cancel ends a backlogged request and an admitted one without a
 * target range inside the call. The cancel says whether the backend ever saw
 * the request: a CLOSE taken out of the backlog never reached it, so its
 * descriptor is closed for nobody on the induced-CLOSE queue, and that CLOSE
 * goes out. */
static void test_a_cancel_says_whether_the_backend_saw_the_request(void) {
    reset();
    (void)f_new();
    party_t* b = backend_new();
    fsmgr_link_t* link = link_up(b);
    b->hold = 1;
    static rec_t held[63];
    static fsmgr_sub_t* subs[63];
    memset(held, 0, sizeof(held));
    int32_t rc = 0;
    for (int i = 0; i < 63; ++i) {
        subs[i] = submit(link, FSMGR_LINK_CONTROL, FS_IPC_STAT_REQ, 0, &held[i], &rc);
        CHECK(subs[i] && rc == 0, "a STAT on control");
    }
    pump();
    CHECK(b->nheld == 63, "the backend holds a full CQ of them");
    rec_t close_rec;
    memset(&close_rec, 0, sizeof(close_rec));
    fsmgr_sub_t* close_sub = submit(link, FSMGR_LINK_CONTROL, FS_IPC_CLOSE_REQ, 0, &close_rec, &rc);
    pump();
    CHECK(close_sub && rc == 0 && b->closes_seen == 0u, "the CLOSE waits in the backlog");
    CHECK(fsmgr_link_cancel(close_sub) == 1, "a backlogged request never reached the backend");
    CHECK(close_rec.calls == 1 && close_rec.status == WASMOS_ERR_CHAN_CANCELLED,
          "its callback ran inside the cancel");
    CHECK(fsmgr_link_cancel(subs[0]) == 0, "an admitted request reached the backend");
    CHECK(held[0].calls == 1 && held[0].status == WASMOS_ERR_CHAN_CANCELLED,
          "an admitted request without a target range ends inside the cancel too");
    fsmgr_link_close_fd(link, 9);
    b_complete(b, 0, 0);
    pump();
    CHECK(held[0].calls == 1, "the late completion is discarded");
    CHECK(b->closes_seen == 1u, "the discard CLOSE went out once a slot freed");
    for (int i = 1; i < b->nheld; ++i) {
        b_complete(b, i, 0);
    }
    pump();
    CHECK(fsmgr_link_inflight(link) == 0u, "nothing in flight");
}

/* An admitted request with a target range ends at the backend's late
 * completion, not inside the cancel: the backend may still write the range
 * until then. */
static void test_a_cancelled_range_ends_at_its_late_completion(void) {
    reset();
    (void)f_new();
    party_t* b = backend_new();
    party_t* a = party_new();
    fsmgr_link_t* link = link_up(b);
    b->hold = 1;
    uint32_t grant = 0;
    uint32_t buf = app_buffer(a, 8192, WASMOS_SYS_CHAN_WRITE, &grant);
    wasmos_sys_chan_target_t t = target_of(a, buf, grant, 0, 4096);
    rec_t r;
    memset(&r, 0, sizeof(r));
    int32_t rc = 0;
    fsmgr_sub_t* sub = submit(link, FSMGR_LINK_CONTROL, FS_IPC_READ_REQ, &t, &r, &rc);
    pump();
    CHECK(sub && b->nheld == 1, "held");
    CHECK(fsmgr_link_cancel(sub) == 0, "the backend saw it");
    pump();
    CHECK(r.calls == 0, "kept while the backend may write the range");
    b_complete(b, 0, 0);
    pump();
    CHECK(r.calls == 1 && r.status == WASMOS_ERR_CHAN_CANCELLED, "ended once, at the late answer");
}

/* A WRITE whose data is larger than an SQ record holds names the client's
 * buffer as an INPUT target (rights READ; doc 33, "Request payloads"): the
 * backend takes the request, holds F's READ reborrow of the client's grant to
 * read the data, and the reborrow is undone before the answer's callback. */
static void test_a_write_names_its_data_as_an_input_target(void) {
    reset();
    (void)f_new();
    party_t* b = backend_new();
    party_t* a = party_new();
    fsmgr_link_t* link = link_up(b);
    b->hold = 1;
    uint32_t grant = 0;
    uint32_t buf = app_buffer(a, 16384, WASMOS_SYS_CHAN_READ | WASMOS_SYS_CHAN_WRITE, &grant);
    wasmos_sys_chan_target_t t = target_of(a, buf, grant, 0, 9000);
    t.rights = WASMOS_SYS_CHAN_READ;
    wasmos_fs_write_req_t req = {3, 9000, buf, 0};
    rec_t r;
    memset(&r, 0, sizeof(r));
    r.probe_upstream = grant;
    int32_t rc = 0;
    fsmgr_sub_t* sub = fsmgr_link_submit(
        link, FSMGR_LINK_IPC, FS_IPC_WRITE_REQ, &req, sizeof(req), 0, &t, 0, rec_cb, &r, &rc);
    pump();
    CHECK(sub && rc == 0, "submitted");
    CHECK(r.calls == 0 && b->nheld == 1, "the backend took the WRITE (not refused NOT_LENT)");
    CHECK(k_lent_borrow(&b->kp, buf, g_f->kp.ctx, WASMOS_SYS_CHAN_READ) > 0,
          "the backend reads the data through F's READ reborrow");
    const uint32_t reply[4] = {9000, 0, 0, 0};
    CHECK(wasmos_sys_chan_complete(&b->svc, b->held[0], 0, reply, 0, 0) == 0, "answer");
    pump();
    CHECK(r.calls == 1 && r.status == 0 && r.reply[0] == 9000u, "written");
    CHECK(r.probe_reborrows == 0, "reborrow undone before the callback");
}

int main(void) {
    test_channel_choice_and_process_manager();
    test_a_backend_seen_twice_is_opened_once();
    test_a_refused_open_fails_the_link();
    test_a_slow_open_is_logged_once_and_waits();
    test_induced_closes_are_capped_and_all_go();
    test_requests_on_one_buffer_share_one_reborrow();
    test_an_inline_target_makes_no_reborrow();
    test_a_write_names_its_data_as_an_input_target();
    test_an_overlapping_target_is_refused();
    test_the_stream_pool_grows_and_shrinks();
    test_a_stream_read_without_a_target_is_inline();
    test_a_cancelled_request_ends_once();
    test_a_backend_end_ends_each_submission_once();
    test_taking_a_link_down_ends_each_submission_once();
    test_a_channel_that_opens_after_the_link_ended_is_closed();
    test_a_cancel_says_whether_the_backend_saw_the_request();
    test_a_cancelled_range_ends_at_its_late_completion();
    printf("test_fs_manager_link: %d checks, %d failures\n", g_checks, g_failures);
    return g_failures ? 1 : 0;
}
