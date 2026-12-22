/* test_acpi_tables_aarch64.c - acpi_parse_madt_gic and acpi_parse_fadt_psci
 * (src/kernel/arch/aarch64/acpi_tables_aarch64.c): the GIC and the PSCI conduit
 * the aarch64 kernel takes from the firmware's ACPI tables instead of QEMU
 * virt's fixed addresses; and gic_select_version
 * (src/kernel/arch/aarch64/gic_aarch64.h), which picks the GIC backend from
 * them.
 *
 * Tables are built byte by byte from the ACPI 6.5 layouts (MADT 5.2.12, FADT
 * 5.2.9). Pure decoding, so the suite runs on any host. */

#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "arch/aarch64/acpi_aarch64.h"
#include "arch/aarch64/gic_aarch64.h"
#include "test_shuffle.h"

#define CHECK(cond, msg)                                                                           \
    do {                                                                                           \
        if (!(cond)) {                                                                             \
            fprintf(stderr, "FAIL %s:%d: %s\n", __FILE__, __LINE__, msg);                          \
            abort();                                                                               \
        }                                                                                          \
    } while (0)

static uint8_t g_table[512];
static uint32_t g_len;

static void put_u32(uint32_t off, uint32_t v) {
    memcpy(g_table + off, &v, sizeof(v));
}

static void put_u64(uint32_t off, uint64_t v) {
    memcpy(g_table + off, &v, sizeof(v));
}

/* An empty MADT: the 36-byte header and the 8 bytes before the entries. */
static void madt_begin(void) {
    memset(g_table, 0, sizeof(g_table));
    memcpy(g_table, "APIC", 4);
    g_len = 44;
    put_u32(4, g_len);
}

static uint32_t madt_entry(uint8_t type, uint8_t length) {
    uint32_t off = g_len;
    g_table[off] = type;
    g_table[off + 1] = length;
    g_len += length;
    put_u32(4, g_len);
    return off;
}

static void add_gicc(uint64_t mpidr, uint64_t gicr) {
    uint32_t e = madt_entry(0x0B, 80);
    put_u64(e + 60, gicr);
    put_u64(e + 68, mpidr);
}

static void add_gicd(uint64_t base) {
    uint32_t e = madt_entry(0x0C, 24);
    put_u64(e + 8, base);
}

static void add_gicd_version(uint64_t base, uint8_t version) {
    uint32_t e = madt_entry(0x0C, 24);
    put_u64(e + 8, base);
    g_table[e + 20] = version;
}

/* A GICC entry naming a GICv2 CPU interface (Physical Base Address, offset
 * 32) and no redistributor. */
static void add_gicc_v2(uint64_t mpidr, uint64_t gicc) {
    uint32_t e = madt_entry(0x0B, 80);
    put_u64(e + 32, gicc);
    put_u64(e + 68, mpidr);
}

/* A GIC MSI frame (type 0xD): base at 8, flags at 16, SPI count at 20, SPI
 * base at 22. */
static void add_msi_frame(uint64_t base, uint32_t flags, uint16_t count, uint16_t spi_base) {
    uint32_t e = madt_entry(0x0D, 24);
    put_u64(e + 8, base);
    put_u32(e + 16, flags);
    memcpy(g_table + e + 20, &count, sizeof(count));
    memcpy(g_table + e + 22, &spi_base, sizeof(spi_base));
}

static void add_gicr(uint64_t base, uint32_t length) {
    uint32_t e = madt_entry(0x0E, 16);
    put_u64(e + 4, base);
    put_u32(e + 12, length);
}

static void add_its(uint64_t base) {
    uint32_t e = madt_entry(0x0F, 20);
    put_u64(e + 8, base);
}

static const acpi_sdt_header_t* table(void) {
    return (const acpi_sdt_header_t*)(const void*)g_table;
}

