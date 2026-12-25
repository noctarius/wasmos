/* gicv2_aarch64.c - the GICv2 backend of gic_aarch64.h (ARM IHI 0048B): the
 * memory-mapped CPU interface, the banked SGI/PPI distributor registers, SGIs
 * through GICD_SGIR and SPI targets through GICD_ITARGETSR. A GICv1 is driven
 * the same way. The front end (gic_aarch64.c) owns the distributor's common
 * part.
 *
 * Interrupt groups (gicv2_groups_aarch64.h). gicv2_dist_enable writes the boot
 * CPU's GICD_IGROUPR0 and reads it back, looking only at SGI bits. Where the
 * writes stick (OWNED: a GIC without the Security Extensions, as QEMU virt's
 * and KVM's virtual GICv2 are, or the Secure view of one with them) every
 * interrupt is Group 1 but the stop SGI, the diagnosis SGI and the diagnosis
 * doorbell SPI, which are Group 0 and signalled as FIQs (GICC_CTLR.FIQEn), so
 * they reach a CPU spinning with PSTATE.I set, as on a GICv3 with one security
 * state. Where every interrupt stays Group 1
 * (ALL_GROUP1) Group 1 is enabled. Where the kernel sees one group it cannot
 * change (ONE_GROUP: the Non-secure view of a GIC with the Security
 * Extensions, such as a GIC-400 behind TF-A, whose GICD_IGROUPRn are RAZ/WI, or
 * groups fixed at Group 0) bit 0 of GICD_CTLR and GICC_CTLR enables it. In the
 * last two the stop SGI is an ordinary IRQ. An SPI is put in the enabled group
 * (gic_spi_configure, g_gic_spi_group1).
 *
 * With both groups enabled GICC_CTLR.AckCtl is set and both paths acknowledge
 * through GICC_IAR, which returns the highest-priority pending interrupt of
 * either group (IHI 0048B 3.7, 4.4.1): the IRQ path can take the stop SGI
 * (aarch64_irq_dispatch handles it) and the FIQ path a Group 1 interrupt
 * (aarch64_fiq hands it to the IRQ dispatch, gicv2_irq_adopt_fiq).
 *
 * The CPU interface (GICC) sits at one physical address, banked per CPU, as do
 * the distributor's SGI and PPI words. A CPU's interface number -- the bit it
 * is in an SPI's GICD_ITARGETSR byte and in GICD_SGIR's target list -- need
 * not follow MPIDR_EL1; each CPU reads its own from the banked, read-only
 * GICD_ITARGETSR0..7 (IHI 0048B 4.3.12). There are at most eight. SPIs target
 * the boot CPU.
 *
 * TODO(#381): the distributor and CPU interface are reached through the
 * direct map, so a GIC above its device GiB (KERNEL_DIRECT_MAP_DEVICE_BYTES)
 * is refused rather than mapped. */
#include "arch/arch_mmio.h"
#include "arch/vm_layout.h"
#include "cpu_local.h"
#include "gic_aarch64.h"
#include "gic_backend_aarch64.h"
#include "gicv2_groups_aarch64.h"

/* GICD_TYPER.CPUNumber, bits 7:5: implemented CPU interfaces - 1;
 * SecurityExtn, bit 10. */
#define GICD_TYPER_CPUS(typer) ((((typer) >> 5) & 0x7u) + 1u)
#define GICD_TYPER_SECURITY_EXTN (1u << 10)
#define GICD_ITARGETSR 0x0800u
#define GICD_ITARGETSR_BANKED_WORDS 8u
#define GICD_SGIR 0x0F00u
#define GICD_ISPENDR 0x0200u
/* GICD_SPENDSGIRn: one byte per SGI, one bit per requesting CPU interface. */
#define GICD_SPENDSGIR 0x0F20u
/* TargetListFilter 0b01: every CPU interface but the requesting one. */
#define GICD_SGIR_TO_OTHERS (1u << 24)

#define GICC_CTLR 0x0000u
#define GICC_PMR 0x0004u
#define GICC_BPR 0x0008u
#define GICC_IAR 0x000Cu
#define GICC_EOIR 0x0010u
/* GICC_IAR: INTID at 9:0, the requesting CPU of an SGI at 12:10; GICC_EOIR
 * takes the whole value back. */
#define GICC_IAR_INTID(v) ((v) & 0x3FFu)
#define GICC_IAR_CPUID(v) (((v) >> 10) & 0x7u)

/* QEMU virt's CPU interface until gicv2_set_cpu_interface. */
static uintptr_t g_gicc_base = (uintptr_t)(KERNEL_HIGHER_HALF_BASE | 0x08010000ULL);
/* What the kernel does with the interrupt groups (gicv2_dist_enable); written
 * once on the boot CPU before any secondary starts. */
