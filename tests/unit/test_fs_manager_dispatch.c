/* test_fs_manager_dispatch.c — when fs-manager takes a record off a channel
 * client's SQ (fs_manager_dispatch.h): FSMGR_CLIENT_INFLIGHT counted requests
 * per context, one ordered request per descriptor, CLOSE and stream READs
 * past both, a resume owed only by a context that deferred, a resume owed
 * after a failed record allocation, and state per context only while it has
 * something in flight.
 *
 * src/services/fs_manager/fs_manager_dispatch.c is the only source linked in.
 * fsmgr_dispatch_mem_alloc is supplied here over malloc and can be told to
 * fail.
 */
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>

#include "fs_manager_dispatch.h"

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

static int g_fail_alloc;
static int g_live;

void* fsmgr_dispatch_mem_alloc(uint32_t size) {
    if (g_fail_alloc) {
        return 0;
    }
    g_live++;
    return malloc(size);
}

void fsmgr_dispatch_mem_free(void* p) {
    g_live--;
    free(p);
}

static const fsmgr_dispatch_req_t k_counted = {0, 0, -1};
static const fsmgr_dispatch_req_t k_close = {1, 0, -1};

static fsmgr_dispatch_req_t ordered(int32_t fd) {
    fsmgr_dispatch_req_t r = {0, 1, fd};
    return r;
}

/* The ninth counted request of a context waits; an end lets it in and owes
 * the resume that rescans it. */
static void test_counted_cap(void) {
    fsmgr_dispatch_t d;
    fsmgr_dispatch_init(&d);
    for (uint32_t i = 0; i < FSMGR_CLIENT_INFLIGHT; ++i) {
        CHECK(fsmgr_dispatch_take(&d, 7, &k_counted) == FSMGR_DISPATCH_TAKE, "under the cap");
    }
    CHECK(fsmgr_dispatch_inflight(&d, 7) == FSMGR_CLIENT_INFLIGHT, "eight in flight");
    CHECK(fsmgr_dispatch_take(&d, 7, &k_counted) == FSMGR_DISPATCH_DEFER, "the ninth defers");
    CHECK(fsmgr_dispatch_take(&d, 8, &k_counted) == FSMGR_DISPATCH_TAKE,
          "another context is not held back");
    CHECK(fsmgr_dispatch_end(&d, 7, &k_counted) == 1, "an end of a deferred context owes a resume");
    CHECK(fsmgr_dispatch_take(&d, 7, &k_counted) == FSMGR_DISPATCH_TAKE, "then it is taken");
    CHECK(fsmgr_dispatch_end(&d, 7, &k_counted) == 0, "no resume owed without a new deferral");
    for (uint32_t i = 0; i < FSMGR_CLIENT_INFLIGHT - 1u; ++i) {
        (void)fsmgr_dispatch_end(&d, 7, &k_counted);
    }
    (void)fsmgr_dispatch_end(&d, 8, &k_counted);
    CHECK(g_live == 0, "contexts with nothing in flight hold no state");
}

/* One ordered request per descriptor; other descriptors and unordered
 * requests pass it. */
static void test_ordered_per_descriptor(void) {
    fsmgr_dispatch_t d;
    fsmgr_dispatch_init(&d);
    fsmgr_dispatch_req_t fd3 = ordered(3);
    fsmgr_dispatch_req_t fd4 = ordered(4);
    CHECK(fsmgr_dispatch_take(&d, 7, &fd3) == FSMGR_DISPATCH_TAKE, "the first on fd 3");
    CHECK(fsmgr_dispatch_take(&d, 7, &fd3) == FSMGR_DISPATCH_DEFER, "a second on fd 3 waits");
    CHECK(fsmgr_dispatch_take(&d, 7, &fd4) == FSMGR_DISPATCH_TAKE, "fd 4 is not held back");
    CHECK(fsmgr_dispatch_take(&d, 7, &k_counted) == FSMGR_DISPATCH_TAKE,
          "an unordered request is not held back");
    CHECK(fsmgr_dispatch_end(&d, 7, &fd3) == 1, "fd 3's end owes the resume");
    CHECK(fsmgr_dispatch_take(&d, 7, &fd3) == FSMGR_DISPATCH_TAKE, "fd 3's next is taken");
    (void)fsmgr_dispatch_end(&d, 7, &fd3);
    (void)fsmgr_dispatch_end(&d, 7, &fd4);
    (void)fsmgr_dispatch_end(&d, 7, &k_counted);
    CHECK(g_live == 0, "nothing left");
}

