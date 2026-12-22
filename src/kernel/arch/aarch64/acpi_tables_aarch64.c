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
#define MADT_TYPE_GIC_MSI_FRAME 0x0Du
#define MADT_TYPE_GICR 0x0Eu
#define MADT_TYPE_ITS 0x0Fu
#define MADT_GICC_BASE_OFFSET 32u
#define MADT_GICC_GICR_OFFSET 60u
#define MADT_GICC_MPIDR_OFFSET 68u
#define MADT_GICC_MIN_LENGTH 76u
/* MPIDR's affinity fields (Aff3 at 39:32, Aff2..Aff0 at 23:0), the part a
 * GICC entry and MPIDR_EL1 agree on. */
#define MADT_MPIDR_AFFINITY 0xFF00FFFFFFULL
#define MADT_GICD_BASE_OFFSET 8u
#define MADT_GICD_MIN_LENGTH 16u
/* The GIC version byte, present from ACPI 5.1 on (a 24-byte entry). */
#define MADT_GICD_VERSION_OFFSET 20u
#define MADT_GICD_VERSION_LENGTH 24u
/* GIC MSI frame (ACPI 6.5, 5.2.12.16): base at 8, flags at 16 (bit 0 selects
 * the SPI count and base fields over MSI_TYPER), SPI count at 20, SPI base at
 * 22. */
#define MADT_MSI_FRAME_BASE_OFFSET 8u
#define MADT_MSI_FRAME_FLAGS_OFFSET 16u
#define MADT_MSI_FRAME_SPI_COUNT_OFFSET 20u
#define MADT_MSI_FRAME_SPI_BASE_OFFSET 22u
#define MADT_MSI_FRAME_MIN_LENGTH 24u
#define MADT_MSI_FRAME_SPI_SELECT 1u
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

static uint16_t read_u16(const uint8_t* p) {
    uint16_t v;
    __builtin_memcpy(&v, p, sizeof(v));
    return v;
}

/* Walks the MADT's entries: on each call *cursor is the next entry's offset;
 * returns that entry and advances, or 0 at the end or at an entry whose length
 * is impossible (which ends the walk rather than looping or reading past the
 * table). */
static const uint8_t* madt_next(const acpi_sdt_header_t* madt, uint32_t* cursor) {
    const uint8_t* base = (const uint8_t*)madt;
    uint32_t off = *cursor;
    if (off + 2u > madt->length) {
        return 0;
    }
    uint8_t length = base[off + 1u];
    if (length < 2u || off + length > madt->length) {
        return 0;
    }
    *cursor = off + length;
    return base + off;
}

int acpi_parse_madt_gic(const acpi_sdt_header_t* madt, acpi_gic_t* out) {
    if (!out || !madt || madt->length < MADT_ENTRIES_OFFSET) {
        return -1;
    }
    acpi_gic_t gic = {0};
    uint32_t cursor = MADT_ENTRIES_OFFSET;
    for (const uint8_t* e; (e = madt_next(madt, &cursor)) != 0;) {
        uint8_t type = e[0];
        uint8_t length = e[1];
        if (type == MADT_TYPE_GICD && length >= MADT_GICD_MIN_LENGTH && gic.gicd == 0) {
            gic.gicd = read_u64(e + MADT_GICD_BASE_OFFSET);
            if (length >= MADT_GICD_VERSION_LENGTH) {
                gic.gic_version = e[MADT_GICD_VERSION_OFFSET];
            }
        } else if (type == MADT_TYPE_GIC_MSI_FRAME && length >= MADT_MSI_FRAME_MIN_LENGTH &&
                   gic.msi_frame == 0) {
            gic.msi_frame = read_u64(e + MADT_MSI_FRAME_BASE_OFFSET);
            if (read_u32(e + MADT_MSI_FRAME_FLAGS_OFFSET) & MADT_MSI_FRAME_SPI_SELECT) {
                gic.msi_spi_count = read_u16(e + MADT_MSI_FRAME_SPI_COUNT_OFFSET);
                gic.msi_spi_base = read_u16(e + MADT_MSI_FRAME_SPI_BASE_OFFSET);
            }
        } else if (type == MADT_TYPE_GICR && length >= MADT_GICR_MIN_LENGTH) {
            gic.gicr_ranges++;
        } else if (type == MADT_TYPE_ITS && length >= MADT_ITS_MIN_LENGTH && gic.its == 0) {
            gic.its = read_u64(e + MADT_ITS_BASE_OFFSET);
        } else if (type == MADT_TYPE_GICC && length >= MADT_GICC_MIN_LENGTH) {
            if (read_u64(e + MADT_GICC_GICR_OFFSET) != 0) {
                gic.gicc_redistributors++;
            }
            if (gic.gicc == 0) {
                gic.gicc = read_u64(e + MADT_GICC_BASE_OFFSET);
            }
        }
    }
    if (gic.gicd == 0) {
        return -1;
    }
    *out = gic;
    return 0;
}

int acpi_madt_gicr_range(const acpi_sdt_header_t* madt, uint32_t index, uint64_t* out_base,
                         uint64_t* out_bytes) {
    if (!madt || !out_base || !out_bytes || madt->length < MADT_ENTRIES_OFFSET) {
        return -1;
    }
    uint32_t cursor = MADT_ENTRIES_OFFSET;
    for (const uint8_t* e; (e = madt_next(madt, &cursor)) != 0;) {
        if (e[0] != MADT_TYPE_GICR || e[1] < MADT_GICR_MIN_LENGTH) {
            continue;
        }
        if (index-- == 0u) {
            *out_base = read_u64(e + MADT_GICR_BASE_OFFSET);
            *out_bytes = read_u32(e + MADT_GICR_LENGTH_OFFSET);
            return 0;
        }
    }
    return -1;
}

int acpi_madt_gicc_redistributor(const acpi_sdt_header_t* madt, uint64_t mpidr,
                                 uint64_t* out_base) {
    if (!madt || !out_base || madt->length < MADT_ENTRIES_OFFSET) {
        return -1;
    }
    uint32_t cursor = MADT_ENTRIES_OFFSET;
    for (const uint8_t* e; (e = madt_next(madt, &cursor)) != 0;) {
        if (e[0] != MADT_TYPE_GICC || e[1] < MADT_GICC_MIN_LENGTH) {
            continue;
        }
        if ((read_u64(e + MADT_GICC_MPIDR_OFFSET) & MADT_MPIDR_AFFINITY) !=
            (mpidr & MADT_MPIDR_AFFINITY)) {
            continue;
        }
        uint64_t rd = read_u64(e + MADT_GICC_GICR_OFFSET);
        if (rd == 0) {
            return -1;
        }
        *out_base = rd;
        return 0;
    }
    return -1;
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
