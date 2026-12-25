/* gicv2_groups_aarch64.h - how the GICv2 backend (gicv2_aarch64.c) uses the
 * interrupt groups of the GIC it finds (ARM IHI 0048B): the decision from the
 * boot CPU's GICD_IGROUPR0 probe and the register values that follow from it.
 * Pure functions, so the host unit suite runs them
 * (tests/unit/test_gicv2_groups_aarch64.c). Private to arch/aarch64. */
#pragma once

#include <stdint.h>

#include "gic_aarch64.h"

/* What the kernel may do with the groups.
 *
 * OWNED: GICD_IGROUPRn take the kernel's writes -- a GIC without the Security
 *   Extensions (QEMU virt's, KVM's virtual GICv2) or the Secure view of one
 *   with them. Every interrupt is Group 1 but the stop SGI, the diagnosis SGI
 *   and the diagnosis doorbell SPI, which are Group 0 and signalled as FIQs
 *   (GICC_CTLR.FIQEn).
 * ALL_GROUP1: the groups are fixed and every interrupt is Group 1, in a view
 *   that has both groups (a GIC without the Security Extensions whose
 *   GICD_IGROUPRn are read-only). Both groups are enabled; the stop is an IRQ.
 * ONE_GROUP: the kernel sees one group it cannot change, enabled through bit 0
 *   of GICD_CTLR and GICC_CTLR -- the Non-secure view of a GIC with the
 *   Security Extensions (a GIC-400 behind TF-A, GICD_IGROUPRn RAZ/WI; bit 0 is
 *   EnableGrp1 there), or a GIC whose groups are fixed at Group 0 (bit 0 is
 *   EnableGrp0). The stop is an IRQ. */
typedef enum {
    GICV2_GROUPS_OWNED,
    GICV2_GROUPS_ALL_GROUP1,
    GICV2_GROUPS_ONE_GROUP,
} gicv2_groups_t;

/* The value the boot CPU writes to its banked GICD_IGROUPR0 to probe, and the
 * one it keeps in OWNED: Group 1 but the stop SGI and the diagnosis SGI. */
#define GICV2_IGROUPR0_PROBE (~((1u << GIC_SGI_STOP) | (1u << GIC_SGI_DIAG)))

/* The decision from what GICD_IGROUPR0 reads back after the probe write. Only
 * SGI bits are looked at: every SGI is implemented, while an unimplemented PPI
 * (a GIC-400 has none of 16..24) reads as zero whatever was written (IHI 0048B
 * 4.3.4). SGI 0 kept at 1 and the stop SGI kept at 0 mean the writes stick. */
static inline gicv2_groups_t gicv2_groups_from_probe(uint32_t readback) {
    uint32_t sgi0 = readback & 1u;
    uint32_t stop = (readback >> GIC_SGI_STOP) & 1u;
    if (sgi0 && !stop) {
        return GICV2_GROUPS_OWNED;
    }
    if (sgi0 && stop) {
        return GICV2_GROUPS_ALL_GROUP1;
    }
    return GICV2_GROUPS_ONE_GROUP;
}

/* GICD_CTLR: EnableGrp0 (bit 0), EnableGrp1 (bit 1, the views with both
 * groups); in the Non-secure view bit 0 is EnableGrp1 and bit 1 is reserved. */
#define GICV2_GICD_CTLR_GRP0 (1u << 0)
#define GICV2_GICD_CTLR_GRP1 (1u << 1)

static inline uint32_t gicv2_gicd_ctlr(gicv2_groups_t groups) {
    return groups == GICV2_GROUPS_ONE_GROUP ? GICV2_GICD_CTLR_GRP0
                                            : GICV2_GICD_CTLR_GRP0 | GICV2_GICD_CTLR_GRP1;
}

/* GICC_CTLR in the views with both groups: EnableGrp0 (0), EnableGrp1 (1),
 * AckCtl (2), FIQEn (3), CBPR (4), the four bypass-disable bits (8:5), EOImodeS
 * (9) and EOImodeNS (10). In the Non-secure view bit 0 is EnableGrp1, bits 6:5
 * are the Group 1 bypass disables and bit 9 is EOImodeNS (IHI 0048B 4.4.1). */
#define GICV2_GICC_CTLR_GRP0 (1u << 0)
#define GICV2_GICC_CTLR_GRP1 (1u << 1)
#define GICV2_GICC_CTLR_ACK_CTL (1u << 2)
#define GICV2_GICC_CTLR_FIQ_EN (1u << 3)
/* The firmware's interrupt-bypass choice (FIQBypDis/IRQBypDis, IHI 0048B
 * 2.3.1), kept as found; the same bits Linux keeps (GICC_DIS_BYPASS_MASK). */
#define GICV2_GICC_CTLR_BYPASS_MASK 0x1E0u

/* The GICC_CTLR value for `groups`, keeping the bypass-disable bits of
 * `current`. Where both groups are enabled AckCtl is set, so GICC_IAR
 * acknowledges either group (without it GICC_IAR returns 1022 when the
 * highest-priority pending interrupt is Group 1, IHI 0048B 4.4.4). The IRQ
 * path can therefore acknowledge the Group 0 stop, which it handles, and the
 * FIQ path a Group 1 interrupt, which aarch64_fiq passes on. CBPR and every EOImode bit are clear:
 * one binary point, and GICC_EOIR both drops the priority and deactivates (the kernel writes no
 * GICC_DIR). */
static inline uint32_t gicv2_gicc_ctlr(gicv2_groups_t groups, uint32_t current) {
    uint32_t keep = current & GICV2_GICC_CTLR_BYPASS_MASK;
    switch (groups) {
    case GICV2_GROUPS_OWNED:
        return keep | GICV2_GICC_CTLR_GRP0 | GICV2_GICC_CTLR_GRP1 | GICV2_GICC_CTLR_ACK_CTL |
               GICV2_GICC_CTLR_FIQ_EN;
    case GICV2_GROUPS_ALL_GROUP1:
        return keep | GICV2_GICC_CTLR_GRP0 | GICV2_GICC_CTLR_GRP1 | GICV2_GICC_CTLR_ACK_CTL;
    case GICV2_GROUPS_ONE_GROUP:
    default:
        return keep | GICV2_GICC_CTLR_GRP0;
    }
}

/* Whether an SPI is made Group 1 (else Group 0): the group the kernel enabled.
 * In the Non-secure view the write is ignored and the SPI keeps the group the
 * firmware gave it, the one bit 0 enables. */
static inline int gicv2_spi_group1(gicv2_groups_t groups) {
    return groups != GICV2_GROUPS_ONE_GROUP;
}

/* GICD_SGIR.NSATT (bit 15): only a Secure write of a Group 1 SGI sets it --
 * the kernel owns the groups (OWNED or ALL_GROUP1) of a GIC that has the
 * Security Extensions (GICD_TYPER.SecurityExtn). Without them the bit is
 * reserved; from the Non-secure view it is ignored (IHI 0048B 4.3.15). */
#define GICV2_GICD_SGIR_NSATT (1u << 15)

static inline uint32_t gicv2_sgir_nsatt(gicv2_groups_t groups, int security_extn) {
    return (security_extn && groups != GICV2_GROUPS_ONE_GROUP) ? GICV2_GICD_SGIR_NSATT : 0u;
}
