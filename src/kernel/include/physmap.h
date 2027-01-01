/* physmap.h - the kernel's map of all RAM (doc 06, Address Space Layout).
 *
 * Every RAM frame the firmware memory map reports is mapped read/write and
 * never executable at KERNEL_PHYSMAP_BASE + phys (arch/vm_layout.h), under
 * every root. paging_init builds it; before paging_init returns, these helpers
 * name addresses that are not mapped yet. A frame from the frame allocator is
 * reached through phys_to_virt whatever its address: no allocation needs a
 * ceiling for the kernel to reach it. Device memory is not in the physmap. */
#ifndef WASMOS_PHYSMAP_H
#define WASMOS_PHYSMAP_H

#include <stdint.h>
#include "arch/vm_layout.h"

/* Kernel pointer to physical address `phys`, which must be RAM below
 * KERNEL_PHYSMAP_BYTES. */
static inline void* phys_to_virt(uint64_t phys) {
    return (void*)(uintptr_t)(KERNEL_PHYSMAP_BASE + phys);
}

/* Whether `virt` lies inside the physmap. */
static inline int virt_is_physmap(uint64_t virt) {
    return virt >= KERNEL_PHYSMAP_BASE && virt - KERNEL_PHYSMAP_BASE < KERNEL_PHYSMAP_BYTES;
}

/* Physical address of the physmap pointer `virt` (phys_to_virt's inverse).
 * Valid only for an address inside the physmap. */
static inline uint64_t virt_to_phys(const void* virt) {
    return (uint64_t)(uintptr_t)virt - KERNEL_PHYSMAP_BASE;
}

/* Physical address behind a kernel pointer into the physmap, or into the
 * kernel image [image_start, image_end] (linker.ld's __kernel_start and
 * __kernel_end, at KERNEL_HIGHER_HALF_BASE + the load address; image_end, one
 * past the image, converts too), or 0 for any other address. The kernel's
 * other spans -- device, EFI runtime, MMIO, the linear-memory window -- have no
 * fixed offset to a physical address, and nothing but the image is mapped at
 * KERNEL_HIGHER_HALF_BASE. The image bounds are parameters so a host test can
 * supply them; kernel code calls kernel_virt_to_phys. */
static inline uint64_t kernel_virt_to_phys_in(uint64_t virt, uint64_t image_start,
                                              uint64_t image_end) {
    if (virt_is_physmap(virt)) {
        return virt - KERNEL_PHYSMAP_BASE;
    }
    if (virt >= image_start && virt <= image_end && virt >= KERNEL_HIGHER_HALF_BASE) {
        return virt - KERNEL_HIGHER_HALF_BASE;
    }
    return 0;
}

/* kernel_virt_to_phys_in over the running kernel's own image (physmem.c). */
uint64_t kernel_virt_to_phys(uint64_t virt);

/* Lowest VA of the kernel range every root maps identically from the start:
 * the physmap and, above it, the kernel image. An address at or above
 * this (a kernel stack, a slab object, a kernel static) stays valid across a
 * root switch. The WARP linear-memory window below it is shared too but
 * reaches a user root lazily (paging_sync_linmem_window). */
#define KERNEL_SHARED_VA_MIN KERNEL_PHYSMAP_BASE

#endif /* WASMOS_PHYSMAP_H */
