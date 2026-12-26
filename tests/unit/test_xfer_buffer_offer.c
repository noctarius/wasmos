/* test_xfer_buffer_offer.c — host tests for the borrow offer glue
 * (src/kernel/xfer_buffer/xfer_buffer_offer.c) against the REAL kernel IPC
 * layer and the REAL transfer-buffer registry.
 *
 * xfer_buffer_borrow_offer is the one function the borrow host call, the
 * native hook and the ring-3 system call reach for BUFFER_BORROW_OFFER
 * (docs/architecture/33-completion-ports.md, "Opening a channel"), so its
 * contract is tested here once: what it creates, what a refusal leaves, and
 * how its notices are bounded. The scheduler stubs below are what ipc.c,
 * poll.c and sched_event.c reach; no case blocks, so they only have to exist.
 * Both the endpoint table and the registry are process-wide singletons that no
 * case resets, so each case works under fresh contexts and releases them. */

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "test_shuffle.h"

#include "ipc.h"
#include "sched.h"
#include "sched_event.h"
#include "thread.h"
#include "xfer_buffer.h"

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

/* ------------------------------------------------------------------ stubs */

/* One thread, tid 1, which never blocks: every IPC call of the suite is a
 * non-blocking one. */
static thread_t g_thread = {.tid = 1u};

uint64_t timer_ticks(void) {
    return 0;
}

uint64_t timer_ms_to_ticks(uint32_t ms) {
    return (uint64_t)ms;
}

thread_t* thread_table_at(uint32_t index) {
    return index == 0u ? &g_thread : 0;
}

thread_t* thread_get(uint32_t tid) {
    return tid == g_thread.tid ? &g_thread : 0;
}

uint32_t thread_current_tid(void) {
    return g_thread.tid;
}

void thread_set_state(uint32_t tid, thread_state_t state, thread_block_reason_t reason) {
    (void)tid;
    (void)state;
    (void)reason;
}

void sched_wake_thread(thread_t* t) {
    (void)t;
}

void process_yield(process_run_result_t result) {
    (void)result;
}

/* --------------------------------------------------------------- fixtures */

static uint32_t g_next_ctx = 300u;

/* A lender that owns a message endpoint and a TRANSFER object, and a grantee
 * that owns a message endpoint. */
typedef struct {
    uint32_t lender_ctx, grantee_ctx;
    uint32_t lender_ep, grantee_ep;
    xfer_buffer_owner_t buffer;
} offer_fixture_t;

static void fixture_open(offer_fixture_t* f) {
    memset(f, 0, sizeof(*f));
    f->lender_ctx = g_next_ctx++;
    f->grantee_ctx = g_next_ctx++;
    CHECK(ipc_endpoint_create(f->lender_ctx, &f->lender_ep) == IPC_OK, "the lender exists");
    CHECK(ipc_endpoint_create(f->grantee_ctx, &f->grantee_ep) == IPC_OK, "the grantee exists");
    CHECK(xfer_buffer_acquire(BUFFER_KIND_TRANSFER, f->lender_ctx, 4096u, &f->buffer) ==
              WASMOS_ERR_NONE,
          "the lender owns an object");
}

static void fixture_close(offer_fixture_t* f) {
    (void)xfer_buffer_release_owned(&f->buffer);
    ipc_endpoints_release_owner(f->lender_ctx);
    ipc_endpoints_release_owner(f->grantee_ctx);
}

/* The borrow through which the lender lent the grantee its object, or 0. */
static uint32_t lent_borrow(const offer_fixture_t* f) {
    uint32_t borrow_id = 0;
    if (xfer_buffer_check_lent(f->buffer.buffer.buffer_id,
                               f->grantee_ctx,
                               f->lender_ctx,
                               BUFFER_BORROW_READ,
                               &borrow_id) != WASMOS_ERR_NONE) {
        return 0;
    }
    return borrow_id;
}

static int unborrow(uint32_t borrow_id) {
    xfer_buffer_borrow_t b;
    memset(&b, 0, sizeof(b));
    b.borrow_id = borrow_id;
    return xfer_buffer_unborrow(&b);
}