/* QEMU virt's MADT, in the order its firmware writes it. */
static void test_a_full_madt_names_every_part(void) {
    madt_begin();
    add_gicc(0, 0);
    add_gicd(0x08000000u);
    add_gicr(0x080A0000u, 0xF60000u);
    add_its(0x08080000u);
    acpi_gic_t gic;
    CHECK(acpi_parse_madt_gic(table(), &gic) == 0, "a MADT with a distributor parses");
    CHECK(gic.gicd == 0x08000000u, "the distributor's base");
    CHECK(gic.gicr_ranges == 1u, "one redistributor discovery range");
    CHECK(gic.its == 0x08080000u, "the ITS's base");
    uint64_t base = 0, bytes = 0;
    CHECK(acpi_madt_gicr_range(table(), 0, &base, &bytes) == 0 && base == 0x080A0000u &&
              bytes == 0xF60000u,
          "the range's base and length");
    CHECK(acpi_madt_gicr_range(table(), 1, &base, &bytes) != 0, "and no second range");
}

/* A machine may split its redistributors over several discovery ranges (one
 * per socket, say); every one must be reachable, not only the first. (Copilot
 * review, #123.) */
static void test_every_gicr_range_is_listed(void) {
    madt_begin();
    add_gicd(0x08000000u);
    add_gicr(0x080A0000u, 0x40000u);
    add_its(0x08080000u);
    add_gicr(0x100A0000u, 0x80000u);
    acpi_gic_t gic;
    CHECK(acpi_parse_madt_gic(table(), &gic) == 0, "it parses");
    CHECK(gic.gicr_ranges == 2u, "both ranges are counted");
    uint64_t base = 0, bytes = 0;
    CHECK(acpi_madt_gicr_range(table(), 1, &base, &bytes) == 0 && base == 0x100A0000u &&
              bytes == 0x80000u,
          "the second range, past an entry of another type, is found by its index");
}

/* Without a GICR entry each CPU's GICC names that CPU's own redistributor,
 * which need not sit in a contiguous run with the others: it is looked up by
 * the CPU's affinity, never inferred from the lowest address. (Copilot review,
 * #123.) */
static void test_without_a_gicr_entry_each_cpu_has_its_gicc_frame(void) {
    madt_begin();
    add_gicd(0x2F000000u);
    add_gicc(0x0000000000ull, 0x2F100000u);
    add_gicc(0x0000000001ull, 0x2F180000u);
    add_gicc(0x0100000000ull, 0x3F100000u); /* Aff3 = 1 */
    acpi_gic_t gic;
    CHECK(acpi_parse_madt_gic(table(), &gic) == 0, "it parses");
    CHECK(gic.gicr_ranges == 0u && gic.gicc_redistributors == 3u,
          "no ranges, three GICC-described redistributors");
    CHECK(gic.its == 0u, "and no ITS");
    uint64_t rd = 0;
    CHECK(acpi_madt_gicc_redistributor(table(), 1, &rd) == 0 && rd == 0x2F180000u,
          "CPU 1's own frame");
    CHECK(acpi_madt_gicc_redistributor(table(), 0x0100000000ull, &rd) == 0 && rd == 0x3F100000u,
          "a CPU in another cluster, matched on Aff3 too");
    CHECK(acpi_madt_gicc_redistributor(table(), 0x80000001ull, &rd) == 0 && rd == 0x2F180000u,
          "MPIDR_EL1's non-affinity bits (bit 31) are ignored");
    CHECK(acpi_madt_gicc_redistributor(table(), 7, &rd) != 0, "an unknown CPU has none");
}

static void test_a_madt_without_a_distributor_is_refused(void) {
    madt_begin();
    add_gicr(0x080A0000u, 0x20000u);
    acpi_gic_t gic = {.gicd = 0x1234u, .its = 0, .gicr_ranges = 0, .gicc_redistributors = 0};
    CHECK(acpi_parse_madt_gic(table(), &gic) != 0, "no GICD entry is a refusal");
    CHECK(gic.gicd == 0x1234u, "and the output is left alone");
    CHECK(acpi_parse_madt_gic(0, &gic) != 0, "as is no MADT at all");
}

