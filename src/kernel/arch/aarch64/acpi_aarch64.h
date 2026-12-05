/* acpi_aarch64.h - ACPI table lookup for the aarch64 platform code: the MCFG
 * (PCI configuration space), the MADT (GIC distributor, redistributors, ITS,
 * CPUs) and the FADT (PSCI conduit). Private to arch/aarch64. */
#pragma once

#include <stdint.h>

#include "boot.h"

/* Header every ACPI system description table starts with (ACPI 6.5, 5.2.6). */
typedef struct {
    char signature[4];
    uint32_t length;
    uint8_t revision;
    uint8_t checksum;
    char oem_id[6];
    char oem_table_id[8];
    uint32_t oem_revision;
    uint32_t creator_id;
    uint32_t creator_revision;
} __attribute__((packed)) acpi_sdt_header_t;

/* Record the RSDP from boot_info (the kernel's shadow copy). Called once from
 * irq_late_init, before any table is looked up. */
void acpi_init(const boot_info_t* boot_info);

/* The first table with `signature` listed in the XSDT, through the kernel
 * direct map, or 0 when there is no RSDP, no XSDT or no such table. */
const acpi_sdt_header_t* acpi_find_table(const char signature[4]);

/* The GIC the MADT describes (ACPI 6.5, 5.2.12.15-18), as physical addresses:
 * the distributor and the ITS (0 when the MADT lists none), and how the
 * redistributors are described -- by GICR discovery ranges, or, when there are
 * none, by each CPU's GICC entry naming its own frame. The redistributors
 * themselves are looked up per CPU (acpi_madt_gicr_range,
 * acpi_madt_gicc_redistributor). */
typedef struct {
    uint64_t gicd;
    uint64_t its;
    uint32_t gicr_ranges;
    uint32_t gicc_redistributors;
} acpi_gic_t;

/* Fill *out from the firmware's MADT. Returns 0, or -1 when there is no MADT or
 * it names no GIC distributor (*out is then untouched). */
int acpi_madt_gic(acpi_gic_t* out);

/* The same decoding over a MADT already in memory (acpi_tables_aarch64.c). */
int acpi_parse_madt_gic(const acpi_sdt_header_t* madt, acpi_gic_t* out);

/* The firmware's MADT itself, through the direct map, or 0. Tables are never
 * freed, so the pointer stays valid. */
const acpi_sdt_header_t* acpi_madt(void);

/* The `index`th GICR discovery range of the MADT: its physical base and length.
 * Returns 0, or -1 when there are fewer ranges. */
int acpi_madt_gicr_range(const acpi_sdt_header_t* madt, uint32_t index, uint64_t* out_base,
                         uint64_t* out_bytes);

/* The redistributor frame the GICC entry for the CPU with affinity `mpidr`
 * names. Returns 0, or -1 when no GICC matches or it names none. */
int acpi_madt_gicc_redistributor(const acpi_sdt_header_t* madt, uint64_t mpidr, uint64_t* out_base);

/* The conduit PSCI calls take, from the FADT's ARM boot architecture flags
 * (ACPI 6.5, 5.2.9.4). */
#define ACPI_PSCI_SMC 0
#define ACPI_PSCI_HVC 1

/* ACPI_PSCI_SMC or ACPI_PSCI_HVC, or -1 when there is no FADT, it predates the
 * ARM boot flags, or it does not declare PSCI. */
int acpi_fadt_psci_conduit(void);

/* The same decoding over a FADT already in memory (acpi_tables_aarch64.c). */
int acpi_parse_fadt_psci(const acpi_sdt_header_t* fadt);
