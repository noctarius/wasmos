/* vm_layout.h - x86_64 kernel virtual-address layout: the kernel image, the
 * physmap of all RAM, the kernel MMIO slot, and the WARP linear-memory window.
 * Included only through arch/vm_layout.h. The values are tied to the 4-level
 * page-table structure paging.c builds (PML4 slots 510 and 511, PDPT slots
 * 509/510 of slot 511) and to entry.S and linker.ld, which repeat
 * KERNEL_HIGHER_HALF_BASE. */
#pragma once

/* The kernel's link base: the kernel is linked at this base plus its physical
 * load address. paging_init maps the kernel image here, and nothing else, in
 * PML4[511]/PDPT[510], shared by every root: 4 KiB pages whose permissions
 * follow the image's sections (.text read/execute, .rodata read-only, .data,
 * .bss and the boot stack read/write and never executable; linker.ld names
 * their bounds). A frame is reached through the physmap (physmap.h), never as
 * `phys | KERNEL_HIGHER_HALF_BASE`. */
#define KERNEL_HIGHER_HALF_BASE 0xFFFFFFFF80000000ULL
/* Size of the higher-half alias entry.S builds before paging_init (32 2 MiB
 * pages in bootstrap_pd_high, read/write/execute). Only the kernel image is
 * reached through it; paging_init replaces it. Anything that dereferences a
 * frame before the physmap exists -- the frame allocator's own tables in
 * pfa_init -- allocates below this and moves to the physmap once paging_init
 * has built it (pfa_tables_to_physmap). */
#define KERNEL_BOOTSTRAP_WINDOW_BYTES (64ULL * 1024ULL * 1024ULL)
/* entry.S identity-maps physical [0, 4 GiB) until paging_init replaces its
 * tables. Everything the kernel reads before then through a physical pointer
 * -- boot_info, the memory map -- lies below this (the loader allocates it
 * there, efi_loader_alloc.h). */
#define KERNEL_BOOT_IDENTITY_BYTES (4ULL * 1024ULL * 1024ULL * 1024ULL)

/* The physmap: every RAM frame `p` the firmware memory map reports is mapped
 * at KERNEL_PHYSMAP_BASE + p, read/write and never executable, in PML4 slot
 * KERNEL_PHYSMAP_TOP_INDEX (doc 06, Address Space Layout). paging_init builds
 * it from the memory map with 2 MiB pages, and 4 KiB pages at a range's
 * unaligned edges; MMIO holes stay unmapped, so no access reaches a device
 * through it. Its page-directory-pointer table is copied into every root by
 * value. Physical addresses up to KERNEL_PHYSMAP_BYTES fit. */
#define KERNEL_PHYSMAP_TOP_INDEX 510u
#define KERNEL_PHYSMAP_BASE 0xFFFFFF0000000000ULL
#define KERNEL_PHYSMAP_BYTES (1ULL << 39)
/* PDPT slot inside the shared higher-half (PML4[511]) reserved for kernel MMIO
 * mappings.  paging_verify_user_root_impl permits this slot to be present in a user
 * root but does not descend into it, because its PD contents are device-specific. */
#define KERNEL_MMIO_PDPT_INDEX 509u
/* Kernel VA where framebuffer_map_higher_half maps the UEFI GOP aperture, inside the
 * KERNEL_MMIO_PDPT_INDEX slot.  Supervisor-only; the in-page offset of the GOP base is
 * re-added on top of this VA. */
#define KERNEL_MMIO_FB_VA 0xFFFFFFFF40000000ULL
/* Kernel VA span, in the upper half of the KERNEL_MMIO_PDPT_INDEX slot, where
 * device_window_map maps the memory-mapped register windows drivers are
 * granted. Supervisor-only and uncached; the lower half stays the
 * framebuffer's, and the slot's last 2 MiB hold the fixed kernel device pages
 * below. */
#define KERNEL_MMIO_DEVICE_VA 0xFFFFFFFF60000000ULL
#define KERNEL_MMIO_DEVICE_BYTES (510ULL * 1024ULL * 1024ULL)
/* Fixed supervisor-only device pages in the last 2 MiB of the
 * KERNEL_MMIO_PDPT_INDEX slot, one page each: the local APIC (lapic.c), the
 * I/O APIC (ioapic.c), and the scratch page mmio_write32_phys maps one
 * register into at a time (mmio.c). */
#define KERNEL_MMIO_LAPIC_VA 0xFFFFFFFF7FE00000ULL
#define KERNEL_MMIO_IOAPIC_VA 0xFFFFFFFF7FE01000ULL
#define KERNEL_MMIO_SCRATCH_VA 0xFFFFFFFF7FE02000ULL

/* Per-app linear-memory kernel-VA window: PML4 entries [256, 510), the whole
 * kernel half below the physmap's entry 510, in 2 GiB slots (65024). Each
 * slot backs one WASM process's linear memory, reserved once and committed on
 * demand (linmem_slots.h). The window's page-directory-pointer tables are made
 * in the kernel root as slots are first used and copied into a user root when
 * a walk or a kernel fault meets one missing there (paging.c), so a slot VA is
 * dereferenceable from every CR3 and no table is made before it is needed.
 * Isolation: supervisor-only (paging_map_4k_in_root refuses the USER bit
 * outside the user slot); ring-3 wasm reaches its linear memory through the
 * separate per-app user mapping at WARP_R3_LINMEM_BASE (PML4 slot 1). */
#define WARP_LINMEM_TOP_INDEX 256u
#define WARP_LINMEM_TOP_COUNT 254u
#define WARP_LINMEM_VA_BASE 0xFFFF800000000000ULL
#define WARP_LINMEM_VA_BYTES ((WARP_LINMEM_TOP_COUNT * 1ULL) << 39)
#define WARP_LINMEM_VA_STRIDE (2ULL * 1024ULL * 1024ULL * 1024ULL) /* 2 GiB / app */
