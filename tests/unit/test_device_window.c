/* Host unit test for the kernel mappings of device register windows
 * (src/kernel/device_window.c), against stubbed page tables and a stubbed RAM
 * map: which ranges are refused, that a window is mapped uncached, that a range
 * inside an existing window reuses it, that a failed mapping leaves nothing
 * behind, and that the last release unmaps a window, drops it on every CPU and
 * frees its span for reuse.
 *
 * Each case returns 0 to pass or __LINE__ to fail (test_shuffle.h). */
#include "device_window.h"

#include <stdarg.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>

#include "arch/vm_layout.h"
#include "memory.h"
#include "test_shuffle.h"

/* System RAM in the stubbed memory map. */
#define RAM_BASE 0x100000ull
#define RAM_END 0x20000000ull

/* The stubbed page table: one slot per page of the first 16 MiB of the
 * device-window span, which is more than every case together maps. */
static uint64_t g_phys[4096];
static uint64_t g_flags[4096];
static uint8_t g_mapped[4096];
static uint32_t g_maps_until_failure; /* 0 = never fail */
static uint32_t g_map_calls;

int pfa_range_overlaps_ram(uint64_t base, uint64_t length) {
    return base < RAM_END && base + length > RAM_BASE;
}

static int span_slot(uint64_t virt, uint64_t* out) {
    if (virt < KERNEL_MMIO_DEVICE_VA || (virt - KERNEL_MMIO_DEVICE_VA) / 0x1000ull >= 4096u) {
        return -1;
    }
    *out = (virt - KERNEL_MMIO_DEVICE_VA) / 0x1000ull;
    return 0;
}

int paging_map_4k(uint64_t virt, uint64_t phys, uint64_t flags) {
    uint64_t slot = 0;
    g_map_calls++;
    if (g_maps_until_failure != 0u && g_map_calls >= g_maps_until_failure) {
        return -1;
    }
    if (span_slot(virt, &slot) != 0) {
        return -1;
    }
    g_phys[slot] = phys;
    g_flags[slot] = flags;
    g_mapped[slot] = 1;
    return 0;
}

int paging_unmap_4k(uint64_t virt) {
    uint64_t slot = 0;
    if (span_slot(virt, &slot) != 0) {
        return -1;
    }
    g_mapped[slot] = 0;
    return 0;
}

void paging_invalidate(uint64_t virt) {
    (void)virt;
}

/* Pages a cross-CPU invalidation covered while they were unmapped, and pages it
 * covered while still mapped (an invalidation that cannot have removed the
 * translation for good). */
static uint8_t g_dropped[4096];
static uint32_t g_dropped_while_mapped;

void paging_invalidate_range_all(uint64_t virt, uint64_t len) {
    for (uint64_t va = virt; va < virt + len; va += 0x1000ull) {
        uint64_t slot = 0;
        if (span_slot(va, &slot) != 0) {
            continue;
        }
        if (g_mapped[slot]) {
            g_dropped_while_mapped++;
        } else {
            g_dropped[slot] = 1;
        }
    }
}

/* The contract of the real primitive: every page is unmapped, then the range is
 * invalidated on every CPU, before it returns. */
uint64_t paging_get_current_root_table(void) {
    return 0x1000u;
}

int paging_unmap_range_in_root(uint64_t root_table, uint64_t virt, uint64_t len) {
    int unmapped = 0;
    (void)root_table;
    for (uint64_t va = virt & ~0xFFFull; va < virt + len; va += 0x1000ull) {
        unmapped += paging_unmap_4k(va) == 0;
    }
    paging_invalidate_range_all(virt, len);
    return unmapped;
}

void klog_printf(const char* fmt, ...) {
    (void)fmt;
}

static uint32_t mapped_pages(void) {
    uint32_t n = 0;
    for (uint32_t i = 0; i < 4096u; ++i) {
        n += g_mapped[i];
    }
    return n;
}

/* The window table is process-global, so each case starts with a fresh view of
 * the stubs and asserts on what IT added or released. */
static void reset_stubs(void) {
    g_maps_until_failure = 0;
    g_map_calls = 0;
    memset(g_dropped, 0, sizeof(g_dropped));
    g_dropped_while_mapped = 0;
}

static int test_a_window_is_mapped_uncached_at_its_offset(void) {
    uint64_t kva = 0;
    uint32_t before = mapped_pages();
    reset_stubs();
    if (device_window_map(0xFEB00000ull, 0x4000ull, &kva) != 0) {
        return __LINE__;
    }
    if (kva < KERNEL_MMIO_DEVICE_VA ||
        kva + 0x4000ull > KERNEL_MMIO_DEVICE_VA + KERNEL_MMIO_DEVICE_BYTES ||
        mapped_pages() != before + 4u) {
        return __LINE__;
    }
    uint64_t slot = (kva - KERNEL_MMIO_DEVICE_VA) / 0x1000ull;
    for (uint64_t i = 0; i < 4u; ++i) {
        if (g_phys[slot + i] != 0xFEB00000ull + i * 0x1000ull ||
            (g_flags[slot + i] & MEM_REGION_FLAG_DEVICE) == 0u ||
            (g_flags[slot + i] & MEM_REGION_FLAG_USER) != 0u) {
            return __LINE__;
        }
    }
    return 0;
}

/* A restarted driver asks for the same window again; it gets the mapping that
 * already exists, so the translation of a VA never changes. */
