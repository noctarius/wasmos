/* The kernel's on-demand mappings of memory it does not allocate:
 * kernel_device_map (src/kernel/arch/aarch64/device_map_aarch64.c, the
 * aarch64 platform devices at KERNEL_DEVICE_MAP_VA + phys) and firmware_map /
 * firmware_table_map (src/kernel/firmware_table.c, firmware memory at its
 * physmap address), and kernel_virt_to_phys_in (physmap.h), which converts
 * only the physmap and the kernel image, never an address in those spans.
 *
 * Both walk the pages a range covers, map the ones that are absent and leave
 * the present ones alone. The page tables here are a table of installed 4 KiB
 * leaves behind the three paging.h calls the two files make; the frame
 * allocator's RAM test is one configurable RAM range. Built with the aarch64
 * layout, so both spans exist.
 *
 * Regression: #714 -- both took "the page translates to its own physical
 * address" for "the page is mapped". The walk answers 0 for an absent page,
 * and physical page 0 translates to 0, so an absent page 0 read as mapped:
 * kernel_device_map(0x10, ...) and firmware_map(0x10, ...) returned a VA
 * nothing maps. */

#include <assert.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "test_shuffle.h"

#include "arch/aarch64/device_map.h"
#include "firmware_table.h"
#include "memory.h"
#include "paging.h"
#include "physmap.h"
#include "physmem.h"

#define PAGE 0x1000ULL

typedef struct {
    uint64_t va;
    uint64_t phys;
    uint64_t flags;
} leaf_t;

static leaf_t* g_leaves;
static size_t g_leaf_count;
static size_t g_leaf_cap;
static size_t g_map_calls;
/* paging_map_4k_in_root fails once g_map_calls reaches this; SIZE_MAX never. */
static size_t g_fail_at_call;
static uint64_t g_ram_base;
static uint64_t g_ram_bytes;

/* The firmware memory firmware_table_map reads: physical [FW_BASE, FW_BASE +
 * FW_BYTES). */
#define FW_BASE 0x7F000000ULL
#define FW_BYTES (4 * PAGE)
static uint8_t* g_fw;

static const leaf_t* leaf_at(uint64_t va) {
    for (size_t i = 0; i < g_leaf_count; ++i) {
        if (g_leaves[i].va == va) {
            return &g_leaves[i];
        }
    }
    return 0;
}

uint64_t paging_get_root_table(void) {
    return 0x1000u;
}

uint64_t paging_virt_to_phys_access(uint64_t virt, uint32_t* out_access) {
    const leaf_t* l = leaf_at(virt & ~(PAGE - 1u));
    *out_access = l ? (uint32_t)(MEM_REGION_FLAG_READ | (l->flags & MEM_REGION_FLAG_WRITE)) : 0u;
    return l ? l->phys + (virt & (PAGE - 1u)) : 0u;
}

int paging_map_4k_in_root(uint64_t root_table, uint64_t virt, uint64_t phys, uint64_t flags) {
    assert(root_table == paging_get_root_table());
    assert((virt & (PAGE - 1u)) == 0u && (phys & (PAGE - 1u)) == 0u);
    if (g_map_calls++ >= g_fail_at_call) {
        return -1;
    }
    /* A live leaf is never replaced: both callers map only absent pages. */
    assert(leaf_at(virt) == 0);
    if (g_leaf_count == g_leaf_cap) {
        g_leaf_cap = g_leaf_cap ? g_leaf_cap * 2u : 16u;
        g_leaves = realloc(g_leaves, g_leaf_cap * sizeof(*g_leaves));
        assert(g_leaves);
    }
    g_leaves[g_leaf_count++] = (leaf_t){virt, phys, flags};
    return 0;
}

int pfa_range_overlaps_ram(uint64_t base, uint64_t length) {
    return base < g_ram_base + g_ram_bytes && g_ram_base < base + length;
}

