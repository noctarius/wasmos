/* test_warp_r3_linmem_request.c - the length a ring-3 guest's linear-memory
 * extension request asks WARP for (warp_r3_linmem_request_len,
 * src/kernel/include/warp_ring3.h).
 *
 * Regression: #1198 -- the kernel passed the guest's exact length, WARP
 * extended the usable length to it byte for byte, and a module writing fresh
 * memory trapped every few bytes (hundreds of thousands of traps per boot for
 * the vt; its init outlasted the supervisor's readiness deadline under TCG).
 * The trap count is not observable from a test; the contract that removes the
 * traps is: a request covers the whole page the access needs, and is refused
 * exactly when the unrounded one would be. */
#include <stdint.h>

#include "test_shuffle.h"
#include "warp_ring3.h"

#define PAGE 4096ull
#define WASM_PAGE 65536ull

static int test_a_request_covers_the_whole_page(void) {
    if (warp_r3_linmem_request_len(1) != PAGE)
        return __LINE__;
    if (warp_r3_linmem_request_len(PAGE - 1u) != PAGE)
        return __LINE__;
    if (warp_r3_linmem_request_len(PAGE + 1u) != 2u * PAGE)
        return __LINE__;
    if (warp_r3_linmem_request_len(109824u) != 110592u)
        return __LINE__;
    return 0;
}

static int test_a_page_aligned_request_is_kept(void) {
    if (warp_r3_linmem_request_len(PAGE) != PAGE)
        return __LINE__;
    if (warp_r3_linmem_request_len(37u * PAGE) != 37u * PAGE)
        return __LINE__;
    return 0;
}

/* Every length inside a memory of whole wasm pages rounds to a length inside
 * it, and every length past it rounds to one past it. */
static int test_rounding_never_crosses_the_memory_size(void) {
    for (uint64_t pages = 1; pages <= 64; pages *= 2) {
        uint64_t size = pages * WASM_PAGE;
        for (uint64_t len = size - 3u * PAGE; len <= size + 3u * PAGE; len += 517u) {
            uint64_t req = warp_r3_linmem_request_len(len);
            if (req < len)
                return __LINE__;
            if ((len <= size) != (req <= size))
                return __LINE__;
        }
    }
    return 0;
}

static int test_the_largest_lengths_do_not_wrap(void) {
    uint64_t top[] = {UINT64_MAX, UINT64_MAX - 1u, UINT64_MAX - 0xFFFull, UINT64_MAX - 0x1000ull};
    for (unsigned i = 0; i < sizeof(top) / sizeof(top[0]); ++i) {
        if (warp_r3_linmem_request_len(top[i]) < top[i])
            return __LINE__;
    }
    return 0;
}

int main(void) {
    static const wasmos_test_case_t cases[] = {
        WASMOS_TEST_CASE(test_a_request_covers_the_whole_page),
        WASMOS_TEST_CASE(test_a_page_aligned_request_is_kept),
        WASMOS_TEST_CASE(test_rounding_never_crosses_the_memory_size),
        WASMOS_TEST_CASE(test_the_largest_lengths_do_not_wrap),
    };
    if (wasmos_test_run_all(cases, (int)(sizeof(cases) / sizeof(cases[0]))) != 0) {
        return 1;
    }
    return 0;
}