static gicv2_groups_t g_groups = GICV2_GROUPS_ONE_GROUP;
/* GICD_TYPER.SecurityExtn. */
static int g_security_extn;
/* Implemented CPU interfaces (GICD_TYPER.CPUNumber + 1). */
static uint32_t g_cpu_interfaces = 1u;

int gicv2_set_cpu_interface(uint64_t phys) {
    /* GICC_CTLR..GICC_DIR span 8 KiB. */
    if (!gic_window_reachable(phys, 0x2000u)) {
        return -1;
    }
    g_gicc_base = (uintptr_t)(KERNEL_HIGHER_HALF_BASE | phys);
    return 0;
}

/* A GICv2 distributor has no register-write-pending bit: its writes take
 * effect in order. */
static void gicv2_dist_sync(void) {}

static void gicv2_dist_enable(void) {
    uint32_t typer = arch_mmio_read32(g_gicd_base + GICD_TYPER);
    g_cpu_interfaces = GICD_TYPER_CPUS(typer);
    g_security_extn = (typer & GICD_TYPER_SECURITY_EXTN) != 0u;
    arch_mmio_write32(g_gicd_base + GICD_IGROUPR, GICV2_IGROUPR0_PROBE);
    g_groups = gicv2_groups_from_probe(arch_mmio_read32(g_gicd_base + GICD_IGROUPR));
    if (g_groups == GICV2_GROUPS_ONE_GROUP) {
        /* Group 0 throughout where the bits are writable at all. */
        arch_mmio_write32(g_gicd_base + GICD_IGROUPR, 0);
    }
    g_gic_stop_fiq = g_groups == GICV2_GROUPS_OWNED;
    g_gic_spi_group1 = (uint8_t)gicv2_spi_group1(g_groups);
    arch_mmio_write32(g_gicd_base + GICD_CTLR, gicv2_gicd_ctlr(g_groups));
}

/* The calling CPU's interface bit: any non-zero byte of the banked
 * GICD_ITARGETSR0..7, each of which reads as that bit. A GIC with a single CPU
 * interface implements them RAZ/WI; its interface is bit 0. */
static uint8_t gicv2_this_cpu_target(void) {
    for (uint32_t i = 0; i < GICD_ITARGETSR_BANKED_WORDS; ++i) {
        uint32_t word = arch_mmio_read32(g_gicd_base + GICD_ITARGETSR + (uintptr_t)i * 4u);
        for (uint32_t b = 0; b < 4u; ++b) {
            uint8_t target = (uint8_t)(word >> (b * 8u));
            if (target != 0u) {
                return target;
            }
        }
    }
    return 1u;
}

static int gicv2_cpu_init(void) {
    cpu_local()->arch.gic_cpu_target = gicv2_this_cpu_target();
    /* Banked SGI/PPI state: disabled, Group 1 but the stop SGI where the kernel
     * owns the groups. */
    arch_mmio_write32(g_gicd_base + GICD_ICENABLER, 0xFFFFFFFFu);
    if (g_groups == GICV2_GROUPS_OWNED) {
        arch_mmio_write32(g_gicd_base + GICD_IGROUPR, GICV2_IGROUPR0_PROBE);
    }
    /* The stop request and the diagnosis request every CPU must be able to
     * take. */
    arch_mmio_write8(g_gicd_base + GICD_IPRIORITYR + GIC_SGI_STOP, GIC_STOP_PRIORITY);
    arch_mmio_write8(g_gicd_base + GICD_IPRIORITYR + GIC_SGI_DIAG, GIC_DIAG_PRIORITY);
    arch_mmio_write32(g_gicd_base + GICD_ISENABLER, (1u << GIC_SGI_STOP) | (1u << GIC_SGI_DIAG));

    arch_mmio_write32(g_gicc_base + GICC_PMR, GIC_PMR_ALL);
    arch_mmio_write32(g_gicc_base + GICC_BPR, 0);
    uint32_t ctlr = arch_mmio_read32(g_gicc_base + GICC_CTLR);
    arch_mmio_write32(g_gicc_base + GICC_CTLR, gicv2_gicc_ctlr(g_groups, ctlr));
    if (g_gic_stop_fiq) {
        /* As Group 0 the stop arrives as an FIQ, which this CPU takes from here
         * on: PSTATE.F stays clear outside the exception entry and exit
         * (aarch64_exception). */
        __asm__ volatile("isb\n"
                         "msr daifclr, #1" ::
                             : "memory");
    }
    return 0;
}

static void gicv2_enable_ppi(uint32_t intid) {
    arch_mmio_write8(g_gicd_base + GICD_IPRIORITYR + intid, GIC_DEFAULT_PRIORITY);
    arch_mmio_write32(g_gicd_base + GICD_ISENABLER, 1u << intid);
}

