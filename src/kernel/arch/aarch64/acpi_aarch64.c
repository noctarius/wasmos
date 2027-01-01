/* acpi_aarch64.c - XSDT walk over the firmware's ACPI tables. The tables are
 * read through firmware_table_map; the RSDP itself is the kernel's shadow copy
 * (see kernel_boot_build_bootinfo_shadow), already a kernel pointer. */
#include "acpi_aarch64.h"

#include "firmware_table.h"

static const uint8_t* g_rsdp;
static uint32_t g_rsdp_length;

/* RSDP 2.0 layout (ACPI 6.5, 5.2.5.3): revision at 15, XsdtAddress at 24. */
#define RSDP_REVISION_OFFSET 15u
#define RSDP_XSDT_OFFSET 24u
#define RSDP_V2_LENGTH 36u

void acpi_init(const boot_info_t* boot_info) {
    if (!boot_info || !boot_info->rsdp || boot_info->rsdp_length < RSDP_V2_LENGTH) {
        return;
    }
    g_rsdp = (const uint8_t*)boot_info->rsdp;
    g_rsdp_length = boot_info->rsdp_length;
}

const acpi_sdt_header_t* acpi_find_table(const char signature[4]) {
    if (!g_rsdp || g_rsdp[RSDP_REVISION_OFFSET] < 2u) {
        return 0;
    }
    uint64_t xsdt_phys;
    __builtin_memcpy(&xsdt_phys, g_rsdp + RSDP_XSDT_OFFSET, sizeof(xsdt_phys));
    const acpi_sdt_header_t* xsdt = (const acpi_sdt_header_t*)firmware_table_map(xsdt_phys);
    if (!xsdt || xsdt->length < sizeof(*xsdt)) {
        return 0;
    }
    uint32_t count = (uint32_t)((xsdt->length - sizeof(*xsdt)) / 8u);
    const uint8_t* entries = (const uint8_t*)xsdt + sizeof(*xsdt);
    for (uint32_t i = 0; i < count; ++i) {
        uint64_t table_phys;
        __builtin_memcpy(&table_phys, entries + (uint64_t)i * 8u, sizeof(table_phys));
        const acpi_sdt_header_t* head =
            (const acpi_sdt_header_t*)firmware_map(table_phys, sizeof(*head));
        if (head && __builtin_memcmp(head->signature, signature, 4) == 0) {
            return (const acpi_sdt_header_t*)firmware_table_map(table_phys);
        }
    }
    return 0;
}

const acpi_sdt_header_t* acpi_madt(void) {
    return acpi_find_table("APIC");
}

int acpi_madt_gic(acpi_gic_t* out) {
    return acpi_parse_madt_gic(acpi_madt(), out);
}

int acpi_fadt_psci_conduit(void) {
    return acpi_parse_fadt_psci(acpi_find_table("FACP"));
}
