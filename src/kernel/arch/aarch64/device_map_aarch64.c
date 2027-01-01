/* device_map_aarch64.c - kernel mappings of the aarch64 platform devices. See
 * arch/aarch64/device_map.h for the contract. */
#include "arch/aarch64/device_map.h"

#include "memory.h"
#include "paging.h"
#include "physmem.h"
#include "sync/spinlock.h"

#define DEVICE_MAP_PAGE 0x1000ULL

/* Serialises the check-then-map of each page, so two CPUs mapping the same
 * absent page do not both install it: the second install would replace a
 * live entry by break-before-make under the first CPU's accesses. */
static ksync_spinlock_t g_device_map_lock;

uintptr_t kernel_device_map(uint64_t phys, uint64_t bytes) {
    uint64_t end = phys + bytes;
    if (phys == 0u || bytes == 0u || end < phys || end > KERNEL_DEVICE_MAP_BYTES ||
        pfa_range_overlaps_ram(phys, bytes)) {
        return 0;
    }
    uint64_t root = paging_get_root_table();
    uint64_t flags = MEM_REGION_FLAG_READ | MEM_REGION_FLAG_WRITE | MEM_REGION_FLAG_DEVICE;
    ksync_spinlock_lock(&g_device_map_lock);
    for (uint64_t page = phys & ~(DEVICE_MAP_PAGE - 1u); page < end; page += DEVICE_MAP_PAGE) {
        uint64_t va = KERNEL_DEVICE_MAP_VA + page;
        /* Presence, not the translated address: physical page 0 translates
         * to 0, which is also the walk's answer for an absent page. The span
         * lives in TTBR1, shared by every root, so the live root's walk
         * answers for the kernel root too. */
        uint32_t access = 0;
        (void)paging_virt_to_phys_access(va, &access);
        if (access != 0u) {
            continue;
        }
        if (paging_map_4k_in_root(root, va, page, flags) != 0) {
            ksync_spinlock_unlock(&g_device_map_lock);
            return 0;
        }
    }
    ksync_spinlock_unlock(&g_device_map_lock);
    return (uintptr_t)(KERNEL_DEVICE_MAP_VA + phys);
}
