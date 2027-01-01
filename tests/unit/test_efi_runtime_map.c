/* The virtual map the loader hands SetVirtualAddressMap for the firmware clock
 * (src/boot/efi_runtime_map.h): every runtime region at KERNEL_EFI_RUNTIME_VA
 * plus its physical address, where the kernel maps it by type.
 *
 * Regression: 2026-11-24-efi-runtime-code-in-device-gib -- a runtime-code
 * region below 1 GiB was named where the kernel mapped it Device-nGnRE and
 * never executable, so the first GetTime took an instruction abort. Its own
 * span, mapped by region type, names such a region like any other.
 * Regression: #714 -- the runtime regions are named in the EFI runtime span,
 * not in the kernel image's window, which maps only the image.
 * A refused map leaves every VirtualStart as it was, in the map copy that
 * reaches the kernel.
 *
 * The function is pure over the descriptor array, so every case builds a map,
 * calls it, and checks the verdict and each VirtualStart. Descriptors are laid
 * out with a stride larger than sizeof(EFI_MEMORY_DESCRIPTOR), as firmware
 * reports, so a function that indexed by sizeof would read the padding. */

#include <assert.h>
#include <stdio.h>
#include <string.h>

#include "test_shuffle.h"

#include "efi_runtime_map.h"

#define STRIDE 48u
#define GIB 0x40000000ULL

static UINT8 g_map[8 * STRIDE];
static UINTN g_count;

static void map_reset(void) {
    memset(g_map, 0xA5, sizeof(g_map));
    g_count = 0;
}

static void map_add(UINT32 type, UINT64 phys, UINT64 pages, int runtime) {
    EFI_MEMORY_DESCRIPTOR d;
    memset(&d, 0, sizeof(d));
    d.Type = type;
    d.PhysicalStart = phys;
    d.NumberOfPages = pages;
    d.Attribute = runtime ? EFI_MEMORY_RUNTIME : 0;
    memcpy(g_map + g_count * STRIDE, &d, sizeof(d));
    ++g_count;
}

static UINT64 virt(UINTN i) {
    EFI_MEMORY_DESCRIPTOR d;
    memcpy(&d, g_map + i * STRIDE, sizeof(d));
    return d.VirtualStart;
}

static int assign(void) {
    return efi_runtime_map_assign(g_map, g_count * STRIDE, STRIDE);
}

static void test_ram_code_and_data_are_named_in_the_runtime_span(void) {
    map_reset();
    map_add(EFI_RUNTIME_SERVICES_CODE, 0x5F000000ULL, 16, 1);
    map_add(EFI_RUNTIME_SERVICES_DATA, 0x5F100000ULL, 8, 1);
    assert(assign() == 1);
    assert(virt(0) == KERNEL_EFI_RUNTIME_VA + 0x5F000000ULL);
    assert(virt(1) == KERNEL_EFI_RUNTIME_VA + 0x5F100000ULL);
}

static void test_runtime_mmio_is_named(void) {
    /* The PL031 and the flash are device registers; the kernel maps them
     * Device-nGnRE by their type. */
    map_reset();
    map_add(EFI_MEMORY_MAPPED_IO, 0x09010000ULL, 1, 1);
    map_add(EFI_MEMORY_MAPPED_IO, 0x04000000ULL, 0x1000, 1);
    map_add(EFI_RUNTIME_SERVICES_CODE, 0x5F000000ULL, 16, 1);
    assert(assign() == 1);
    assert(virt(0) == KERNEL_EFI_RUNTIME_VA + 0x09010000ULL);
    assert(virt(1) == KERNEL_EFI_RUNTIME_VA + 0x04000000ULL);
}

static void test_runtime_code_and_data_below_one_gib_are_named(void) {
    map_reset();
    map_add(EFI_RUNTIME_SERVICES_CODE, 0x0E000000ULL, 16, 1);
    map_add(EFI_RUNTIME_SERVICES_DATA, GIB - 0x1000ULL, 2, 1);
    assert(assign() == 1);
    assert(virt(0) == KERNEL_EFI_RUNTIME_VA + 0x0E000000ULL);
    assert(virt(1) == KERNEL_EFI_RUNTIME_VA + GIB - 0x1000ULL);
}

static void test_a_region_ending_at_the_span_end_is_named(void) {
    map_reset();
    map_add(EFI_RUNTIME_SERVICES_DATA, KERNEL_EFI_RUNTIME_BYTES - 0x2000ULL, 2, 1);
    assert(assign() == 1);
    assert(virt(0) == KERNEL_EFI_RUNTIME_VA + KERNEL_EFI_RUNTIME_BYTES - 0x2000ULL);
}

static void test_a_region_past_the_span_is_refused(void) {
    map_reset();
    map_add(EFI_RUNTIME_SERVICES_CODE, KERNEL_EFI_RUNTIME_BYTES - 0x1000ULL, 2, 1);
    assert(assign() == 0);
}

static void test_a_wrapping_region_is_refused(void) {
    map_reset();
    map_add(EFI_RUNTIME_SERVICES_CODE, 0x5F000000ULL, 0x000FFFFFFFFFFFFFULL, 1);
    assert(assign() == 0);
}

static void test_a_refused_map_is_left_unchanged(void) {
    map_reset();
    map_add(EFI_RUNTIME_SERVICES_CODE, 0x5F000000ULL, 16, 1);
    map_add(EFI_RUNTIME_SERVICES_CODE, KERNEL_EFI_RUNTIME_BYTES, 16, 1);
    assert(assign() == 0);
    assert(virt(0) == 0);
    assert(virt(1) == 0);
}

static void test_regions_without_the_runtime_bit_are_ignored(void) {
    map_reset();
    map_add(EFI_RUNTIME_SERVICES_CODE, KERNEL_EFI_RUNTIME_BYTES, 16, 0);
    map_add(7u, 8 * GIB, 16, 0);
    map_add(EFI_RUNTIME_SERVICES_CODE, 0x5F000000ULL, 16, 1);
    assert(assign() == 1);
    assert(virt(0) == 0);
    assert(virt(1) == 0);
    assert(virt(2) == KERNEL_EFI_RUNTIME_VA + 0x5F000000ULL);
}

int main(void) {
    static const wasmos_test_void_case_t cases[] = {
        WASMOS_TEST_CASE(test_ram_code_and_data_are_named_in_the_runtime_span),
        WASMOS_TEST_CASE(test_runtime_mmio_is_named),
        WASMOS_TEST_CASE(test_runtime_code_and_data_below_one_gib_are_named),
        WASMOS_TEST_CASE(test_a_region_ending_at_the_span_end_is_named),
        WASMOS_TEST_CASE(test_a_region_past_the_span_is_refused),
        WASMOS_TEST_CASE(test_a_wrapping_region_is_refused),
        WASMOS_TEST_CASE(test_a_refused_map_is_left_unchanged),
        WASMOS_TEST_CASE(test_regions_without_the_runtime_bit_are_ignored),
    };
    (void)wasmos_test_run_all_void(cases, (int)(sizeof(cases) / sizeof(cases[0])));
    printf("test_efi_runtime_map: ok\n");
    return 0;
}
