/* test_linmem_window_arena.c - the per-process window arena
 * (src/kernel/linmem_window_arena.c).
 *
 * The arena is the linear memory a runtime raised the formal size over to hold
 * windows; a placement looks there for a free spot before raising the formal
 * size again. What a placement relies on: a window is offered only where it
 * fits inside recorded arena, touching ranges merge so a window may span them,
 * the runtime's accept callback has the last word, the lowest acceptable
 * offset wins, the alignment bias is honoured, and a reaped process's arena is
 * gone.
 *
 * Regression: #418 -- without an arena, every window landed above all earlier
 * ones and a resizing libui window climbed its linear memory until a map
 * failed. */
#include <stdio.h>
#include <stdlib.h>

#include "linmem_window_arena.h"
#include "test_shuffle.h"

#define KIB 1024u
#define MIB (1024u * 1024u)

static int g_failures;
static int g_checks;

static void expect(int cond, const char* what) {
    g_checks++;
    if (!cond) {
        g_failures++;
        printf("[fail] %s\n", what);
    }
}

static int accept_all(void* user, uint32_t offset) {
    (void)user;
    (void)offset;
    return 1;
}

/* Refuses offsets inside [busy_start, busy_end): a live window. */
typedef struct {
    uint32_t busy_start;
    uint32_t busy_end;
    uint32_t size;
} busy_t;

static int accept_unless_busy(void* user, uint32_t offset) {
    const busy_t* b = (const busy_t*)user;
    return offset + b->size <= b->busy_start || offset >= b->busy_end;
}

static uint32_t g_next_pid = 100;

static void test_an_empty_arena_offers_nothing(void) {
    const uint32_t pid = g_next_pid++;
    uint32_t off = 0;
    expect(linmem_arena_find(pid, MIB, 4 * KIB, 0, accept_all, 0, &off) == -1,
           "a process without an arena gets no offset");
    expect(linmem_arena_add(pid, 8 * MIB, 8 * MIB) == -1, "an empty range is not recorded");
}

static void test_a_window_fits_only_inside_the_arena(void) {
    const uint32_t pid = g_next_pid++;
    uint32_t off = 0;
    expect(linmem_arena_add(pid, 4 * MIB, 5 * MIB) == 0, "a range is recorded");
    expect(linmem_arena_find(pid, MIB, 4 * KIB, 0, accept_all, 0, &off) == 0 && off == 4 * MIB,
           "a window that fits is offered at the range's start");
    expect(linmem_arena_find(pid, MIB + 4 * KIB, 4 * KIB, 0, accept_all, 0, &off) == -1,
           "a window larger than the range is not");
    linmem_arena_release_pid(pid);
}

static void test_touching_ranges_merge(void) {
    const uint32_t pid = g_next_pid++;
    uint32_t off = 0;
    expect(linmem_arena_add(pid, 4 * MIB, 5 * MIB) == 0 &&
               linmem_arena_add(pid, 5 * MIB, 6 * MIB) == 0,
           "two touching ranges are recorded");
    expect(linmem_arena_find(pid, 2 * MIB, 4 * KIB, 0, accept_all, 0, &off) == 0 && off == 4 * MIB,
           "a window spanning both is offered");
    linmem_arena_release_pid(pid);
}

static void test_a_bridging_range_joins_its_neighbours(void) {
    const uint32_t pid = g_next_pid++;
    uint32_t off = 0;
    expect(linmem_arena_add(pid, 4 * MIB, 5 * MIB) == 0 &&
               linmem_arena_add(pid, 6 * MIB, 7 * MIB) == 0,
           "two separate ranges are recorded");
    expect(linmem_arena_find(pid, 3 * MIB, 4 * KIB, 0, accept_all, 0, &off) == -1,
           "no window spans the gap between them");
    expect(linmem_arena_add(pid, 5 * MIB, 6 * MIB) == 0, "the gap is recorded");
    expect(linmem_arena_find(pid, 3 * MIB, 4 * KIB, 0, accept_all, 0, &off) == 0 && off == 4 * MIB,
           "a window spanning all three is offered");
    expect(linmem_arena_find(pid, 3 * MIB + 4 * KIB, 4 * KIB, 0, accept_all, 0, &off) == -1,
           "and the union ends where the outer ranges did");
    linmem_arena_release_pid(pid);
}

