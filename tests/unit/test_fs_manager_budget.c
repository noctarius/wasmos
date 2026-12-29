/* test_fs_manager_budget.c — the linear memory fs-manager spends on its
 * clients' channel windows (fs_manager_budget.h): the window cost formula of
 * doc 33 "Memory budget", an open past FSMGR_CHAN_WINDOW_BYTES refused
 * WASMOS_NOMEM, an unmapped channel's share given back, and -- run as a
 * channel service's on_open and on_unmap over the simulated kernel of
 * chan_sim.c -- an open the library fails after on_open accepted (a mapping
 * that cannot be placed) giving its share back too, and a closed channel whose
 * acknowledgement waits for a held request keeping its share until its
 * windows are unmapped.
 *
 * Linked with src/services/fs_manager/fs_manager_budget.c, the channel library
 * (src/libsys/common/chan.c) and tests/unit/chan_sim.c.
 */
#include <stdint.h>
#include <stdio.h>
#include <string.h>

#include "chan_sim.h"
#include "fs_manager_budget.h"
#include "wasmos_constants.h"
#include "wasmos_status.h"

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

static wasmos_sys_chan_svc_chan_t chan_of(uint32_t sq, uint32_t cq, uint32_t inl) {
    wasmos_sys_chan_svc_chan_t c;
    memset(&c, 0, sizeof(c));
    c.sq_bytes = sq;
    c.cq_entries = cq;
    c.inline_bytes = inl;
    return c;
}

/* Whole pages of 64 + sq_bytes and of 64 + cq_entries * (32 + inline): 20 KiB
 * at libc's params, 40 KiB at fs-manager's limits. */
static void test_window_cost(void) {
    CHECK(fsmgr_budget_window_cost(4096, 32, 256) == 20u * 1024u, "libc's channel costs 20 KiB");
    CHECK(fsmgr_budget_window_cost(FSMGR_CHAN_LIMIT_SQ_BYTES,
                                   FSMGR_CHAN_LIMIT_CQ_ENTRIES,
                                   FSMGR_CHAN_LIMIT_INLINE_BYTES) == 40u * 1024u,
          "the largest channel costs 40 KiB");
    CHECK(fsmgr_budget_window_cost(64, 2, 0) == 2u * FSMGR_CHAN_WINDOW_PAGE,
          "a tiny channel still takes a page per window");
}

/* 614 of the largest channels fit 24 MiB; the 615th is refused until one is
 * unmapped. */
static void test_open_past_budget_refused(void) {
    fsmgr_budget_t b = {0};
    const wasmos_sys_chan_svc_chan_t big = chan_of(
        FSMGR_CHAN_LIMIT_SQ_BYTES, FSMGR_CHAN_LIMIT_CQ_ENTRIES, FSMGR_CHAN_LIMIT_INLINE_BYTES);
    int accepted = 0;
    while (fsmgr_budget_on_open(&b, &big) == 0) {
        accepted++;
    }
    CHECK(accepted == 614, "614 channels of 40 KiB fit the budget");
    CHECK(fsmgr_budget_on_open(&b, &big) == WASMOS_NOMEM, "the next open is NOMEM");
    const uint64_t used = b.used;
    CHECK(used <= FSMGR_CHAN_WINDOW_BYTES, "the budget is never passed");
    fsmgr_budget_on_unmap(&b, &big);
    CHECK(b.used == used - 40u * 1024u, "an unmap gives its share back");
    CHECK(fsmgr_budget_on_open(&b, &big) == 0, "and the next open fits");
    const wasmos_sys_chan_svc_chan_t small = chan_of(64, 2, 0);
    fsmgr_budget_t room = {FSMGR_CHAN_WINDOW_BYTES - 2u * FSMGR_CHAN_WINDOW_PAGE};
    CHECK(fsmgr_budget_on_open(&room, &small) == 0, "an open that exactly fills it fits");
    CHECK(room.used == FSMGR_CHAN_WINDOW_BYTES, "to the byte");
}

/* --- the budget as a channel service's on_open and on_unmap --- */

typedef struct {
    kparty_t kp;
    uint32_t ep;
    wasmos_sys_chan_client_t cl;
    wasmos_sys_chan_service_t svc;
    int is_service;
} party_t;

static fsmgr_budget_t g_budget;
static int g_drops;
static int g_hold; /* svc_on_request keeps the next request's reference */
static wasmos_sys_chan_req_ref_t g_held;

