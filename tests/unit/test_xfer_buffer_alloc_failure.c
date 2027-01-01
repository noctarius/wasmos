/* test_xfer_buffer_alloc_failure.c - xfer_buffer_acquire when the registry
 * cannot grow (src/kernel/xfer_buffer/xfer_buffer.c).
 *
 * An acquire takes the object's backing frames first and a registry slot
 * second. When no slot can be had, the call fails with
 * WASMOS_ERR_XFER_BUFFER_INTERNAL, and the frames it took must go back to the
 * allocator: an out-of-memory failure that keeps them makes the shortage
 * worse with every retry.
 *
 * Its own binary, because the registry is a process-wide singleton that
 * reuses a released slot before it grows: only a registry that has never held
 * an object reaches the growth path on its first acquire. The slot comes from
 * kmem (container_alloc), which takes the slab, then a frame, then its early
 * arena; the case refuses the first two and drains the third
 * (stubs_slab_refuse, g_stub_pfa_grants in stubs_xfer_buffer_platform.c).
 *
 * Regression: #1064 */
#include <stdint.h>
#include <stdio.h>

#include "test_shuffle.h"

#include "container_alloc.h"
#include "wasmos_driver_abi.h"
#include "xfer_buffer.h"

extern int64_t g_stub_pfa_grants;
extern uint64_t g_stub_pfa_last_base;
uint32_t stub_pfa_refcount(uint64_t phys);

/* Set while kmem must not draw on the slab (stubs_slab.c). */
static int g_slab_refuses;

int stubs_slab_refuse(size_t size);
int stubs_slab_refuse(size_t size) {
    (void)size;
    return g_slab_refuses;
}

static int g_failures;
static int g_checks;

static void check(int cond, const char* what) {
    g_checks++;
    if (!cond) {
        g_failures++;
        printf("  [FAIL] %s\n", what);
    }
}

/* XFER_TRANSFER_MAX_SIZE (xfer_buffer.c) plus one: refused after the registry
 * is initialized, before anything is allocated for an object. */
#define OVERSIZED_REQUEST (16u * 1024u * 1024u + 1u)

static void s_a_failed_slot_allocation_returns_the_backing(void) {
    xfer_buffer_owner_t owner = {0};

    /* The registry's own lists are allocated now, while kmem can serve. */
    check(xfer_buffer_acquire(BUFFER_KIND_TRANSFER, 1u, OVERSIZED_REQUEST, &owner) ==
              WASMOS_ERR_XFER_BUFFER_CAPACITY_EXCEEDED,
          "an oversized acquire initializes the registry and is refused");

    /* kmem can serve nothing: the slab refuses, no frame is granted, and the
     * early arena is drained. */
    g_slab_refuses = 1;
    g_stub_pfa_grants = 0;
    while (container_alloc(16) != 0) {
    }
    check(container_alloc(16) == 0, "kmem has nothing left to give");

    /* One frame run is granted: the backing's. */
    g_stub_pfa_grants = 1;
    int rc = xfer_buffer_acquire(BUFFER_KIND_TRANSFER, 1u, 4096u, &owner);
    check(g_stub_pfa_grants == 0, "the acquire took its backing");
    uint64_t backing = g_stub_pfa_last_base;
    check(rc == WASMOS_ERR_XFER_BUFFER_INTERNAL, "the acquire fails for want of a registry slot");
    check(backing != 0u && stub_pfa_refcount(backing) == 0u,
          "the backing frames are back with the allocator");
}

/* One case: the registry it needs, never having held an object, exists once
 * per process. */
static const wasmos_test_void_case_t k_cases[] = {
    {"a_failed_slot_allocation_returns_the_backing",
     s_a_failed_slot_allocation_returns_the_backing},
};

int main(void) {
    printf("test_xfer_buffer_alloc_failure\n");
    uint64_t seed = wasmos_test_run_all_void(k_cases, (int)(sizeof(k_cases) / sizeof(k_cases[0])));
    printf("  %d checks, %d failures\n", g_checks, g_failures);
    if (g_failures) {
        wasmos_test_report_seed(seed);
        printf("test_xfer_buffer_alloc_failure: FAIL\n");
        return 1;
    }
    printf("test_xfer_buffer_alloc_failure: OK\n");
    return 0;
}
