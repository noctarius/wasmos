/* gicv2_aarch64.c - the GICv2 backend of gic_aarch64.h (ARM IHI 0048B): the
 * memory-mapped CPU interface, the banked SGI/PPI distributor registers, SGIs
 * through GICD_SGIR and SPI targets through GICD_ITARGETSR. A GICv1 is driven
 * the same way. The front end (gic_aarch64.c) owns the distributor's common
 * part.
 *
 * Interrupt groups. Where the kernel can assign groups -- a GIC without the
 * Security Extensions, as QEMU virt's (and KVM's virtual GICv2) is, or the
 * Secure view of one with them -- every interrupt is Group 1 but the stop SGI,
 * which is Group 0 and signalled as an FIQ (GICC_CTLR.FIQEn), so it reaches a
 * CPU spinning with PSTATE.I set, as on a GICv3 with one security state.
 * GICC_CTLR.AckCtl makes GICC_IAR acknowledge either group, so the IRQ and the
 * FIQ path read the same register (IHI 0048B 4.4.1, 3.7). Where it cannot --
 * the Non-secure view of a GIC with the Security Extensions (a GIC-400 behind
 * TF-A), or a virtual GIC whose groups are fixed -- GICD_IGROUPRn is RAZ/WI or
 * keeps its reset value; gicv2_dist_enable finds that out by writing the boot
 * CPU's GICD_IGROUPR0 and reading it back, enables the one group the kernel
 * sees through bit 0 of GICD_CTLR and GICC_CTLR, and the stop SGI is an
 * ordinary IRQ.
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

#define GICD_CTLR_ENABLE_GRP0 (1u << 0)
#define GICD_CTLR_ENABLE_GRP1 (1u << 1)
/* GICD_TYPER.CPUNumber, bits 7:5: implemented CPU interfaces - 1. */
#define GICD_TYPER_CPUS(typer) ((((typer) >> 5) & 0x7u) + 1u)
#define GICD_ITARGETSR 0x0800u
#define GICD_ITARGETSR_BANKED_WORDS 8u
#define GICD_SGIR 0x0F00u
/* TargetListFilter 0b01: every CPU interface but the requesting one. */
#define GICD_SGIR_TO_OTHERS (1u << 24)
/* NSATT: send the SGI only to interfaces where it is Group 1. Implemented only
 * with the Security Extensions; Secure writes need it for a Group 1 SGI. */
#define GICD_SGIR_NSATT (1u << 15)

#define GICC_CTLR 0x0000u
/* GICC_CTLR in the view where the kernel owns both groups; in the Non-secure
 * view bit 0 is EnableGrp1 and the others are reserved. */
#define GICC_CTLR_ENABLE_GRP0 (1u << 0)
#define GICC_CTLR_ENABLE_GRP1 (1u << 1)
#define GICC_CTLR_ACK_CTL (1u << 2)
#define GICC_CTLR_FIQ_EN (1u << 3)
#define GICC_PMR 0x0004u
#define GICC_BPR 0x0008u
#define GICC_IAR 0x000Cu
#define GICC_EOIR 0x0010u
/* GICC_IAR: INTID at 9:0, the requesting CPU of an SGI at 12:10; GICC_EOIR
 * takes the whole value back. */
#define GICC_IAR_INTID(v) ((v) & 0x3FFu)

/* QEMU virt's CPU interface until gicv2_set_cpu_interface. */
static uintptr_t g_gicc_base = (uintptr_t)(KERNEL_HIGHER_HALF_BASE | 0x08010000ULL);
/* Set by gic_v2_dist_enable when the kernel can assign interrupt groups. */
static uint8_t g_groups;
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

/* The banked SGI and PPI groups: Group 1, the stop SGI Group 0. */
#define GICV2_GROUPS_SGI_PPI (~(1u << GIC_SGI_STOP))

/* A GICv2 distributor has no register-write-pending bit: its writes take
 * effect in order. */
static void gicv2_dist_sync(void) {}

static void gicv2_dist_enable(void) {
    g_cpu_interfaces = GICD_TYPER_CPUS(arch_mmio_read32(g_gicd_base + GICD_TYPER));
    arch_mmio_write32(g_gicd_base + GICD_IGROUPR, GICV2_GROUPS_SGI_PPI);
    if (arch_mmio_read32(g_gicd_base + GICD_IGROUPR) == GICV2_GROUPS_SGI_PPI) {
        g_groups = 1;
        g_gic_stop_fiq = 1;
        arch_mmio_write32(g_gicd_base + GICD_CTLR, GICD_CTLR_ENABLE_GRP0 | GICD_CTLR_ENABLE_GRP1);
    } else {
        /* One group the kernel cannot change: bit 0 enables it in either view
         * (EnableGrp1 when Non-secure, EnableGrp0 when every interrupt is
         * Group 0). */
        arch_mmio_write32(g_gicd_base + GICD_IGROUPR, 0);
        arch_mmio_write32(g_gicd_base + GICD_CTLR, GICD_CTLR_ENABLE_GRP0);
    }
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
    /* Banked SGI/PPI state: disabled, Group 1 but the stop SGI. */
    arch_mmio_write32(g_gicd_base + GICD_ICENABLER, 0xFFFFFFFFu);
    if (g_groups) {
        arch_mmio_write32(g_gicd_base + GICD_IGROUPR, GICV2_GROUPS_SGI_PPI);
    }
    /* The stop request every CPU must be able to take. */
    arch_mmio_write8(g_gicd_base + GICD_IPRIORITYR + GIC_SGI_STOP, GIC_STOP_PRIORITY);
    arch_mmio_write32(g_gicd_base + GICD_ISENABLER, 1u << GIC_SGI_STOP);

    arch_mmio_write32(g_gicc_base + GICC_PMR, GIC_PMR_ALL);
    arch_mmio_write32(g_gicc_base + GICC_BPR, 0);
    if (g_groups) {
        /* As Group 0 the stop arrives as an FIQ, which this CPU takes from here
         * on: PSTATE.F stays clear outside the exception entry and exit
         * (aarch64_exception). */
        arch_mmio_write32(g_gicc_base + GICC_CTLR,
                          GICC_CTLR_ENABLE_GRP0 | GICC_CTLR_ENABLE_GRP1 | GICC_CTLR_ACK_CTL |
                              GICC_CTLR_FIQ_EN);
        __asm__ volatile("isb\n"
                         "msr daifclr, #1" ::
                             : "memory");
    } else {
        arch_mmio_write32(g_gicc_base + GICC_CTLR, GICC_CTLR_ENABLE_GRP0);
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
    gicv2_sgir(GICD_SGIR_TO_OTHERS | (g_groups ? GICD_SGIR_NSATT : 0u) | (intid & 0xFu));
}

static void gicv2_send_stop_fiq_others(void) {
    gicv2_sgir(GICD_SGIR_TO_OTHERS | GIC_SGI_STOP);
}

/* GICC_IAR acknowledges both groups (AckCtl, or one group only). The raw value
 * is kept per CPU and per exception kind, because GICC_EOIR must get an SGI's
 * requesting-CPU field back, and an FIQ can arrive between an IRQ's
 * acknowledge and its end. */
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
    .send_stop_fiq_others = gicv2_send_stop_fiq_others,
    .ack = gicv2_ack,
    .eoi = gicv2_eoi,
    .fiq_ack = gicv2_fiq_ack,
    .fiq_eoi = gicv2_fiq_eoi,
    .max_cpus = gicv2_max_cpus,
};