static int32_t svc_on_open(wasmos_sys_chan_service_t* svc, wasmos_sys_chan_svc_chan_t* chan,
                           uint32_t context, void* user) {
    (void)svc;
    (void)context;
    (void)user;
    return fsmgr_budget_on_open(&g_budget, chan);
}

static int32_t svc_on_request(wasmos_sys_chan_service_t* svc, const wasmos_sys_chan_req_t* req,
                              void* user) {
    (void)user;
    if (g_hold) {
        g_hold = 0;
        g_held = req->ref;
        return 0;
    }
    (void)wasmos_sys_chan_complete(svc, req->ref, 0, 0, 0, 0);
    return 0;
}

static void svc_on_drop(wasmos_sys_chan_service_t* svc, wasmos_sys_chan_svc_chan_t* chan,
                        uint32_t context, void* user) {
    (void)svc;
    (void)context;
    (void)user;
    (void)chan;
    g_drops++;
}

static void svc_on_unmap(wasmos_sys_chan_service_t* svc, wasmos_sys_chan_svc_chan_t* chan,
                         uint32_t context, void* user) {
    (void)svc;
    (void)context;
    (void)user;
    fsmgr_budget_on_unmap(&g_budget, chan);
}

static const wasmos_sys_chan_service_ops_t g_ops = {
    svc_on_open, svc_on_request, svc_on_drop, svc_on_unmap};

static party_t g_client;
static party_t g_service;