void* physmem_test_phys_ptr(uint64_t phys) {
    if (phys >= FW_BASE && phys - FW_BASE < FW_BYTES) {
        return g_fw + (phys - FW_BASE);
    }
    /* Anything else is compared, never read: a distinct, unique address. */
    return (void*)(uintptr_t)(KERNEL_PHYSMAP_BASE + phys);
}

static void reset(void) {
    g_leaf_count = 0;
    g_map_calls = 0;
    g_fail_at_call = SIZE_MAX;
    g_ram_base = 0x40000000ULL;
    g_ram_bytes = 0x20000000ULL;
    memset(g_fw, 0, FW_BYTES);
}

static void premap(uint64_t va, uint64_t phys) {
    g_fail_at_call = SIZE_MAX;
    assert(paging_map_4k_in_root(paging_get_root_table(), va, phys, MEM_REGION_FLAG_READ) == 0);
    g_map_calls = 0;
}

static void sdt_at(uint64_t phys, uint32_t length) {
    uint8_t* h = g_fw + (phys - FW_BASE);
    memcpy(h, "APIC", 4);
    memcpy(h + 4, &length, sizeof(length));
}

/* --- kernel_device_map ------------------------------------------------ */

static void test_device_page_zero_is_mapped_when_absent(void) {
    reset();
    uintptr_t va = kernel_device_map(0x10u, 4u);
    assert(va == KERNEL_DEVICE_MAP_VA + 0x10u);
    const leaf_t* l = leaf_at(KERNEL_DEVICE_MAP_VA);
    assert(l && l->phys == 0u);
    assert(l->flags == (MEM_REGION_FLAG_READ | MEM_REGION_FLAG_WRITE | MEM_REGION_FLAG_DEVICE));
}

static void test_device_physical_zero_is_refused(void) {
    reset();
    assert(kernel_device_map(0u, PAGE) == 0u);
    assert(g_map_calls == 0u);
}

static void test_device_unaligned_range_maps_its_page(void) {
    reset();
    assert(kernel_device_map(0x09000010ULL, 8u) == KERNEL_DEVICE_MAP_VA + 0x09000010ULL);
    assert(g_leaf_count == 1u && leaf_at(KERNEL_DEVICE_MAP_VA + 0x09000000ULL));
}

static void test_device_range_straddling_a_page_maps_both(void) {
    reset();
    assert(kernel_device_map(0x09000FF0ULL, 0x20u) != 0u);
    assert(g_leaf_count == 2u);
    assert(leaf_at(KERNEL_DEVICE_MAP_VA + 0x09000000ULL));
    assert(leaf_at(KERNEL_DEVICE_MAP_VA + 0x09001000ULL));
}

static void test_device_ram_is_refused(void) {
    reset();
    assert(kernel_device_map(g_ram_base - PAGE, 2 * PAGE) == 0u);
    assert(kernel_device_map(g_ram_base + PAGE, PAGE) == 0u);
    assert(g_map_calls == 0u);
}

static void test_device_range_past_the_span_is_refused(void) {
    reset();
    assert(kernel_device_map(KERNEL_DEVICE_MAP_BYTES - PAGE, 2 * PAGE) == 0u);
    assert(kernel_device_map(UINT64_MAX - PAGE + 1u, 2 * PAGE) == 0u);
    assert(kernel_device_map(0x09000000ULL, 0u) == 0u);
    assert(g_map_calls == 0u);
    assert(kernel_device_map(KERNEL_DEVICE_MAP_BYTES - PAGE, PAGE) != 0u);
}

static void test_device_repeated_call_maps_nothing_new(void) {
    reset();
    uintptr_t a = kernel_device_map(0x08000000ULL, 0x10000u);
    size_t leaves = g_leaf_count;
    size_t calls = g_map_calls;
    uintptr_t b = kernel_device_map(0x08004000ULL, 0x1000u);
    assert(a == KERNEL_DEVICE_MAP_VA + 0x08000000ULL && b == a + 0x4000u);
    assert(g_leaf_count == leaves && g_map_calls == calls && leaves == 16u);
}

