/* test_gicv2_groups_aarch64.c - the GICv2 backend's interrupt-group decisions
 * (src/kernel/arch/aarch64/gicv2_groups_aarch64.h): what the GICD_IGROUPR0
 * probe means, and the GICD_CTLR, GICC_CTLR, SPI group and GICD_SGIR.NSATT
 * values that follow (ARM IHI 0048B). Pure decisions, so
 * the suite runs on any host. */

#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>

#include "arch/aarch64/gicv2_groups_aarch64.h"
#include "test_shuffle.h"

#define CHECK(cond, msg)                                                                           \
    do {                                                                                           \
        if (!(cond)) {                                                                             \
            fprintf(stderr, "FAIL %s:%d: %s\n", __FILE__, __LINE__, msg);                          \
            abort();                                                                               \
        }                                                                                          \
    } while (0)

/* A GIC-400 in the Secure view (or without the Security Extensions) implements
 * no PPIs 16..24, whose GICD_IGROUPR0 bits read as zero whatever is written:
 * the probe must still find the groups writable, or every SPI is put in Group 1
 * while only Group 0 is enabled and nothing is ever delivered. */
static void test_unimplemented_ppi_bits_do_not_hide_writable_groups(void) {
    uint32_t gic400 = GICV2_IGROUPR0_PROBE & ~0x01FF0000u;
    CHECK(gicv2_groups_from_probe(gic400) == GICV2_GROUPS_OWNED,
          "a GIC-400's RAZ PPI bits still mean the groups are the kernel's");
    CHECK(gicv2_groups_from_probe(GICV2_IGROUPR0_PROBE) == GICV2_GROUPS_OWNED,
          "every bit kept: the kernel's");
}

/* Groups fixed at Group 1 (a GIC without the Security Extensions whose
 * GICD_IGROUPRn ignore writes): Group 1 must be enabled. */
static void test_groups_stuck_at_group1_enable_group1(void) {
    CHECK(gicv2_groups_from_probe(0xFFFFFFFFu) == GICV2_GROUPS_ALL_GROUP1,
          "the stop SGI stayed Group 1: everything is Group 1");
    uint32_t ctlr = gicv2_gicd_ctlr(GICV2_GROUPS_ALL_GROUP1);
    CHECK(ctlr & GICV2_GICD_CTLR_GRP1, "GICD_CTLR.EnableGrp1");
    CHECK(gicv2_gicc_ctlr(GICV2_GROUPS_ALL_GROUP1, 0) & GICV2_GICC_CTLR_GRP1,
          "GICC_CTLR.EnableGrp1");
    CHECK(gicv2_spi_group1(GICV2_GROUPS_ALL_GROUP1), "SPIs in Group 1, the enabled group");
    CHECK(gicv2_gicc_ctlr(GICV2_GROUPS_ALL_GROUP1, 0) & GICV2_GICC_CTLR_ACK_CTL,
          "AckCtl, or GICC_IAR reads 1022 for every Group 1 interrupt");
    CHECK(!(gicv2_gicc_ctlr(GICV2_GROUPS_ALL_GROUP1, 0) & GICV2_GICC_CTLR_FIQ_EN),
          "no FIQ: the stop is an IRQ");
}

/* RAZ/WI (the Non-secure view of a GIC-400 behind TF-A) or fixed at Group 0:
 * bit 0 alone, SPIs not moved to Group 1, the IRQ path on GICC_IAR. */
static void test_one_fixed_group_is_enabled_through_bit0(void) {
    CHECK(gicv2_groups_from_probe(0) == GICV2_GROUPS_ONE_GROUP, "RAZ: one group");
    CHECK(gicv2_gicd_ctlr(GICV2_GROUPS_ONE_GROUP) == GICV2_GICD_CTLR_GRP0, "GICD_CTLR bit 0 only");
    CHECK(gicv2_gicc_ctlr(GICV2_GROUPS_ONE_GROUP, 0) == GICV2_GICC_CTLR_GRP0,
          "GICC_CTLR bit 0 only");
    CHECK(!gicv2_spi_group1(GICV2_GROUPS_ONE_GROUP), "SPIs stay in the one group");
}

/* Where the kernel owns the groups: both enabled, the stop an FIQ, and AckCtl
 * so GICC_IAR acknowledges Group 1 at all. */
static void test_owned_groups_enable_both_and_the_fiq(void) {
    uint32_t want = GICV2_GICC_CTLR_GRP0 | GICV2_GICC_CTLR_GRP1 | GICV2_GICC_CTLR_ACK_CTL |
                    GICV2_GICC_CTLR_FIQ_EN;
    CHECK(gicv2_gicc_ctlr(GICV2_GROUPS_OWNED, 0) == want, "both groups, AckCtl and FIQEn");
    CHECK(gicv2_gicd_ctlr(GICV2_GROUPS_OWNED) == (GICV2_GICD_CTLR_GRP0 | GICV2_GICD_CTLR_GRP1),
          "both groups forwarded");
    CHECK(gicv2_spi_group1(GICV2_GROUPS_OWNED), "SPIs in Group 1");
}

/* The firmware's bypass-disable bits (8:5) survive; CBPR and EOImode do not,
 * since the kernel deactivates through GICC_EOIR and writes no GICC_DIR. */
static void test_gicc_ctlr_keeps_the_bypass_disables(void) {
    uint32_t firmware = 0x1E0u | (1u << 9) | (1u << 10) | (1u << 2) | (1u << 4);
    for (int g = GICV2_GROUPS_OWNED; g <= GICV2_GROUPS_ONE_GROUP; ++g) {
        uint32_t ctlr = gicv2_gicc_ctlr((gicv2_groups_t)g, firmware);
        CHECK((ctlr & 0x1E0u) == 0x1E0u, "FIQBypDis/IRQBypDis kept");
        CHECK(!(ctlr & ((1u << 9) | (1u << 10))), "EOImode cleared");
        CHECK(!(ctlr & (1u << 4)), "CBPR cleared");
    }
    CHECK((gicv2_gicc_ctlr(GICV2_GROUPS_ONE_GROUP, 0) & 0x1E0u) == 0u,
          "nothing set that was clear");
}

/* NSATT only for a Secure write of a Group 1 SGI. */
static void test_nsatt_only_with_the_security_extensions(void) {
    CHECK(gicv2_sgir_nsatt(GICV2_GROUPS_OWNED, 0) == 0u,
          "reserved without the Security Extensions");
    CHECK(gicv2_sgir_nsatt(GICV2_GROUPS_OWNED, 1) == GICV2_GICD_SGIR_NSATT,
          "Secure write of a Group 1 SGI");
    CHECK(gicv2_sgir_nsatt(GICV2_GROUPS_ONE_GROUP, 1) == 0u, "Non-secure view: not set");
}

int main(void) {
    static const wasmos_test_void_case_t cases[] = {
        WASMOS_TEST_CASE(test_unimplemented_ppi_bits_do_not_hide_writable_groups),
        WASMOS_TEST_CASE(test_groups_stuck_at_group1_enable_group1),
        WASMOS_TEST_CASE(test_one_fixed_group_is_enabled_through_bit0),
        WASMOS_TEST_CASE(test_owned_groups_enable_both_and_the_fiq),
        WASMOS_TEST_CASE(test_gicc_ctlr_keeps_the_bypass_disables),
        WASMOS_TEST_CASE(test_nsatt_only_with_the_security_extensions),
    };
    (void)wasmos_test_run_all_void(cases, (int)(sizeof(cases) / sizeof(cases[0])));
    printf("test_gicv2_groups_aarch64: ok\n");
    return 0;
}