/* ------------------------------------------------------------------ cases */

/* An offer lends the object and tells the grantee endpoint: the notice names
 * the buffer, the grantee's borrow, the lender's context and the rights, which
 * the grantee checks against the registry before it trusts them. */
static void test_an_offer_lends_and_notifies(void) {
    offer_fixture_t f;
    uint32_t borrow_id = 0;
    ipc_message_t m;

    fixture_open(&f);
    CHECK(xfer_buffer_borrow_offer(f.lender_ctx,
                                   f.grantee_ep,
                                   f.buffer.buffer.buffer_id,
                                   BUFFER_BORROW_READ | BUFFER_BORROW_WRITE | BUFFER_BORROW_OFFER,
                                   &borrow_id) == WASMOS_ERR_NONE,
          "the offer is made");
    CHECK(borrow_id != 0u, "with a borrow id");
    CHECK(ipc_recv(f.grantee_ep, &m) == IPC_OK && m.type == WASMOS_IPC_BORROW_OFFER,
          "the grantee receives the notice");
    CHECK(m.arg0 == f.buffer.buffer.buffer_id && m.arg1 == borrow_id, "the buffer and borrow");
    CHECK(m.arg2 == f.lender_ctx, "the lender's context");
    CHECK(m.arg3 == (BUFFER_BORROW_READ | BUFFER_BORROW_WRITE), "the rights, without OFFER");
    CHECK(lent_borrow(&f) == borrow_id, "the registry confirms the borrow");
    CHECK(ipc_test_offers_in_flight(f.grantee_ep, f.lender_ctx) == 0u, "nothing counts");
    uint32_t size = 0;
    CHECK(xfer_buffer_borrow_size(borrow_id, f.grantee_ctx, &size) == WASMOS_ERR_NONE &&
              size == f.buffer.buffer.size_bytes,
          "the grantee reads its size before mapping");
    fixture_close(&f);
}

/* A refused offer creates nothing: no borrow, no notice and no count. */
static void test_a_refused_offer_creates_nothing(void) {
    offer_fixture_t f;
    uint32_t note = 0, borrow_id = 7u;
    const uint32_t rw = BUFFER_BORROW_READ | BUFFER_BORROW_WRITE | BUFFER_BORROW_OFFER;
    ipc_message_t m;

    fixture_open(&f);
    CHECK(ipc_notification_create(f.grantee_ctx, &note) == IPC_OK, "a notification endpoint");
    CHECK(xfer_buffer_borrow_offer(f.lender_ctx, note, f.buffer.buffer.buffer_id, rw, &borrow_id) ==
              WASMOS_ERR_XFER_BUFFER_OFFER_TARGET,
          "a notification target is OFFER_TARGET");
    CHECK(borrow_id == 0u, "with no borrow id");
    CHECK(xfer_buffer_borrow_offer(
              f.lender_ctx, 0x7FFFFF00u, f.buffer.buffer.buffer_id, rw, &borrow_id) ==
              WASMOS_ERR_XFER_BUFFER_OFFER_TARGET,
          "a gone target is OFFER_TARGET");
    CHECK(xfer_buffer_borrow_offer(f.lender_ctx,
                                   f.grantee_ep,
                                   f.buffer.buffer.buffer_id,
                                   BUFFER_BORROW_OFFER,
                                   &borrow_id) == WASMOS_ERR_XFER_BUFFER_INVALID_FLAGS,
          "an offer of no right is INVALID_FLAGS");
    CHECK(xfer_buffer_borrow_offer(f.lender_ctx,
                                   f.grantee_ep,
                                   f.buffer.buffer.buffer_id,
                                   BUFFER_BORROW_READ | 0x8u,
                                   &borrow_id) == WASMOS_ERR_XFER_BUFFER_INVALID_FLAGS,
          "an unknown bit is INVALID_FLAGS");
    CHECK(xfer_buffer_borrow_offer(0u, f.grantee_ep, f.buffer.buffer.buffer_id, rw, &borrow_id) ==
              WASMOS_ERR_XFER_BUFFER_INVALID_CONTEXT,
          "no lender is INVALID_CONTEXT");
    CHECK(xfer_buffer_borrow_offer(f.lender_ctx, f.grantee_ep, f.buffer.buffer.buffer_id, rw, 0) ==
              WASMOS_ERR_XFER_BUFFER_NULL_ARG,
          "a NULL out param is NULL_ARG");
    CHECK(xfer_buffer_borrow_offer(
              f.grantee_ctx, f.lender_ep, f.buffer.buffer.buffer_id, rw, &borrow_id) ==
              WASMOS_ERR_XFER_BUFFER_NOT_OWNER,
          "an object the caller does not own is the registry's refusal");
    CHECK(ipc_test_offers_in_flight(f.lender_ep, f.grantee_ctx) == 0u,
          "a failed borrow gives its offer's place back");
    CHECK(lent_borrow(&f) == 0u, "no refusal lent the object");
    CHECK(ipc_recv(f.grantee_ep, &m) == IPC_EMPTY && ipc_recv(f.lender_ep, &m) == IPC_EMPTY,
          "and no notice was posted");
    fixture_close(&f);
}

