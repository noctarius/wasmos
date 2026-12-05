/* test_acpi_tables_aarch64.c - acpi_parse_madt_gic and acpi_parse_fadt_psci
 * (src/kernel/arch/aarch64/acpi_tables_aarch64.c): the GIC and the PSCI conduit
 * the aarch64 kernel takes from the firmware's ACPI tables instead of QEMU
 * virt's fixed addresses.
 *
 * Tables are built byte by byte from the ACPI 6.5 layouts (MADT 5.2.12, FADT
 * 5.2.9). Pure decoding, so the suite runs on any host. */

#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "arch/aarch64/acpi_aarch64.h"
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

static void add_gicc(uint64_t gicr) {
    uint32_t e = madt_entry(0x0B, 80);
    put_u64(e + 60, gicr);
}

static void add_gicd(uint64_t base) {
    uint32_t e = madt_entry(0x0C, 24);
    put_u64(e + 8, base);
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
    add_gicc(0);
    add_gicd(0x08000000u);
    add_gicr(0x080A0000u, 0xF60000u);
    add_its(0x08080000u);
    acpi_gic_t gic;
    CHECK(acpi_parse_madt_gic(table(), &gic) == 0, "a MADT with a distributor parses");
    CHECK(gic.gicd == 0x08000000u, "the distributor's base");
    CHECK(gic.gicr == 0x080A0000u && gic.gicr_bytes == 0xF60000u,
          "the redistributor discovery range");
    CHECK(gic.its == 0x08080000u, "the ITS's base");
}

/* Without a GICR entry each GICC names its own redistributor; the lowest is
 * where the contiguous frames start, and only GICR_TYPER.Last bounds them. */
static void test_without_a_gicr_entry_the_gicc_redistributors_are_used(void) {
    madt_begin();
    add_gicd(0x2F000000u);
    add_gicc(0x2F120000u);
    add_gicc(0x2F100000u);
    acpi_gic_t gic;
    CHECK(acpi_parse_madt_gic(table(), &gic) == 0, "it parses");
    CHECK(gic.gicr == 0x2F100000u, "the lowest GICC redistributor");
    CHECK(gic.gicr_bytes == 0u, "with no range length");
    CHECK(gic.its == 0u, "and no ITS");
}

static void test_a_madt_without_a_distributor_is_refused(void) {
    madt_begin();
    add_gicr(0x080A0000u, 0x20000u);
    acpi_gic_t gic = {.gicd = 0x1234u};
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
    CHECK(gic.gicr == 0u, "and nothing after the bad entry is read");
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
        WASMOS_TEST_CASE(test_without_a_gicr_entry_the_gicc_redistributors_are_used),
        WASMOS_TEST_CASE(test_a_madt_without_a_distributor_is_refused),
        WASMOS_TEST_CASE(test_a_zero_length_entry_ends_the_walk),
        WASMOS_TEST_CASE(test_the_fadt_selects_the_psci_conduit),
    };
    (void)wasmos_test_run_all_void(cases, (int)(sizeof(cases) / sizeof(cases[0])));
    printf("test_acpi_tables_aarch64: ok\n");
    return 0;
}
