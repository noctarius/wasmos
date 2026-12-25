/* gic_backend_aarch64.h - what the GIC front end (gic_aarch64.c) shares with
 * its two backends, gicv3_aarch64.c and gicv2_aarch64.c. Private to those three
 * files; everything else calls the gic_* interface of gic_aarch64.h. */
#pragma once

#include <stdint.h>

#include "acpi_aarch64.h"

/* Distributor registers laid out alike by both architectures (IHI 0048B 4.3,
 * IHI 0069 12.9). On a GICv2 the SGI and PPI words (index 0) of IGROUPR,
 * ISENABLER, ICENABLER and IPRIORITYR are banked per CPU interface. */
#define GICD_CTLR 0x0000u
#define GICD_TYPER 0x0004u
#define GICD_IGROUPR 0x0080u
#define GICD_ISENABLER 0x0100u
#define GICD_ICENABLER 0x0180u
#define GICD_ISPENDR 0x0200u
#define GICD_IPRIORITYR 0x0400u
#define GICD_ICFGR 0x0C00u
/* GICv3 only: the group modifier (IHI 0069 12.9.15); RAZ/WI with GICD_CTLR.DS
 * set, where Group 0 is the only other group. */
#define GICD_IGRPMODR 0x0D00u

/* Lower values are higher priority; PMR 0xF0 lets every priority below it
 * through. Both architectures implement at least the top four priority bits. */
#define GIC_DEFAULT_PRIORITY 0x80u
/* The stop SGI's priority, strictly higher (numerically lower) than every
 * other interrupt's: a CPU inside a handler runs at that interrupt's priority
 * until its end of interrupt, and the GIC signals only a higher-priority one,
 * so at GIC_DEFAULT_PRIORITY the stop would not reach a CPU stuck there. */
#define GIC_STOP_PRIORITY 0x40u
/* The diagnosis SGI's and doorbell SPI's priority: above every IRQ, so they
 * reach a CPU inside an IRQ handler, and below the stop, which a GIC presents
 * first when both are pending. */
#define GIC_DIAG_PRIORITY 0x60u
#define GIC_PMR_ALL 0xF0u

/* The distributor, as a kernel VA (gic_set_platform; QEMU virt's until then). */
extern uintptr_t g_gicd_base;
/* Set by the backend's dist_enable when the stop SGI is Group 0 (an FIQ).
 * Written once on the boot CPU before any secondary starts. */
extern uint8_t g_gic_stop_fiq;

/* Whether gic_spi_configure makes an SPI Group 1 (set) or Group 0 (clear): the
 * group the backend's dist_enable enabled. 1 on a GICv3; written once on the
 * boot CPU before any SPI is configured. */
extern uint8_t g_gic_spi_group1;

/* Whether [phys, phys + bytes) lies in the direct map's device GiB. */
int gic_window_reachable(uint64_t phys, uint64_t bytes);

/* One GIC architecture. The front end owns the distributor's common part --
 * disabling it and its SPIs, priority, group and trigger of an SPI, enable and
 * disable -- and calls these for the rest. */
typedef struct {
    /* With the distributor off and every SPI disabled: enable it, choosing the
     * interrupt groups and setting g_gic_stop_fiq. */
    void (*dist_enable)(void);
    /* Wait until a distributor write has taken effect (GICv3 GICD_CTLR.RWP). */
    void (*dist_sync)(void);
    int (*cpu_init)(void);
    void (*enable_ppi)(uint32_t intid);
    /* Route SPI `intid` to the boot CPU. */
    void (*spi_route)(uint32_t intid);
    void (*send_sgi_others)(uint32_t intid);
    /* Raise SGI `intid` as Group 0 on every CPU but the caller. Called only
     * when g_gic_stop_fiq is set. */
    void (*send_fiq_sgi_others)(uint32_t intid);
    uint32_t (*ack)(void);
    void (*eoi)(uint32_t intid);
    uint32_t (*fiq_ack)(void);
    void (*fiq_eoi)(uint32_t intid);
    /* gic_irq_adopt_fiq / gic_irq_restore / gic_fiq_repend; NULL where fiq_ack
     * returns Group 0 interrupts only (GICv3 ICC_IAR0_EL1). */
    uint32_t (*irq_adopt_fiq)(void);
    void (*irq_restore)(uint32_t saved);
    void (*fiq_repend)(uint32_t intid);
    uint32_t (*max_cpus)(void);
} gic_backend_t;

extern const gic_backend_t gic_v3_backend;
extern const gic_backend_t gic_v2_backend;

/* GICv3: the MADT each CPU's redistributor is looked up in, or 0 for QEMU
 * virt's redistributor range. */
void gicv3_set_madt(const acpi_sdt_header_t* madt);

/* GICv2: use the CPU interface at physical `phys` in place of QEMU virt's.
 * Returns 0, or -1 when it lies outside the direct map's device GiB. */
int gicv2_set_cpu_interface(uint64_t phys);
