/* efi_runtime_map.h - the virtual map the loader hands SetVirtualAddressMap
 * for the firmware clock (Kconfig WASMOS_RTC_EFI, aarch64).
 *
 * Every EFI_MEMORY_RUNTIME region is named in the kernel's EFI runtime span,
 * at KERNEL_EFI_RUNTIME_VA + PhysicalStart (the aarch64 vm_layout.h). The
 * kernel maps each region there itself, by its type (efi_rtc_init): runtime
 * code read/write/execute until the EFI Memory Attributes Table is read
 * (TODO(#1326) in efi_rtc.c), runtime data read/write and never executable,
 * device registers Device-nGnRE. Header-only and free of firmware calls, so the decision is
 * reachable from a host test (tests/unit/test_efi_runtime_map.c). */
#ifndef WASMOS_BOOT_EFI_RUNTIME_MAP_H
#define WASMOS_BOOT_EFI_RUNTIME_MAP_H

#include "uefi.h"

#include "arch/aarch64/vm_layout.h"

/* Whether the runtime region `d` fits the EFI runtime span: it ends, without
 * wrapping, at or below KERNEL_EFI_RUNTIME_BYTES. */
static inline int efi_runtime_region_reachable(const EFI_MEMORY_DESCRIPTOR* d) {
    UINT64 end = d->PhysicalStart + d->NumberOfPages * 0x1000ULL;
    return d->NumberOfPages <= (KERNEL_EFI_RUNTIME_BYTES >> 12) && end >= d->PhysicalStart &&
           end <= KERNEL_EFI_RUNTIME_BYTES;
}

/* Gives every runtime region of `map` (desc_size apart, map_bytes long) its
 * EFI-runtime-span VirtualStart. Returns 1 when every region fits, or 0 with
 * the map unchanged when one does not: SetVirtualAddressMap must then not be
 * called. */
static inline int efi_runtime_map_assign(UINT8* map, UINTN map_bytes, UINTN desc_size) {
    for (UINTN off = 0; off + desc_size <= map_bytes; off += desc_size) {
        const EFI_MEMORY_DESCRIPTOR* d = (const EFI_MEMORY_DESCRIPTOR*)(map + off);
        if ((d->Attribute & EFI_MEMORY_RUNTIME) != 0 && !efi_runtime_region_reachable(d)) {
            return 0;
        }
    }
    for (UINTN off = 0; off + desc_size <= map_bytes; off += desc_size) {
        EFI_MEMORY_DESCRIPTOR* d = (EFI_MEMORY_DESCRIPTOR*)(map + off);
        if ((d->Attribute & EFI_MEMORY_RUNTIME) != 0) {
            d->VirtualStart = KERNEL_EFI_RUNTIME_VA + d->PhysicalStart;
        }
    }
    return 1;
}

#endif