/* A lender that offers and unborrows in a loop against a grantee that does not
 * read cannot queue notices without bound: once the queue and its spare slot
 * are full, 32 wait and the next is WASMOS_FULL although every borrow already
 * ended. Each notice the grantee then reads names a borrow that is gone, which
 * its registry check reveals. */
static void test_an_unborrow_loop_stays_within_the_bound(void) {
    offer_fixture_t f;
    const uint32_t rw = BUFFER_BORROW_READ | BUFFER_BORROW_OFFER;
    uint32_t borrow_id = 0, admitted = 0, delivered = 0, stale = 0;
    int rc = WASMOS_ERR_NONE;
    ipc_message_t m;

    fixture_open(&f);
    for (uint32_t i = 0; i < IPC_QUEUE_DEPTH; ++i) {
        m.type = 7u;
        m.source = IPC_ENDPOINT_NONE;
        (void)ipc_send(f.grantee_ep, &m);
    }
    for (uint32_t i = 0; i < 2u * IPC_OFFERS_OWED_MAX; ++i) {
        rc = xfer_buffer_borrow_offer(
            f.lender_ctx, f.grantee_ep, f.buffer.buffer.buffer_id, rw, &borrow_id);
        if (rc != WASMOS_ERR_NONE) {
            break;
        }
        admitted++;
        CHECK(unborrow(borrow_id) == WASMOS_ERR_NONE, "the lender takes the borrow back");
    }
    CHECK(rc == WASMOS_FULL, "the loop is stopped by WASMOS_FULL");
    CHECK(admitted == IPC_OFFERS_OWED_MAX + 1u,
          "after one notice in the spare slot and 32 pending");
    CHECK(ipc_test_offers_in_flight(f.grantee_ep, f.lender_ctx) == IPC_OFFERS_OWED_MAX,
          "the count stands at the bound");
    while (ipc_recv(f.grantee_ep, &m) == IPC_OK) {
        if (m.type != WASMOS_IPC_BORROW_OFFER) {
            continue;
        }
        delivered++;
        uint32_t live = 0;
        stale += xfer_buffer_check_lent(m.arg0, f.grantee_ctx, m.arg2, BUFFER_BORROW_READ, &live) !=
                 WASMOS_ERR_NONE;
    }
    CHECK(delivered == admitted, "every admitted notice arrives");
    CHECK(stale == delivered, "each names a borrow that has ended");
    CHECK(ipc_test_offer_lenders(f.grantee_ep) == 0u, "and every place is given back");
    CHECK(xfer_buffer_borrow_offer(
              f.lender_ctx, f.grantee_ep, f.buffer.buffer.buffer_id, rw, &borrow_id) ==
              WASMOS_ERR_NONE,
          "so the lender may offer again");
    fixture_close(&f);
}