static int test_a_range_inside_a_window_reuses_it(void) {
    uint64_t first = 0;
    uint64_t again = 0;
    uint64_t inner = 0;
    reset_stubs();
    if (device_window_map(0xFEC10000ull, 0x2000ull, &first) != 0) {
        return __LINE__;
    }
    uint32_t pages = mapped_pages();
    if (device_window_map(0xFEC10000ull, 0x2000ull, &again) != 0 ||
        device_window_map(0xFEC11000ull, 0x1000ull, &inner) != 0) {
        return __LINE__;
    }
    if (again != first || inner != first + 0x1000ull || mapped_pages() != pages) {
        return __LINE__;
    }
    return 0;
}

/* A grant can never become a window onto kernel memory. */
static int test_ram_and_malformed_ranges_are_refused(void) {
    uint64_t kva = 0;
    uint32_t pages = mapped_pages();
    reset_stubs();
    if (device_window_map(RAM_BASE, 0x1000ull, &kva) == 0 ||
        device_window_map(RAM_END - 0x1000ull, 0x2000ull, &kva) == 0 ||
        device_window_map(0xFEB00800ull, 0x1000ull, &kva) == 0 ||
        device_window_map(0xFEB00000ull, 0x800ull, &kva) == 0 ||
        device_window_map(0xFEB00000ull, 0, &kva) == 0 ||
        device_window_map(0, 0x1000ull, &kva) == 0 ||
        device_window_map(0xFFFFFFFFFFFFF000ull, 0x2000ull, &kva) == 0 ||
        device_window_map(0xF0000000ull, DEVICE_WINDOW_MAX_BYTES + 0x1000ull, &kva) == 0 ||
        device_window_map(0xFEB00000ull, 0x1000ull, 0) == 0) {
        return __LINE__;
    }
    return mapped_pages() == pages ? 0 : __LINE__;
}

/* A page-table update that fails part-way leaves none of the window mapped. */
static int test_a_failed_mapping_leaves_nothing_behind(void) {
    uint64_t kva = 0;
    uint32_t pages = mapped_pages();
    reset_stubs();
    g_maps_until_failure = 3;
    if (device_window_map(0xFED00000ull, 0x4000ull, &kva) == 0) {
        return __LINE__;
    }
    return mapped_pages() == pages ? 0 : __LINE__;
}

/* A window two holders share stays mapped until the second lets go; the last
 * release unmaps every page and drops it on every CPU after unmapping it. */
static int test_the_last_release_unmaps_and_drops_it_everywhere(void) {
    uint64_t a = 0;
    uint64_t b = 0;
    reset_stubs();
    if (device_window_map(0xFEE40000ull, 0x3000ull, &a) != 0 ||
        device_window_map(0xFEE41000ull, 0x1000ull, &b) != 0) {
        return __LINE__;
    }
    uint32_t pages = mapped_pages();
    device_window_release(b);
    if (mapped_pages() != pages) {
        return __LINE__;
    }
    device_window_release(a);
    if (mapped_pages() != pages - 3u || g_dropped_while_mapped != 0u) {
        return __LINE__;
    }
    uint64_t slot = (a - KERNEL_MMIO_DEVICE_VA) / 0x1000ull;
    for (uint64_t i = 0; i < 3u; ++i) {
        if (!g_dropped[slot + i]) {
            return __LINE__;
        }
    }
    return 0;
}

/* A released window's VA span is the next one handed out, so the span is
 * recycled rather than exhausted. */
static int test_a_released_span_is_reused(void) {
    uint64_t first = 0;
    uint64_t second = 0;
    reset_stubs();
    if (device_window_map(0xFEE50000ull, 0x2000ull, &first) != 0) {
        return __LINE__;
    }
    device_window_release(first);
    if (device_window_map(0xFEE60000ull, 0x2000ull, &second) != 0) {
        return __LINE__;
    }
    uint64_t slot = (second - KERNEL_MMIO_DEVICE_VA) / 0x1000ull;
    if (second != first || g_phys[slot] != 0xFEE60000ull) {
        return __LINE__;
    }
    device_window_release(second);
    return 0;
}

/* Drivers come and go: windows mapped and released many times over never run
 * the table out. */
static int test_released_windows_do_not_fill_the_table(void) {
    reset_stubs();
    for (uint64_t i = 0; i < 2ull * DEVICE_WINDOW_LIMIT; ++i) {
        uint64_t kva = 0;
        if (device_window_map(0xE0000000ull + i * 0x10000ull, 0x1000ull, &kva) != 0) {
            return __LINE__;
        }
        device_window_release(kva);
    }
    return 0;
}

/* A kva in no live window changes nothing. */
static int test_releasing_an_unknown_address_is_ignored(void) {
    reset_stubs();
    uint32_t pages = mapped_pages();
    device_window_release(KERNEL_MMIO_DEVICE_VA + KERNEL_MMIO_DEVICE_BYTES - 0x1000ull);
    device_window_release(0);
    return mapped_pages() == pages && g_dropped_while_mapped == 0u ? 0 : __LINE__;
}

int main(void) {
    static const wasmos_test_case_t cases[] = {
        WASMOS_TEST_CASE(test_a_window_is_mapped_uncached_at_its_offset),
        WASMOS_TEST_CASE(test_a_range_inside_a_window_reuses_it),
        WASMOS_TEST_CASE(test_ram_and_malformed_ranges_are_refused),
        WASMOS_TEST_CASE(test_a_failed_mapping_leaves_nothing_behind),
        WASMOS_TEST_CASE(test_the_last_release_unmaps_and_drops_it_everywhere),
        WASMOS_TEST_CASE(test_a_released_span_is_reused),
        WASMOS_TEST_CASE(test_released_windows_do_not_fill_the_table),
        WASMOS_TEST_CASE(test_releasing_an_unknown_address_is_ignored),
    };
    if (wasmos_test_run_all(cases, (int)(sizeof(cases) / sizeof(cases[0]))) != 0) {
        return 1;
    }
    printf("test_device_window: ok\n");
    return 0;
}
