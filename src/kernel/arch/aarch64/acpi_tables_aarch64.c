/* acpi_tables_aarch64.c - decoding the ACPI tables the aarch64 platform code
 * reads: the MADT's GIC entries and the FADT's ARM boot flags. Pure functions
 * over a table already in memory, so the host unit suite runs them
 * (tests/unit/test_acpi_tables_aarch64.c); finding the tables is
 * acpi_aarch64.c's. */
#include "acpi_aarch64.h"

/* MADT (ACPI 6.5, 5.2.12): entries follow the 36-byte header and the 8 bytes of
 * local interrupt controller address and flags, each a type byte and a length
 * byte. */
#define MADT_ENTRIES_OFFSET 44u
#define MADT_TYPE_GICC 0x0Bu
#define MADT_TYPE_GICD 0x0Cu
#define MADT_TYPE_GICR 0x0Eu
#define MADT_TYPE_ITS 0x0Fu
#define MADT_GICC_GICR_OFFSET 60u
#define MADT_GICC_MIN_LENGTH 68u
#define MADT_GICD_BASE_OFFSET 8u
#define MADT_GICD_MIN_LENGTH 16u
#define MADT_GICR_BASE_OFFSET 4u
#define MADT_GICR_LENGTH_OFFSET 12u
#define MADT_GICR_MIN_LENGTH 16u
#define MADT_ITS_BASE_OFFSET 8u
#define MADT_ITS_MIN_LENGTH 16u

static uint64_t read_u64(const uint8_t* p) {
    uint64_t v;
    __builtin_memcpy(&v, p, sizeof(v));
    return v;
}

static uint32_t read_u32(const uint8_t* p) {
    uint32_t v;
    __builtin_memcpy(&v, p, sizeof(v));
    return v;
}

int acpi_parse_madt_gic(const acpi_sdt_header_t* madt, acpi_gic_t* out) {
    if (!out || !madt || madt->length < MADT_ENTRIES_OFFSET) {
        return -1;
    }
    acpi_gic_t gic = {0};
    uint64_t gicc_gicr = 0;
    const uint8_t* base = (const uint8_t*)madt;
    for (uint32_t off = MADT_ENTRIES_OFFSET; off + 2u <= madt->length;) {
        uint8_t type = base[off];
        uint8_t length = base[off + 1u];
        if (length < 2u || off + length > madt->length) {
            break;
        }
        const uint8_t* e = base + off;
        if (type == MADT_TYPE_GICD && length >= MADT_GICD_MIN_LENGTH && gic.gicd == 0) {
            gic.gicd = read_u64(e + MADT_GICD_BASE_OFFSET);
        } else if (type == MADT_TYPE_GICR && length >= MADT_GICR_MIN_LENGTH && gic.gicr == 0) {
            gic.gicr = read_u64(e + MADT_GICR_BASE_OFFSET);
            gic.gicr_bytes = read_u32(e + MADT_GICR_LENGTH_OFFSET);
        } else if (type == MADT_TYPE_ITS && length >= MADT_ITS_MIN_LENGTH && gic.its == 0) {
            gic.its = read_u64(e + MADT_ITS_BASE_OFFSET);
        } else if (type == MADT_TYPE_GICC && length >= MADT_GICC_MIN_LENGTH) {
            uint64_t rd = read_u64(e + MADT_GICC_GICR_OFFSET);
            if (rd != 0 && (gicc_gicr == 0 || rd < gicc_gicr)) {
                gicc_gicr = rd;
            }
        }
        off += length;
    }
    if (gic.gicd == 0) {
        return -1;
    }
    if (gic.gicr == 0) {
        gic.gicr = gicc_gicr;
    }
    *out = gic;
    return 0;
}

/* FADT (ACPI 6.5, 5.2.9): the ARM boot architecture flags are a 16-bit field
 * at byte 129, present from FADT revision 5.1 on (so a table that long). */
#define FADT_ARM_BOOT_FLAGS_OFFSET 129u
#define FADT_ARM_PSCI_COMPLIANT (1u << 0)
#define FADT_ARM_PSCI_USE_HVC (1u << 1)

int acpi_parse_fadt_psci(const acpi_sdt_header_t* fadt) {
    if (!fadt || fadt->length < FADT_ARM_BOOT_FLAGS_OFFSET + 2u) {
        return -1;
    }
    const uint8_t* p = (const uint8_t*)fadt + FADT_ARM_BOOT_FLAGS_OFFSET;
    uint16_t flags = (uint16_t)(p[0] | (p[1] << 8));
    if ((flags & FADT_ARM_PSCI_COMPLIANT) == 0u) {
        return -1;
    }
    return (flags & FADT_ARM_PSCI_USE_HVC) ? ACPI_PSCI_HVC : ACPI_PSCI_SMC;
}