/* A lender whose endpoints are gone is ending: its watch could never be
 * delivered, so the offer is refused as WASMOS_NOENT before anything exists. */
static void test_an_ending_lender_cannot_offer(void) {
    offer_fixture_t f;
    uint32_t borrow_id = 7u;
    ipc_message_t m;

    fixture_open(&f);
    ipc_endpoints_release_owner(f.lender_ctx);
    CHECK(xfer_buffer_borrow_offer(f.lender_ctx,
                                   f.grantee_ep,
                                   f.buffer.buffer.buffer_id,
                                   BUFFER_BORROW_READ | BUFFER_BORROW_OFFER,
                                   &borrow_id) == WASMOS_NOENT,
          "an offer from a lender with no endpoint is WASMOS_NOENT");
    CHECK(borrow_id == 0u && lent_borrow(&f) == 0u, "and lends nothing");
    CHECK(ipc_recv(f.grantee_ep, &m) == IPC_EMPTY, "nor notifies");
    fixture_close(&f);
}

/* The grantee hears of the lender's end once, after its offers. */
static void test_the_grantee_hears_the_lenders_end_once(void) {
    offer_fixture_t f;
    uint32_t borrow_id = 0, offers = 0, hangups = 0;
    ipc_message_t m;

    fixture_open(&f);
    for (int i = 0; i < 3; ++i) {
        CHECK(xfer_buffer_borrow_offer(f.lender_ctx,
                                       f.grantee_ep,
                                       f.buffer.buffer.buffer_id,
                                       BUFFER_BORROW_READ | BUFFER_BORROW_OFFER,
                                       &borrow_id) == WASMOS_ERR_NONE,
              "an offer is made");
        /* One borrow per (object, borrower) at a time: the next offer of the
         * same object needs this one back. */
        CHECK(unborrow(borrow_id) == WASMOS_ERR_NONE, "and taken back");
    }
    ipc_endpoints_release_owner(f.lender_ctx);
    while (ipc_recv(f.grantee_ep, &m) == IPC_OK) {
        if (m.type == WASMOS_IPC_BORROW_OFFER) {
            CHECK(hangups == 0u, "no offer comes after the hangup");
            offers++;
        } else if (m.type == WASMOS_IPC_HANGUP) {
            CHECK(m.arg1 == f.lender_ctx, "the hangup names the lender");
            hangups++;
        }
    }
    CHECK(offers == 3u && hangups == 1u, "three offers, then one hangup");
    fixture_close(&f);
}

/* -------------------------------------------------------------------- main */

int main(void) {
    struct {
        const char* name;
        void (*fn)(void);
    } tests[] = {
        {"XO1 an offer lends and notifies", test_an_offer_lends_and_notifies},
        {"XO2 a refused offer creates nothing", test_a_refused_offer_creates_nothing},
        {"XO3 an unborrow loop stays within the bound",
         test_an_unborrow_loop_stays_within_the_bound},
        {"XO4 an ending lender cannot offer", test_an_ending_lender_cannot_offer},
        {"XO5 the grantee hears the lender's end once",
         test_the_grantee_hears_the_lenders_end_once},
    };

    ipc_init();
    const int test_count = (int)(sizeof(tests) / sizeof(tests[0]));
    int order[WASMOS_TEST_MAX_CASES];
    const uint64_t seed = wasmos_test_shuffle(order, test_count);
    for (int i = 0; i < test_count; ++i) {
        int before = g_failures;
        printf("  ... %s\n", tests[order[i]].name);
        wasmos_test_case_begin(tests[order[i]].name);
        tests[order[i]].fn();
        wasmos_test_case_end();
        if (g_failures != before) {
            printf("[fail] %s\n", tests[order[i]].name);
        }
    }
    printf("test_xfer_buffer_offer: %d checks, %d failures\n", g_checks, g_failures);
    if (g_failures != 0) {
        wasmos_test_report_seed(seed);
    }
    return g_failures == 0 ? 0 : 1;
}