static void test_the_runtime_decides_what_is_free(void) {
    const uint32_t pid = g_next_pid++;
    uint32_t off = 0;
    busy_t live = {4 * MIB, 5 * MIB, MIB};
    expect(linmem_arena_add(pid, 4 * MIB, 6 * MIB) == 0, "a two-window range is recorded");
    expect(linmem_arena_find(pid, MIB, 4 * KIB, 0, accept_unless_busy, &live, &off) == 0 &&
               off == 5 * MIB,
           "with the first window live, the second spot is offered");
    live.busy_start = 5 * MIB;
    live.busy_end = 6 * MIB;
    expect(linmem_arena_find(pid, MIB, 4 * KIB, 0, accept_unless_busy, &live, &off) == 0 &&
               off == 4 * MIB,
           "and with the second live, the first: an unmapped window's range is reused");
    linmem_arena_release_pid(pid);
}

static void test_the_lowest_offset_wins_across_ranges(void) {
    const uint32_t pid = g_next_pid++;
    uint32_t off = 0;
    expect(linmem_arena_add(pid, 12 * MIB, 13 * MIB) == 0 &&
               linmem_arena_add(pid, 4 * MIB, 5 * MIB) == 0,
           "two separate ranges are recorded, higher first");
    expect(linmem_arena_find(pid, MIB, 4 * KIB, 0, accept_all, 0, &off) == 0 && off == 4 * MIB,
           "the lower one is offered");
    linmem_arena_release_pid(pid);
}

static void test_the_bias_aligns_the_host_address(void) {
    const uint32_t pid = g_next_pid++;
    uint32_t off = 0;
    expect(linmem_arena_add(pid, 4 * MIB, 6 * MIB) == 0, "a range is recorded");
    expect(linmem_arena_find(pid, MIB, 4 * KIB, 0x10, accept_all, 0, &off) == 0 &&
               ((off + 0x10) % (4 * KIB)) == 0 && off >= 4 * MIB,
           "with the base 0x10 past a page, the offset makes base + offset page-aligned");
    linmem_arena_release_pid(pid);
}

static void test_a_reaped_process_has_no_arena(void) {
    const uint32_t pid = g_next_pid++;
    uint32_t off = 0;
    expect(linmem_arena_add(pid, 4 * MIB, 5 * MIB) == 0, "a range is recorded");
    linmem_arena_release_pid(pid);
    expect(linmem_arena_find(pid, MIB, 4 * KIB, 0, accept_all, 0, &off) == -1,
           "after release nothing is offered");
}

int main(void) {
    static const wasmos_test_void_case_t k_cases[] = {
        WASMOS_TEST_CASE(test_an_empty_arena_offers_nothing),
        WASMOS_TEST_CASE(test_a_window_fits_only_inside_the_arena),
        WASMOS_TEST_CASE(test_touching_ranges_merge),
        WASMOS_TEST_CASE(test_a_bridging_range_joins_its_neighbours),
        WASMOS_TEST_CASE(test_the_runtime_decides_what_is_free),
        WASMOS_TEST_CASE(test_the_lowest_offset_wins_across_ranges),
        WASMOS_TEST_CASE(test_the_bias_aligns_the_host_address),
        WASMOS_TEST_CASE(test_a_reaped_process_has_no_arena),
    };
    const uint64_t seed =
        wasmos_test_run_all_void(k_cases, (int)(sizeof(k_cases) / sizeof(k_cases[0])));
    printf("test_linmem_window_arena: %d checks, %d failures\n", g_checks, g_failures);
    if (g_failures) {
        wasmos_test_report_seed(seed);
    }
    return g_failures ? 1 : 0;
}
