/* device_map.h - kernel mappings of the aarch64 platform devices the kernel
 * drives itself: the GIC distributor, CPU interface and redistributors, the
 * ITS, the GICv2m frame, the console UART and the diagnosis doorbell.
 *
 * A device is mapped at KERNEL_DEVICE_MAP_VA + its physical address
 * (arch/aarch64/vm_layout.h), so mapping the same registers again, from any
 * CPU, answers the same VA and changes nothing. The mapping is Device-nGnRE,
 * read/write, supervisor-only and never executable, and it is never removed:
 * these devices serve the kernel for its whole lifetime. A driver's register
 * window is a device window instead (device_window.h). */
#ifndef WASMOS_ARCH_AARCH64_DEVICE_MAP_H
#define WASMOS_ARCH_AARCH64_DEVICE_MAP_H

#include <stdint.h>

#include "arch/vm_layout.h"

/* Map the pages covering [phys, phys + bytes) and return the kernel VA of
 * `phys`, or 0 when the range is empty, wraps, starts at physical 0, ends past
 * KERNEL_DEVICE_MAP_BYTES, overlaps system RAM (pfa_range_overlaps_ram) or a
 * page table could not be allocated. Pages already mapped are left as they
 * are, so a live mapping never goes through break-before-make. Valid once
 * paging_init has built the kernel's tables; safe to call from any CPU. */
uintptr_t kernel_device_map(uint64_t phys, uint64_t bytes);

/* The physical address of a VA kernel_device_map returned. */
static inline uint64_t kernel_device_phys(uintptr_t va) {
    return (uint64_t)va - KERNEL_DEVICE_MAP_VA;
}

#endif
