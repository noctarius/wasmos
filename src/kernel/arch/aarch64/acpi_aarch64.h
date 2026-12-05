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

/* The GIC the MADT describes (ACPI 6.5, 5.2.12.15-18), as physical addresses.
 * gicr_bytes is the length of the first GICR discovery range, or 0 when the
 * MADT names none -- each CPU's GICC entry then carries its own redistributor,
 * and gicr is the lowest of those. its is 0 when the MADT lists no ITS. */
typedef struct {
    uint64_t gicd;
    uint64_t gicr;
    uint64_t gicr_bytes;
    uint64_t its;
} acpi_gic_t;

/* Fill *out from the firmware's MADT. Returns 0, or -1 when there is no MADT or
 * it names no GIC distributor (*out is then untouched). */
int acpi_madt_gic(acpi_gic_t* out);

/* The same decoding over a MADT already in memory (acpi_tables_aarch64.c). */
int acpi_parse_madt_gic(const acpi_sdt_header_t* madt, acpi_gic_t* out);

/* The conduit PSCI calls take, from the FADT's ARM boot architecture flags
 * (ACPI 6.5, 5.2.9.4). */
#define ACPI_PSCI_SMC 0
#define ACPI_PSCI_HVC 1

/* ACPI_PSCI_SMC or ACPI_PSCI_HVC, or -1 when there is no FADT, it predates the
 * ARM boot flags, or it does not declare PSCI. */
int acpi_fadt_psci_conduit(void);

/* The same decoding over a FADT already in memory (acpi_tables_aarch64.c). */
int acpi_parse_fadt_psci(const acpi_sdt_header_t* fadt);
