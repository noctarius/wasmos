/* firmware_table.h - kernel reads of firmware-owned memory: the ACPI tables
 * and the RSDP (docs/architecture/06-memory-management.md, Address Space
 * Layout).
 *
 * Firmware tables are read at their physmap address, phys_to_virt(phys). The
 * physmap maps every RAM type the memory map reports, the ACPI reclaim and
 * NVS types the tables normally live in included. A page the physmap does not
 * map -- a table the firmware placed in memory it types as reserved -- is
 * mapped there on first use, read-only and never executable, and stays
 * mapped. */
#ifndef WASMOS_FIRMWARE_TABLE_H
#define WASMOS_FIRMWARE_TABLE_H

#include <stdint.h>

/* Kernel pointer to the `bytes` bytes of firmware memory at `phys`, every page
 * of them mapped, or 0 for an empty or wrapping range, one past
 * KERNEL_PHYSMAP_BYTES, or a page table that could not be allocated. Valid
 * once paging_init has built the physmap; safe to call from any CPU. */
const void* firmware_map(uint64_t phys, uint64_t bytes);

/* firmware_map for the ACPI system description table at `phys` (ACPI 6.5,
 * 5.2.6): its 36-byte header first, then the length the header gives. 0 for
 * physical address 0, a length shorter than the header, or a range
 * firmware_map refuses. */
const void* firmware_table_map(uint64_t phys);

#endif
