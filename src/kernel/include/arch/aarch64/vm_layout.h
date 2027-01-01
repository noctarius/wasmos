/* vm_layout.h - aarch64 kernel virtual-address layout. Included only through
 * arch/vm_layout.h.
 *
 * TCR_EL1 selects 48-bit VAs with the 4 KiB granule in both halves
 * (T0SZ = T1SZ = 16), so translation has four levels and the level indices are
 * the x86_64 PML4/PDPT/PD/PT indices: TTBR0 slot 0 is the low identity slot,
 * slot 1 the user slot (USER_VA_MIN), the kernel image, the EFI runtime
 * regions, the platform devices, the framebuffer and the driver device windows
 * live in TTBR1 slot 511, whose level-1 table maps 1 GiB per entry, and the
 * physmap in TTBR1 slot 510. The TTBR1 tables are shared by every address
 * space; a user root is a TTBR0 table only, so nothing here is copied into a
 * child root. The values are tied to entry.S (which builds the bootstrap
 * window) and linker.ld (which repeats KERNEL_HIGHER_HALF_BASE). */
#pragma once

/* The kernel's link base: the kernel is linked at this base plus its physical
 * load address (linker.ld, in QEMU virt's RAM from 1 GiB). paging_init maps the
 * kernel image here, and nothing else: 4 KiB pages whose permissions follow the
 * image's sections (.text read/execute, .rodata read-only, .data, .bss and the
 * boot stack read/write and never executable; linker.ld names their bounds).
 * The image must lie below KERNEL_EFI_RUNTIME_VA - KERNEL_HIGHER_HALF_BASE
 * (64 GiB) physical. A RAM frame is reached through the physmap (physmap.h),
 * never as `phys | KERNEL_HIGHER_HALF_BASE`. */
#define KERNEL_HIGHER_HALF_BASE 0xFFFFFF8000000000ULL
/* entry.S's bootstrap window, valid only until paging_init switches TTBR1:
 * physical [0, 4 GiB) at KERNEL_HIGHER_HALF_BASE as four level-1 blocks, the
 * first Device-nGnRE (KERNEL_BOOTSTRAP_DEVICE_BYTES: QEMU virt's devices,
 * where the console UART is reached until then, platform_aarch64.c), the other
 * three Normal write-back. Anything that dereferences a frame before the
 * physmap exists -- the frame allocator's own tables in pfa_init, the
 * physmap's own tables in paging_init -- allocates below this, and the
 * allocator's tables move to the physmap once paging_init has built it
 * (pfa_tables_to_physmap). */
#define KERNEL_BOOTSTRAP_WINDOW_BYTES (4ULL * 1024ULL * 1024ULL * 1024ULL)
#define KERNEL_BOOTSTRAP_DEVICE_BYTES (1ULL * 1024ULL * 1024ULL * 1024ULL)
/* entry.S identity-maps physical [0, 4 GiB) in TTBR0 slot 0. Everything the
 * kernel reads before paging_init through a physical pointer -- boot_info, the
 * memory map -- lies below this (the loader allocates it there,
 * efi_loader_alloc.h). */
#define KERNEL_BOOT_IDENTITY_BYTES (4ULL * 1024ULL * 1024ULL * 1024ULL)

/* The EFI runtime regions (Kconfig WASMOS_RTC_EFI): the loader names each
 * EFI_MEMORY_RUNTIME region at KERNEL_EFI_RUNTIME_VA + its physical address in
 * SetVirtualAddressMap (src/boot/efi_runtime_map.h), so a region must end below
 * KERNEL_EFI_RUNTIME_BYTES, and efi_rtc_init maps each there by its memory type
 * before the first call: runtime code read/write/execute (the EFI Memory
 * Attributes Table is not read, TODO(#1326) in efi_rtc.c), runtime data
 * read/write and never executable, memory-mapped I/O Device-nGnRE
 * (docs/architecture/04-boot-and-handoff.md). Level-1 entries 64..127 of TTBR1 slot 511.
 * Supervisor-only. */
#define KERNEL_EFI_RUNTIME_VA 0xFFFFFF9000000000ULL
#define KERNEL_EFI_RUNTIME_BYTES (64ULL * 1024ULL * 1024ULL * 1024ULL)
/* The platform devices the kernel drives itself -- GIC distributor, CPU
 * interface and redistributors, ITS, GICv2m frame, console UART, diagnosis
 * doorbell -- are mapped on demand at KERNEL_DEVICE_MAP_VA + their physical
 * address (kernel_device_map, arch/aarch64/device_map.h): Device-nGnRE,
 * read/write, never executable, never unmapped. A device must end below
 * KERNEL_DEVICE_MAP_BYTES. Level-1 entries 128..255 of TTBR1 slot 511. */
#define KERNEL_DEVICE_MAP_VA 0xFFFFFFA000000000ULL
#define KERNEL_DEVICE_MAP_BYTES (128ULL * 1024ULL * 1024ULL * 1024ULL)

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
/* The page above the ECAM span where mmio_write32_phys maps one register at a
 * time (mmio.c). Device-nGnRE, supervisor-only. */
#define KERNEL_MMIO_SCRATCH_VA 0xFFFFFFC050000000ULL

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