/* A corrupt entry length must end the walk, not loop on it or read past the
 * table. */
static void test_a_zero_length_entry_ends_the_walk(void) {
    madt_begin();
    add_gicd(0x08000000u);
    uint32_t bad = madt_entry(0x0E, 16);
    g_table[bad + 1] = 0;
    acpi_gic_t gic;
    CHECK(acpi_parse_madt_gic(table(), &gic) == 0, "what came before still counts");
    CHECK(gic.gicr_ranges == 0u, "and nothing after the bad entry is read");
    uint64_t base = 0, bytes = 0;
    CHECK(acpi_madt_gicr_range(table(), 0, &base, &bytes) != 0, "by the range lookup either");
}

/* QEMU virt's MADT with gic-version=2, in the order its firmware writes it:
 * every CPU's GICC entry names the one banked CPU interface and no
 * redistributor, the GICD entry declares version 2, and a GICv2m MSI frame
 * stands where a GICv3 machine lists its ITS. */
static void test_a_gicv2_madt_names_the_cpu_interface_and_msi_frame(void) {
    madt_begin();
    add_gicc_v2(0, 0x08010000u);
    add_gicc_v2(1, 0x08010000u);
    add_gicd_version(0x08000000u, 2);
    add_msi_frame(0x08020000u, 1, 64, 80);
    acpi_gic_t gic;
    CHECK(acpi_parse_madt_gic(table(), &gic) == 0, "it parses");
    CHECK(gic.gic_version == ACPI_GIC_VERSION_V2, "the GICD entry's version");
    CHECK(gic.gicc == 0x08010000u, "the CPU interface's base");
    CHECK(gic.gicr_ranges == 0u && gic.gicc_redistributors == 0u, "no redistributors");
    CHECK(gic.its == 0u, "no ITS");
    CHECK(gic.msi_frame == 0x08020000u, "the MSI frame's base");
    CHECK(gic.msi_spi_base == 80u && gic.msi_spi_count == 64u,
          "the frame's flags select the table's SPI range");
    CHECK(gic_select_version(gic.gic_version, 0) == 2u, "and the GICv2 backend is chosen");
}

/* With bit 0 of its flags clear the MSI frame's SPI fields are not to be used:
 * the frame's own MSI_TYPER names the range (ACPI 6.5, 5.2.12.16). */
static void test_an_msi_frame_without_the_select_flag_defers_to_msi_typer(void) {
    madt_begin();
    add_gicd_version(0x08000000u, 2);
    add_msi_frame(0x08020000u, 0, 64, 80);
    acpi_gic_t gic;
    CHECK(acpi_parse_madt_gic(table(), &gic) == 0, "it parses");
    CHECK(gic.msi_frame == 0x08020000u, "the frame is found");
    CHECK(gic.msi_spi_base == 0u && gic.msi_spi_count == 0u, "its SPI fields are ignored");
}

/* A GICD entry shorter than ACPI 5.1's 24 bytes has no version byte: the
 * version is unknown, not whatever follows the entry. */
static void test_a_short_gicd_entry_has_no_version(void) {
    madt_begin();
    uint32_t e = madt_entry(0x0C, 16);
    put_u64(e + 8, 0x08000000u);
    add_its(0x08080000u);
    g_table[e + 20] = 3; /* the ITS entry's ID field, at the offset a version would be */
    acpi_gic_t gic;
    CHECK(acpi_parse_madt_gic(table(), &gic) == 0, "it parses");
    CHECK(gic.gic_version == ACPI_GIC_VERSION_UNKNOWN, "the version is unknown");
}

/* The backend is the MADT's declared version; an undeclared (0) or unknown one
 * falls back to GICD_PIDR2.ArchRev. GICv1 is driven as a GICv2, GICv4 as a
 * GICv3. */
