/* firmware_table.c - kernel reads of firmware-owned memory. See
 * firmware_table.h for the contract. */
#include "firmware_table.h"

#include "memory.h"
#include "paging.h"
#include "physmap.h"
#include "sync/spinlock.h"

#define FIRMWARE_PAGE 0x1000ULL
/* An ACPI system description table header: signature, length, revision,
 * checksum, OEM fields (ACPI 6.5, 5.2.6). */
#define ACPI_SDT_HEADER_BYTES 36u
#define ACPI_SDT_LENGTH_OFFSET 4u

/* Serialises the check-then-map of each page, so two CPUs mapping the same
 * absent page do not both install it. */
static ksync_spinlock_t g_firmware_map_lock;

#ifdef WASMOS_PHYSMEM_TEST_SEAMS
/* The host test's stand-in for the physmap (tests/unit/test_kernel_span_maps.c). */
void* physmem_test_phys_ptr(uint64_t phys);
#endif

/* Kernel pointer to firmware memory at `phys` once its pages are mapped: its
 * physmap address. */
static const void* firmware_ptr(uint64_t phys) {
#ifdef WASMOS_PHYSMEM_TEST_SEAMS
    return physmem_test_phys_ptr(phys);
#else
    return phys_to_virt(phys);
#endif
}

const void* firmware_map(uint64_t phys, uint64_t bytes) {
    uint64_t end = phys + bytes;
    if (bytes == 0u || end < phys || end > KERNEL_PHYSMAP_BYTES) {
        return 0;
    }
    uint64_t root = paging_get_root_table();
    ksync_spinlock_lock(&g_firmware_map_lock);
    for (uint64_t page = phys & ~(FIRMWARE_PAGE - 1u); page < end; page += FIRMWARE_PAGE) {
        uint64_t va = KERNEL_PHYSMAP_BASE + page;
        /* Presence, not the translated address: physical page 0 translates
         * to 0, which is also the walk's answer for an absent page. Every
         * root shares the physmap's tables (paging_create_address_space), so
         * the live root's walk answers for the kernel root too. */
        uint32_t access = 0;
        (void)paging_virt_to_phys_access(va, &access);
        if (access != 0u) {
            continue;
        }
        /* TODO(#1349): the page is mapped as Normal memory whatever the memory
         * map types it, so a bad firmware pointer gives an MMIO page a
         * read-only Normal alias that speculative reads may touch. */
        if (paging_map_4k_in_root(root, va, page, MEM_REGION_FLAG_READ) != 0) {
            ksync_spinlock_unlock(&g_firmware_map_lock);
            return 0;
        }
    }
    ksync_spinlock_unlock(&g_firmware_map_lock);
    return firmware_ptr(phys);
}

const void* firmware_table_map(uint64_t phys) {
    if (phys == 0u) {
        return 0;
    }
    const uint8_t* header = (const uint8_t*)firmware_map(phys, ACPI_SDT_HEADER_BYTES);
    if (!header) {
        return 0;
    }
    uint32_t length;
    __builtin_memcpy(&length, header + ACPI_SDT_LENGTH_OFFSET, sizeof(length));
    if (length < ACPI_SDT_HEADER_BYTES || length > FIRMWARE_TABLE_MAX_BYTES) {
        return 0;
    }
    return firmware_map(phys, length);
}
