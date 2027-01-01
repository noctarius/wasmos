/* gic_aarch64.h - the GIC interrupt controller (arm64 port): one interface over
 * a GICv3 (ARM IHI 0069, gicv3_aarch64.c) and a GICv2 (ARM IHI 0048B,
 * gicv2_aarch64.c), the backend chosen at boot from the ACPI MADT's
 * distributor entry (gic_aarch64.c). Private to arch/aarch64. INTIDs are the
 * same in both architectures: 0-15 SGIs, 16-31 PPIs (per CPU), 32-1019 SPIs,
 * 1020-1023 special; only a GICv3 has LPIs (8192 and up). */
#pragma once

#include <stdint.h>

#include "acpi_aarch64.h"

#define GIC_INTID_SPURIOUS 1023u
/* INTIDs 1020..1023 are special: no interrupt to handle or end. */
#define GIC_INTID_SPECIAL_FIRST 1020u

/* Use the GIC the MADT describes in place of QEMU virt's: its distributor, the
 * GIC version its GICD entry declares, the GICv2 CPU interface its GICC entries
 * name, and, on a GICv3, each CPU's redistributor looked up in `madt` (its GICR
 * discovery ranges, or that CPU's GICC entry). Call before gic_init. Returns 0,
 * or -1 when kernel_device_map refuses or cannot map the distributor
 * (arch/aarch64/device_map.h), leaving QEMU virt's addresses in place. */
int gic_set_platform(const acpi_gic_t* gic, const acpi_sdt_header_t* madt);

/* Choose the backend, bring the distributor up with every SPI disabled, then
 * the boot CPU's own part (gic_cpu_init). The backend is the GIC version the
 * MADT declares, or, where it declares none or an unknown one (or there is no MADT), the
 * distributor's GICD_PIDR2.ArchRev (gic_select_version). Call once on the boot
 * CPU, with IRQs masked, before any other gic_* call but gic_set_platform. */
void gic_init(void);

/* Bring up the calling CPU's part of the controller with every SGI and PPI
 * disabled but the stop and diagnosis SGIs, and Group 1 -- those two Group 0
 * where they are FIQs -- enable its CPU interface, and unmask FIQs where they
 * are. On a GICv3 that
 * means finding its redistributor among the frames the MADT describes by
 * matching MPIDR_EL1 against GICR_TYPER, recording it in
 * cpu_local()->arch.gicr_base and waking it; on a GICv2, reading its CPU
 * interface number from the banked GICD_ITARGETSR0..7 into
 * cpu_local()->arch.gic_cpu_target. Returns 0, or -1 when no redistributor
 * carries this CPU's affinity (GICv3). Every CPU runs it once, with IRQs
 * masked, before taking an interrupt; cpu_local() must already resolve to the
 * CPU's own slot. */
int gic_cpu_init(void);

/* The architecture of the backend gic_init chose: 2 (GICv1 and GICv2) or 3
 * (GICv3 and GICv4). 3 before gic_init. */
uint32_t gic_version(void);

/* How many CPUs the controller can deliver interrupts to: a GICv2's CPU
 * interfaces (GICD_TYPER.CPUNumber + 1, at most 8; IHI 0048B 4.3.2), or
 * UINT32_MAX on a GICv3, whose affinity routing has no such bound. Valid after
 * gic_init. */
uint32_t gic_max_cpus(void);

/* Enable a PPI (16..31) on the calling CPU at the default priority. */
void gic_enable_ppi(uint32_t intid);

/* SGI a secondary-CPU stop request is sent as (arch_stop_other_cpus). */
#define GIC_SGI_STOP 1u
/* SGI a diagnosis dump asks every other CPU for its state with
 * (arch_diag_signal_others, diag_cpus.h). Separate from the stop, so the stop
 * stays a pure stop and an asked CPU records itself and returns. */
#define GIC_SGI_DIAG 2u

/* Raise SGI `intid` (0..15) as Group 1 on every CPU but the caller. */
void gic_send_sgi_others(uint32_t intid);

/* Raise the stop SGI on every CPU but the caller: Group 0, taken as an FIQ even
 * with IRQs masked, where the kernel can assign interrupt groups and Group 0 is
 * signalled as an FIQ (a GIC with one security state, or the Secure view of
 * one with two); Group 1 otherwise. Enabled on each CPU by gic_cpu_init; a
 * no-op before gic_init. */
void gic_send_stop_others(void);

/* Raise the diagnosis SGI on every CPU but the caller, in the stop SGI's group:
 * Group 0, an FIQ, where g_gic_stop_fiq says the kernel owns the groups, Group 1
 * otherwise. Enabled on each CPU by gic_cpu_init; a no-op before gic_init.
 * Callable from an FIQ: one register write. */
void gic_send_diag_others(void);

/* Acknowledge the interrupt an FIQ signals and return its INTID; signal its
 * end. The FIQ counterparts of gic_ack/gic_eoi. A GICv3 acknowledges Group 0
 * only (ICC_IAR0_EL1); a GICv2 with both groups enabled acknowledges the
 * highest-priority pending interrupt of either group (GICC_CTLR.AckCtl), so it
 * can return a Group 1 interrupt. */
uint32_t gic_fiq_ack(void);
void gic_fiq_eoi(uint32_t intid);