/* CLOSE and stream READs are taken past the cap and the descriptor's order,
 * and touch neither. */
static void test_exempt_always_taken(void) {
    fsmgr_dispatch_t d;
    fsmgr_dispatch_init(&d);
    fsmgr_dispatch_req_t fd3 = ordered(3);
    for (uint32_t i = 0; i < FSMGR_CLIENT_INFLIGHT; ++i) {
        (void)fsmgr_dispatch_take(&d, 7, &k_counted);
    }
    CHECK(fsmgr_dispatch_take(&d, 7, &k_close) == FSMGR_DISPATCH_TAKE, "a CLOSE past the cap");
    CHECK(fsmgr_dispatch_inflight(&d, 7) == FSMGR_CLIENT_INFLIGHT, "and not counted");
    CHECK(fsmgr_dispatch_end(&d, 7, &k_close) == 0, "its end owes nothing");
    CHECK(fsmgr_dispatch_inflight(&d, 7) == FSMGR_CLIENT_INFLIGHT, "nor uncounts");
    for (uint32_t i = 0; i < FSMGR_CLIENT_INFLIGHT; ++i) {
        (void)fsmgr_dispatch_end(&d, 7, &k_counted);
    }
    CHECK(fsmgr_dispatch_take(&d, 7, &fd3) == FSMGR_DISPATCH_TAKE, "fd 3 busy");
    CHECK(fsmgr_dispatch_take(&d, 7, &k_close) == FSMGR_DISPATCH_TAKE,
          "a CLOSE passes a busy descriptor");
    (void)fsmgr_dispatch_end(&d, 7, &fd3);
    CHECK(g_live == 0, "nothing left");
}

/* A request whose record could not be had is untaken and deferred; the next
 * freed record owes one resume. A context whose state could not be had is
 * reported NOMEM, so the caller decides as for a record. */
static void test_alloc_failure_defers(void) {
    fsmgr_dispatch_t d;
    fsmgr_dispatch_init(&d);
    CHECK(fsmgr_dispatch_record_freed(&d) == 0, "no resume owed at first");
    CHECK(fsmgr_dispatch_take(&d, 7, &k_counted) == FSMGR_DISPATCH_TAKE, "taken");
    fsmgr_dispatch_untake(&d, 7, &k_counted);
    fsmgr_dispatch_alloc_failed(&d);
    CHECK(fsmgr_dispatch_inflight(&d, 7) == 0u, "the untaken request is not counted");
    CHECK(g_live == 0, "and its state is gone");
    CHECK(fsmgr_dispatch_record_freed(&d) == 1, "the next freed record owes a resume");
    CHECK(fsmgr_dispatch_record_freed(&d) == 0, "once");

    g_fail_alloc = 1;
    CHECK(fsmgr_dispatch_take(&d, 9, &k_counted) == FSMGR_DISPATCH_NOMEM,
          "a context whose state cannot be had is NOMEM");
    g_fail_alloc = 0;
    CHECK(fsmgr_dispatch_inflight(&d, 9) == 0u && g_live == 0, "with nothing counted");
    CHECK(fsmgr_dispatch_record_freed(&d) == 0, "and nothing owed until the caller defers it");
    fsmgr_dispatch_alloc_failed(&d);
    CHECK(fsmgr_dispatch_record_freed(&d) == 1, "a deferral is resumed by the next freed record");
}

/* An ended context's state is forgotten; its records' late ends find none. */
static void test_forget(void) {
    fsmgr_dispatch_t d;
    fsmgr_dispatch_init(&d);
    (void)fsmgr_dispatch_take(&d, 7, &k_counted);
    for (uint32_t i = 0; i < FSMGR_CLIENT_INFLIGHT; ++i) {
        (void)fsmgr_dispatch_take(&d, 7, &k_counted);
    }
    fsmgr_dispatch_forget(&d, 7);
    CHECK(g_live == 0, "forgotten");
    CHECK(fsmgr_dispatch_end(&d, 7, &k_counted) == 0, "a late end finds nothing and owes nothing");
    CHECK(fsmgr_dispatch_inflight(&d, 7) == 0u, "no count");
}

int main(void) {
    test_counted_cap();
    test_ordered_per_descriptor();
    test_exempt_always_taken();
    test_alloc_failure_defers();
    test_forget();
    printf("test_fs_manager_dispatch: %d checks, %d failures\n", g_checks, g_failures);
    return g_failures ? 1 : 0;
}