static void test_device_table_failure_answers_zero(void) {
    reset();
    g_fail_at_call = 1u;
    assert(kernel_device_map(0x09000000ULL, 2 * PAGE) == 0u);
}

/* --- firmware_map / firmware_table_map -------------------------------- */

static void test_firmware_page_zero_is_mapped_when_absent(void) {
    reset();
    assert(firmware_map(0x10u, 8u) == physmem_test_phys_ptr(0x10u));
    const leaf_t* l = leaf_at(KERNEL_PHYSMAP_BASE);
    assert(l && l->phys == 0u && l->flags == MEM_REGION_FLAG_READ);
}

static void test_firmware_present_pages_are_left_alone(void) {
    reset();
    premap(KERNEL_PHYSMAP_BASE + FW_BASE, FW_BASE);
    assert(firmware_map(FW_BASE + 0x800u, 0x1000u) == physmem_test_phys_ptr(FW_BASE + 0x800u));
    assert(g_map_calls == 1u);
    assert(leaf_at(KERNEL_PHYSMAP_BASE + FW_BASE + PAGE)->flags == MEM_REGION_FLAG_READ);
}

static void test_firmware_bad_ranges_are_refused(void) {
    reset();
    assert(firmware_map(FW_BASE, 0u) == 0);
    assert(firmware_map(UINT64_MAX - PAGE + 1u, 2 * PAGE) == 0);
    assert(firmware_map(KERNEL_PHYSMAP_BYTES - PAGE, 2 * PAGE) == 0);
    assert(g_map_calls == 0u);
}

static void test_firmware_table_is_mapped_to_its_length(void) {
    reset();
    uint64_t phys = FW_BASE + PAGE - 16u;
    sdt_at(phys, 3u * (uint32_t)PAGE);
    assert(firmware_table_map(phys) == physmem_test_phys_ptr(phys));
    for (uint64_t p = FW_BASE; p < FW_BASE + 4 * PAGE; p += PAGE) {
        assert(leaf_at(KERNEL_PHYSMAP_BASE + p));
    }
}

static void test_firmware_table_short_or_absent_is_refused(void) {
    reset();
    assert(firmware_table_map(0u) == 0);
    sdt_at(FW_BASE, 35u);
    assert(firmware_table_map(FW_BASE) == 0);
}

/* Regression: #1343 -- firmware_table_map mapped whatever length an SDT header
 * claimed, bounded only by the physmap's span. A corrupt length of 0xFFFFFFFF
 * walked a million pages under the firmware-map lock, installed a permanent
 * read-only Normal mapping for each absent one, MMIO holes included, and
 * handed the caller a 4 GiB table to checksum or parse. */
static void test_firmware_table_at_the_maximum_length_is_mapped(void) {
    reset();
    sdt_at(FW_BASE, FIRMWARE_TABLE_MAX_BYTES);
    assert(firmware_table_map(FW_BASE) == physmem_test_phys_ptr(FW_BASE));
    assert(g_leaf_count == FIRMWARE_TABLE_MAX_BYTES / PAGE);
    assert(leaf_at(KERNEL_PHYSMAP_BASE + FW_BASE + FIRMWARE_TABLE_MAX_BYTES - PAGE));
}

/* Regression: #1343 -- see above. One byte past the maximum is refused with
 * only the header's page mapped. */
static void test_firmware_table_past_the_maximum_length_is_refused(void) {
    reset();
    sdt_at(FW_BASE, FIRMWARE_TABLE_MAX_BYTES + 1u);
    assert(firmware_table_map(FW_BASE) == 0);
    assert(g_map_calls == 1u && g_leaf_count == 1u);
}

/* Regression: #1343 -- see above. The corrupt length is refused before the
 * body is mapped: the header's page is the only map call. The table fails the
 * map call past the sixteenth, so a walk that ignores the length stops there
 * and reports it instead of walking a million pages. */
static void test_firmware_table_corrupt_length_maps_no_body(void) {
    reset();
    sdt_at(FW_BASE, 0xFFFFFFFFu);
    g_fail_at_call = 16u;
    assert(firmware_table_map(FW_BASE) == 0);
    assert(g_map_calls == 1u && g_leaf_count == 1u);
}

