/* vm_layout.h - aarch64 kernel virtual-address layout. Included only through
 * arch/vm_layout.h.
 *
 * TCR_EL1 selects 48-bit VAs with the 4 KiB granule in both halves
 * (T0SZ = T1SZ = 16), so translation has four levels and the level indices are
 * the x86_64 PML4/PDPT/PD/PT indices: TTBR0 slot 0 is the low identity slot,
 * slot 1 the user slot (USER_VA_MIN), the kernel image and its window live in
 * TTBR1 slot 511, whose level-1 table maps 1 GiB per entry, and the physmap in
 * TTBR1 slot 510. The TTBR1 tables are
 * shared by every address space; a user root is a TTBR0 table only, so
 * nothing here is copied into a child root. The values are tied to entry.S
 * (which builds the direct map) and linker.ld (which repeats
 * KERNEL_HIGHER_HALF_BASE). */
#pragma once

/* Base of the kernel image's window: physical [0, KERNEL_HIGHER_HALF_WINDOW_BYTES)
 * mapped at this base, the kernel linked at the base plus its load address.
 * The window starts at physical 0 because QEMU virt's RAM does not: devices
 * occupy the first GiB (KERNEL_DIRECT_MAP_DEVICE_BYTES), which the platform
 * code reaches here, and RAM begins at 0x40000000. A RAM frame is reached
 * through the physmap (physmap.h), never as `phys | KERNEL_HIGHER_HALF_BASE`. */
#define KERNEL_HIGHER_HALF_BASE 0xFFFFFF8000000000ULL
/* Size of the image window: physical [0, 4 GiB) as four level-1 entries, the
 * first a Device-nGnRE block, the other three Normal write-back. */
#define KERNEL_HIGHER_HALF_WINDOW_BYTES (4ULL * 1024ULL * 1024ULL * 1024ULL)
/* The Device-nGnRE head of the direct map, physical [0, 1 GiB): never
 * executable and faulting an unaligned access (paging_init, entry.S). Only
 * device registers are reached through it. */
#define KERNEL_DIRECT_MAP_DEVICE_BYTES (1ULL * 1024ULL * 1024ULL * 1024ULL)
/* entry.S builds the whole image window before kmain, so the window that is
 * valid before the physmap exists is the full one. */
#define KERNEL_BOOTSTRAP_WINDOW_BYTES KERNEL_HIGHER_HALF_WINDOW_BYTES
/* entry.S identity-maps physical [0, 4 GiB) in TTBR0 slot 0. Everything the
 * kernel reads before paging_init through a physical pointer -- boot_info, the
 * memory map -- lies below this (the loader allocates it there,
 * efi_loader_alloc.h). */
#define KERNEL_BOOT_IDENTITY_BYTES (4ULL * 1024ULL * 1024ULL * 1024ULL)

/* The physmap: every RAM frame `p` the firmware memory map reports is mapped
 * at KERNEL_PHYSMAP_BASE + p, Normal write-back, read/write and never
 * executable, in TTBR1 level-0 slot KERNEL_PHYSMAP_TOP_INDEX (doc 06, Address
 * Space Layout). paging_init builds it from the memory map with 4 KiB pages
 * only, so unmapping one page (a stack guard) never splits a live block, which
 * break-before-make would leave faulting for every CPU using the rest of it.
 * Device memory stays unmapped. TTBR1 is shared, so every address space sees
 * it. Physical addresses up to KERNEL_PHYSMAP_BYTES fit. */
#define KERNEL_PHYSMAP_TOP_INDEX 510u
#define KERNEL_PHYSMAP_BASE 0xFFFFFF0000000000ULL
#define KERNEL_PHYSMAP_BYTES (1ULL << 39)

/* Kernel VA where framebuffer_map_higher_half maps the GOP aperture (base +
 * 256 GiB), and the span above it where device_window_map maps driver register
 * windows. Supervisor-only; the device span is mapped Device-nGnRE. */
#define KERNEL_MMIO_FB_VA 0xFFFFFFC000000000ULL
#define KERNEL_MMIO_DEVICE_VA 0xFFFFFFC020000000ULL
#define KERNEL_MMIO_DEVICE_BYTES (512ULL * 1024ULL * 1024ULL)
/* Kernel VA span above the device windows where pci_cfg_aarch64.c maps the
 * ECAM window, one bus (1 MiB) at a time: 256 buses. Device-nGnRE,
 * supervisor-only. */
#define KERNEL_ECAM_VA 0xFFFFFFC040000000ULL
#define KERNEL_ECAM_BYTES (256ULL * 1024ULL * 1024ULL)

/* Per-app linear-memory kernel-VA window: TTBR1 level-0 entries [256, 510),
 * the whole kernel half below the physmap's entry 510, in 2 GiB slots
 * (65024). Each slot backs one WASM process's linear memory, reserved once and
 * committed on demand (linmem_slots.h). The TTBR1 tables are shared by every
 * address space, so a table made here as a slot is first used is seen from
 * all of them. Supervisor-only. */
#define WARP_LINMEM_TOP_INDEX 256u
#define WARP_LINMEM_TOP_COUNT 254u
#define WARP_LINMEM_VA_BASE 0xFFFF800000000000ULL
#define WARP_LINMEM_VA_BYTES ((WARP_LINMEM_TOP_COUNT * 1ULL) << 39)
#define WARP_LINMEM_VA_STRIDE (2ULL * 1024ULL * 1024ULL * 1024ULL)