static void gicv2_spi_route(uint32_t intid) {
    arch_mmio_write8(g_gicd_base + GICD_ITARGETSR + intid, g_cpus[0].arch.gic_cpu_target);
}

/* GICD_SGIR write; the barrier orders the caller's prior stores before the SGI
 * is generated. */
static void gicv2_sgir(uint32_t value) {
    __asm__ volatile("dsb ishst" ::: "memory");
    arch_mmio_write32(g_gicd_base + GICD_SGIR, value);
}

static void gicv2_send_sgi_others(uint32_t intid) {
    gicv2_sgir(GICD_SGIR_TO_OTHERS | gicv2_sgir_nsatt(g_groups, g_security_extn) | (intid & 0xFu));
}

static void gicv2_send_fiq_sgi_others(uint32_t intid) {
    gicv2_sgir(GICD_SGIR_TO_OTHERS | (intid & 0xFu));
}

/* The raw acknowledge value is kept per CPU and per exception kind, because
 * the end-of-interrupt register must get an SGI's requesting-CPU field back,
 * and an FIQ can arrive between an IRQ's acknowledge and its end. */
static uint32_t gicv2_ack(void) {
    uint32_t iar = arch_mmio_read32(g_gicc_base + GICC_IAR);
    cpu_local()->arch.gicc_irq_iar = iar;
    return GICC_IAR_INTID(iar);
}

static void gicv2_eoi(uint32_t intid) {
    uint32_t iar = cpu_local()->arch.gicc_irq_iar;
    arch_mmio_write32(g_gicc_base + GICC_EOIR, GICC_IAR_INTID(iar) == intid ? iar : intid);
}

static uint32_t gicv2_fiq_ack(void) {
    uint32_t iar = arch_mmio_read32(g_gicc_base + GICC_IAR);
    cpu_local()->arch.gicc_fiq_iar = iar;
    return GICC_IAR_INTID(iar);
}

static void gicv2_fiq_eoi(uint32_t intid) {
    uint32_t iar = cpu_local()->arch.gicc_fiq_iar;
    arch_mmio_write32(g_gicc_base + GICC_EOIR, GICC_IAR_INTID(iar) == intid ? iar : intid);
}

/* A Group 1 interrupt the FIQ path acknowledged (AckCtl) is ended by the IRQ
 * dispatch through gicv2_eoi, so its raw value moves to the IRQ slot for the
 * while. The FIQ handler runs with IRQs and FIQs masked, so no IRQ path on this
 * CPU uses the slot until gicv2_irq_restore puts back the value of an IRQ the
 * FIQ interrupted between its acknowledge and its end. */
static uint32_t gicv2_irq_adopt_fiq(void) {
    uint32_t saved = cpu_local()->arch.gicc_irq_iar;
    cpu_local()->arch.gicc_irq_iar = cpu_local()->arch.gicc_fiq_iar;
    return saved;
}

static void gicv2_irq_restore(uint32_t saved) {
    cpu_local()->arch.gicc_irq_iar = saved;
}

/* Pending again before the end: an SGI through GICD_SPENDSGIRn with the
 * requesting CPU the acknowledge reported, a PPI or SPI through GICD_ISPENDRn
 * (IHI 0048B 4.3.7, 4.3.18). Both write only this CPU's banked state for an SGI
 * or PPI. */
static void gicv2_fiq_repend(uint32_t intid) {
    uint32_t iar = cpu_local()->arch.gicc_fiq_iar;
    if (intid < 16u) {
        arch_mmio_write8(g_gicd_base + GICD_SPENDSGIR + intid,
                         (uint8_t)(1u << GICC_IAR_CPUID(iar)));
    } else {
        arch_mmio_write32(g_gicd_base + GICD_ISPENDR + (uintptr_t)(intid / 32u) * 4u,
                          1u << (intid % 32u));
    }
    gicv2_fiq_eoi(intid);
}

static uint32_t gicv2_max_cpus(void) {
    return g_cpu_interfaces;
}

const gic_backend_t gic_v2_backend = {
    .dist_enable = gicv2_dist_enable,
    .dist_sync = gicv2_dist_sync,
    .cpu_init = gicv2_cpu_init,
    .enable_ppi = gicv2_enable_ppi,
    .spi_route = gicv2_spi_route,
    .send_sgi_others = gicv2_send_sgi_others,
    .send_fiq_sgi_others = gicv2_send_fiq_sgi_others,
    .ack = gicv2_ack,
    .eoi = gicv2_eoi,
    .fiq_ack = gicv2_fiq_ack,
    .fiq_eoi = gicv2_fiq_eoi,
    .irq_adopt_fiq = gicv2_irq_adopt_fiq,
    .irq_restore = gicv2_irq_restore,
    .fiq_repend = gicv2_fiq_repend,
    .max_cpus = gicv2_max_cpus,
};