/* Make the interrupt gic_fiq_ack last returned on this CPU the one gic_eoi
 * ends, so the IRQ dispatch can handle a Group 1 interrupt the FIQ path
 * acknowledged; returns the state gic_irq_restore puts back afterwards (an IRQ
 * the FIQ interrupted between its acknowledge and its end). Called with IRQs
 * and FIQs masked. */
uint32_t gic_irq_adopt_fiq(void);
void gic_irq_restore(uint32_t saved);

/* Make the interrupt gic_fiq_ack last returned on this CPU pending again and
 * end it, so the IRQ path takes it once this CPU unmasks IRQs. */
void gic_fiq_repend(uint32_t intid);

/* Acknowledge the highest-priority pending interrupt and return its INTID
 * (GIC_INTID_SPURIOUS and the other special values when there is none). */
uint32_t gic_ack(void);

/* Signal the end of the interrupt gic_ack last returned on this CPU. */
void gic_eoi(uint32_t intid);

/* SPI range (shared peripheral interrupts; IHI 0069 2.2.1, IHI 0048B 2.2.1). */
#define GIC_SPI_FIRST 32u
#define GIC_SPI_END 1020u

/* Whether intid is an SPI the distributor implements. */
int gic_spi_valid(uint32_t intid);

/* Make SPI `intid` a Group 1 interrupt routed to the boot CPU (whichever CPU
 * the caller runs on) at the default priority, level-sensitive (`level`
 * non-zero) or edge-triggered, and leave it disabled. Callable concurrently:
 * the read-modify-write of the registers SPIs share is serialised here. */
void gic_spi_configure(uint32_t intid, int level);

/* Make SPI `intid` the kernel's diagnosis doorbell (diag_doorbell_aarch64.c):
 * routed to the boot CPU at GIC_DIAG_PRIORITY, level-sensitive (`level`
 * non-zero) or edge-triggered, and in the stop SGI's group -- Group 0, taken as
 * an FIQ even with IRQs masked, where the kernel owns the groups (its group
 * lives in the distributor: GICD_IGROUPR, and GICD_IGRPMODR on a GICv3), Group
 * 1 otherwise. Returns 1 when the SPI is Group 0. Leaves it disabled. */
int gic_spi_configure_diag(uint32_t intid, int level);

/* Enable / disable delivery of SPI `intid` at the distributor. */
void gic_spi_enable(uint32_t intid);
void gic_spi_disable(uint32_t intid);

/* Whether SPI `intid` is enabled at the distributor. */
int gic_spi_enabled(uint32_t intid);

/* Make SPI `intid` pending at the distributor (GICD_ISPENDR), as its device
 * asserting the line would. A level-sensitive SPI set pending this way stays
 * pending until a CPU acknowledges it (IHI 0069 4.1, IHI 0048B 3.2.4). */
void gic_spi_set_pending(uint32_t intid);

/* The backend for one GIC architecture number (ACPI_GIC_VERSION_*, which
 * GICD_PIDR2.ArchRev shares: 1 GICv1, 2 GICv2, 3 GICv3, 4 GICv4; IHI 0048B
 * 4.3.26, IHI 0069 12.1.13): 2 for a GICv1 or GICv2, 3 for a GICv3 or GICv4,
 * 0 for any other value. */
static inline uint32_t gic_backend_for(uint32_t v) {
    if (v == ACPI_GIC_VERSION_V1 || v == ACPI_GIC_VERSION_V2) {
        return 2u;
    }
    if (v == ACPI_GIC_VERSION_V3 || v == ACPI_GIC_VERSION_V4) {
        return 3u;
    }
    return 0u;
}

/* The GIC architecture a platform's controller implements: the MADT GICD
 * entry's version where it names one the kernel drives, else -- absent (0) or
 * unknown -- the distributor's GICD_PIDR2.ArchRev. Returns 2 or 3
 * (gic_backend_for), and 0 when neither names an architecture the kernel
 * drives. A caller passes arch_rev 0 to ask whether the MADT alone decides.
 * Pure, so the host unit suite runs it. */
static inline uint32_t gic_select_version(uint8_t madt_version, uint32_t arch_rev) {
    uint32_t from_madt = gic_backend_for(madt_version);
    return from_madt != 0u ? from_madt : gic_backend_for(arch_rev);
}

/* GICv3 only, for the ITS (its_aarch64.c), which a GICv2 does not have. */

/* First LPI INTID (GICv3: 8192 and up are LPIs). */
#define GIC_LPI_BASE 8192u

/* Physical address of the boot CPU's redistributor (RD_base), and its
 * GICR_TYPER.Processor_Number: the two forms an ITS collection target takes,
 * selected by GITS_TYPER.PTA. */
uint64_t gic_redistributor_phys(void);
uint32_t gic_redistributor_processor_number(void);

/* Enable LPIs on the boot CPU's redistributor, with the LPI configuration table
 * at `prop_phys` covering INTIDs below 2^id_bits and the pending table at
 * `pend_phys` (64 KiB aligned, zeroed). Returns 0, or -1 when the
 * redistributor implements no LPIs. Call once, before any LPI is mapped. */
int gic_lpi_enable(uint64_t prop_phys, uint32_t id_bits, uint64_t pend_phys);