static void test_the_gic_backend_follows_the_madt_then_arch_rev(void) {
    CHECK(gic_select_version(ACPI_GIC_VERSION_V2, 3) == 2u, "the MADT wins over ArchRev");
    CHECK(gic_select_version(ACPI_GIC_VERSION_V3, 2) == 3u, "in either direction");
    CHECK(gic_select_version(ACPI_GIC_VERSION_V1, 0) == 2u, "GICv1 as GICv2");
    CHECK(gic_select_version(ACPI_GIC_VERSION_V4, 0) == 3u, "GICv4 as GICv3");
    CHECK(gic_select_version(ACPI_GIC_VERSION_UNKNOWN, 2) == 2u, "ArchRev 2 without a version");
    CHECK(gic_select_version(ACPI_GIC_VERSION_UNKNOWN, 4) == 3u, "ArchRev 4 without a version");
    CHECK(gic_select_version(ACPI_GIC_VERSION_UNKNOWN, 0) == 0u, "neither names one");
    CHECK(gic_select_version(9, 2) == 2u,
          "a MADT version the kernel does not know defers to ArchRev, not to GICv3");
    CHECK(gic_select_version(9, 0) == 0u, "and with no ArchRev nothing is guessed");
}

/* A FADT long enough to hold the ARM boot flags at byte 129. */
static void fadt_with_flags(uint16_t flags, uint32_t length) {
    memset(g_table, 0, sizeof(g_table));
    memcpy(g_table, "FACP", 4);
    put_u32(4, length);
    g_table[129] = (uint8_t)(flags & 0xFFu);
    g_table[130] = (uint8_t)(flags >> 8);
}

static void test_the_fadt_selects_the_psci_conduit(void) {
    fadt_with_flags(0x3, 276);
    CHECK(acpi_parse_fadt_psci(table()) == ACPI_PSCI_HVC, "PSCI_COMPLIANT | PSCI_USE_HVC: HVC");
    fadt_with_flags(0x1, 276);
    CHECK(acpi_parse_fadt_psci(table()) == ACPI_PSCI_SMC, "PSCI_COMPLIANT alone: SMC");
    fadt_with_flags(0x2, 276);
    CHECK(acpi_parse_fadt_psci(table()) < 0, "not PSCI-compliant: no conduit");
    fadt_with_flags(0x3, 129);
    CHECK(acpi_parse_fadt_psci(table()) < 0, "a FADT too old to hold the flags: no conduit");
    CHECK(acpi_parse_fadt_psci(0) < 0, "no FADT: no conduit");
}

int main(void) {
    static const wasmos_test_void_case_t cases[] = {
        WASMOS_TEST_CASE(test_a_full_madt_names_every_part),
        WASMOS_TEST_CASE(test_every_gicr_range_is_listed),
        WASMOS_TEST_CASE(test_without_a_gicr_entry_each_cpu_has_its_gicc_frame),
        WASMOS_TEST_CASE(test_a_madt_without_a_distributor_is_refused),
        WASMOS_TEST_CASE(test_a_zero_length_entry_ends_the_walk),
        WASMOS_TEST_CASE(test_the_fadt_selects_the_psci_conduit),
        WASMOS_TEST_CASE(test_a_gicv2_madt_names_the_cpu_interface_and_msi_frame),
        WASMOS_TEST_CASE(test_an_msi_frame_without_the_select_flag_defers_to_msi_typer),
        WASMOS_TEST_CASE(test_a_short_gicd_entry_has_no_version),
        WASMOS_TEST_CASE(test_the_gic_backend_follows_the_madt_then_arch_rev),
    };
    (void)wasmos_test_run_all_void(cases, (int)(sizeof(cases) / sizeof(cases[0])));
    printf("test_acpi_tables_aarch64: ok\n");
    return 0;
}