static void party_turn(party_t* p) {
    sep_t* e = sim_ep(&g_sim, p->ep);
    while (e && e->n) {
        wasmos_sys_chan_msg_t m = e->inbox[e->head];
        e->head = (e->head + 1) % SIM_INBOX;
        e->n--;
        if (p->is_service) {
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
        party_turn(&g_client);
        party_turn(&g_service);
    }
}

typedef struct {
    int calls;
    int32_t status;
} st_t;

typedef struct {
    int calls;
    int32_t status;
} rec_t;

static void rec_cb(void* user, wasmos_sys_chan_op_t* op) {
    rec_t* r = user;
    r->calls++;
    r->status = op->status;
}

static void st_cb(void* user, int32_t status) {
    st_t* s = user;
    s->calls++;
    s->status = status;
}

static void setup(void) {
    sim_clear();
    memset(&g_client, 0, sizeof(g_client));
    memset(&g_service, 0, sizeof(g_service));
    memset(&g_budget, 0, sizeof(g_budget));
    g_drops = 0;
    g_hold = 0;
    g_client.kp.s = &g_sim;
    g_client.kp.ctx = 1;
    g_client.ep = sim_ep_create(&g_sim, 1, 0);
    g_service.kp.s = &g_sim;
    g_service.kp.ctx = 2;
    g_service.ep = sim_ep_create(&g_sim, 2, 0);
    g_service.is_service = 1;
    wasmos_sys_chan_limits_t l;
    memset(&l, 0, sizeof(l));
    l.protocol = CHAN_PROTOCOL_FS;
    l.sq_bytes = FSMGR_CHAN_LIMIT_SQ_BYTES;
    l.cq_entries = FSMGR_CHAN_LIMIT_CQ_ENTRIES;
    l.inline_bytes = FSMGR_CHAN_LIMIT_INLINE_BYTES;
    l.max_request = FSMGR_CHAN_LIMIT_MAX_REQUEST;
    l.result_bytes = FSMGR_CHAN_LIMIT_RESULT_BYTES;
    l.channels = FSMGR_CHAN_LIMIT_CHANNELS;
    CHECK(wasmos_sys_chan_client_init_ops(&g_client.cl, &g_kops, &g_client.kp, g_client.ep) == 0,
          "client init");
    CHECK(wasmos_sys_chan_service_init_ops(&g_service.svc, &g_kops, &g_service.kp, &l, &g_ops, 0) ==
              0,
          "service init");
}

/* Open `chan` and pump both sides until the open ends. With
 * fail_service_grant the service's doorbell grant to the client fails: the
 * flag is raised after the client's own grant, made inside open_cb. */
static int32_t open_one_failing(wasmos_sys_chan_t* chan, int fail_service_grant) {
    wasmos_sys_chan_params_t p;
    st_t st = {0, 1};
    memset(&p, 0, sizeof(p));
    p.sq_bytes = 4096;
    p.cq_entries = 32;
    p.inline_bytes = 256;
    if (wasmos_sys_chan_open_cb(
            &g_client.cl, chan, g_service.ep, CHAN_PROTOCOL_FS, &p, 0, st_cb, &st) != 0) {
        return WASMOS_INVAL;
    }
    g_sim.fail_grant_full = fail_service_grant;
    pump();
    return st.calls == 1 ? st.status : WASMOS_ERR_CHAN_PENDING;
}

static int32_t open_one(wasmos_sys_chan_t* chan) {
    return open_one_failing(chan, 0);
}

/* A client's open past the budget is answered NOMEM with nothing mapped; one
 * whose window cannot be placed, or whose doorbell grant fails, after on_open
 * accepted is answered NOMEM too and gives its share back through on_unmap;
 * a close gives back the rest. */
static void test_budget_as_service_callbacks(void) {
    static wasmos_sys_chan_t a;
    static wasmos_sys_chan_t refused;
    static wasmos_sys_chan_t unplaced;
    setup();
    CHECK(open_one(&a) == 0, "an open within the budget is accepted");
    CHECK(g_budget.used == 20u * 1024u, "it costs its windows");

    g_budget.used = FSMGR_CHAN_WINDOW_BYTES - 4096u;
    CHECK(open_one(&refused) == WASMOS_NOMEM, "an open past the budget is NOMEM");
    CHECK(g_drops == 0, "a refused open never ran on_drop");
    CHECK(g_budget.used == FSMGR_CHAN_WINDOW_BYTES - 4096u, "and took nothing");

    g_budget.used = 20u * 1024u;
    g_sim.fail_map = 1;
    CHECK(open_one(&unplaced) == WASMOS_NOMEM, "a window that cannot be placed is NOMEM");
    CHECK(g_drops == 1, "the failed open is reported dropped");
    CHECK(g_budget.used == 20u * 1024u, "its share is given back");

    static wasmos_sys_chan_t ungranted;
    CHECK(open_one_failing(&ungranted, 1) == WASMOS_NOMEM,
          "a doorbell grant past its quota is NOMEM");
    CHECK(g_drops == 2, "the ungranted open is reported dropped");
    CHECK(g_budget.used == 20u * 1024u, "and its share is given back");

    st_t closed = {0, 1};
    CHECK(wasmos_sys_chan_close_cb(&a, 0, st_cb, &closed) == 0, "close");
    pump();
    CHECK(closed.calls == 1 && closed.status == 0, "the close is acknowledged");
    CHECK(g_drops == 3, "a close drops the channel");
    CHECK(g_budget.used == 0u, "and gives the rest back");
}

/* A closed channel whose acknowledgement waits for a request the service
 * still holds (a sysfs stream READ) keeps its windows mapped, and keeps its
 * share of the budget until they are unmapped. */
static void test_a_closing_channel_keeps_its_share_until_unmapped(void) {
    static wasmos_sys_chan_t a;
    setup();
    CHECK(open_one(&a) == 0, "open");
    g_hold = 1;
    rec_t held;
    memset(&held, 0, sizeof(held));
    CHECK(wasmos_sys_chan_submit_cb(&a, 0, 1, "r", 1, 8, 0, 0, rec_cb, &held) == 0, "submit");
    pump();
    CHECK(g_hold == 0, "the service holds the request");
    st_t closed = {0, 1};
    CHECK(wasmos_sys_chan_close_cb(&a, 0, st_cb, &closed) == 0, "close");
    pump();
    CHECK(g_drops == 1 && closed.calls == 0, "dropped, acknowledgement held");
    CHECK(g_budget.used == 20u * 1024u, "its windows stay mapped and keep their share");
    (void)wasmos_sys_chan_complete(&g_service.svc, g_held, 0, 0, 0, 0);
    pump();
    CHECK(closed.calls == 1 && closed.status == 0, "acknowledged once the request completed");
    CHECK(g_budget.used == 0u, "the share is given back when the windows are unmapped");
}

int main(void) {
    test_window_cost();
    test_open_past_budget_refused();
    test_budget_as_service_callbacks();
    test_a_closing_channel_keeps_its_share_until_unmapped();
    printf("test_fs_manager_budget: %d checks, %d failures\n", g_checks, g_failures);
    return g_failures ? 1 : 0;
}