/* --- kernel_virt_to_phys_in ------------------------------------------- */

/* A kernel image as linker.ld places it: loaded at 0x40080000, 3 pages. */
#define IMAGE_LOAD 0x40080000ULL
#define IMAGE_START (KERNEL_HIGHER_HALF_BASE + IMAGE_LOAD)
#define IMAGE_END (IMAGE_START + 3 * PAGE)

static uint64_t to_phys(uint64_t virt) {
    return kernel_virt_to_phys_in(virt, IMAGE_START, IMAGE_END);
}

static void test_virt_to_phys_converts_the_physmap_and_the_image(void) {
    assert(to_phys(KERNEL_PHYSMAP_BASE) == 0u);
    assert(to_phys(KERNEL_PHYSMAP_BASE + 0x12345678ULL) == 0x12345678ULL);
    assert(to_phys(IMAGE_START) == IMAGE_LOAD);
    assert(to_phys(IMAGE_START + PAGE + 8u) == IMAGE_LOAD + PAGE + 8u);
    assert(to_phys(IMAGE_END) == IMAGE_LOAD + 3 * PAGE);
}

static void test_virt_to_phys_refuses_every_other_kernel_span(void) {
    assert(to_phys(IMAGE_START - 1u) == 0u);
    assert(to_phys(IMAGE_END + 1u) == 0u);
    assert(to_phys(KERNEL_HIGHER_HALF_BASE) == 0u);
    assert(to_phys(KERNEL_DEVICE_MAP_VA + 0x09000000ULL) == 0u);
    assert(to_phys(KERNEL_EFI_RUNTIME_VA + 0x7F000000ULL) == 0u);
    assert(to_phys(KERNEL_PHYSMAP_BASE - 1u) == 0u);
    assert(to_phys(0x1000u) == 0u);
    assert(to_phys(UINT64_MAX) == 0u);
}

int main(void) {
    g_fw = aligned_alloc(PAGE, FW_BYTES);
    assert(g_fw);
    static const wasmos_test_void_case_t cases[] = {
        WASMOS_TEST_CASE(test_device_page_zero_is_mapped_when_absent),
        WASMOS_TEST_CASE(test_device_physical_zero_is_refused),
        WASMOS_TEST_CASE(test_device_unaligned_range_maps_its_page),
        WASMOS_TEST_CASE(test_device_range_straddling_a_page_maps_both),
        WASMOS_TEST_CASE(test_device_ram_is_refused),
        WASMOS_TEST_CASE(test_device_range_past_the_span_is_refused),
        WASMOS_TEST_CASE(test_device_repeated_call_maps_nothing_new),
        WASMOS_TEST_CASE(test_device_table_failure_answers_zero),
        WASMOS_TEST_CASE(test_firmware_page_zero_is_mapped_when_absent),
        WASMOS_TEST_CASE(test_firmware_present_pages_are_left_alone),
        WASMOS_TEST_CASE(test_firmware_bad_ranges_are_refused),
        WASMOS_TEST_CASE(test_firmware_table_is_mapped_to_its_length),
        WASMOS_TEST_CASE(test_firmware_table_short_or_absent_is_refused),
        WASMOS_TEST_CASE(test_firmware_table_at_the_maximum_length_is_mapped),
        WASMOS_TEST_CASE(test_firmware_table_past_the_maximum_length_is_refused),
        WASMOS_TEST_CASE(test_firmware_table_corrupt_length_maps_no_body),
        WASMOS_TEST_CASE(test_virt_to_phys_converts_the_physmap_and_the_image),
        WASMOS_TEST_CASE(test_virt_to_phys_refuses_every_other_kernel_span),
    };
    (void)wasmos_test_run_all_void(cases, (int)(sizeof(cases) / sizeof(cases[0])));
    free(g_fw);
    free(g_leaves);
    printf("test_kernel_span_maps: ok\n");
    return 0;
}
