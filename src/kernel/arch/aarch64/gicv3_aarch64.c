/* gicv3_aarch64.c - the GICv3 backend of gic_aarch64.h: affinity routing,
 * each CPU's redistributor, and the system-register CPU interface (ARM IHI
 * 0069). The front end (gic_aarch64.c) owns the distributor's common part.
 *
 * Every interrupt is Group 1 with affinity routing, except the stop SGI, the
 * diagnosis SGI and the diagnosis doorbell SPI (gic_spi_configure_diag). The
 * machine has one security state (QEMU virt without secure=on reports
 * GICD_CTLR.DS = 1), so the non-secure view is the whole controller -- and
 * Group 0 is then signalled to EL1 as an FIQ. Those three are Group 0 on such a
 * controller: the kernel masks only PSTATE.I, so they reach a CPU that spins
 * with interrupts masked. With two security states Group 0 belongs to the
 * secure world and they stay ordinary Group 1 interrupts (#382).
 *
 * Each CPU has its own redistributor; gic_cpu_init finds it -- in the MADT's
 * GICR discovery ranges, or, where it has none, at the frame the CPU's GICC
 * entry names -- and records it in cpu_local, and every redistributor access
 * below goes through the calling CPU's frame. Device interrupts (SPIs) and the
 * ITS collection target the boot CPU.
 *
 * TODO(#381): the distributor and the redistributors are reached through the
 * direct map, so a GIC above its device GiB (KERNEL_DIRECT_MAP_DEVICE_BYTES) is
 * refused rather than mapped. */
#include "gic_aarch64.h"

#include "arch/arch_cpu.h"
#include "arch/arch_mmio.h"
#include "arch/vm_layout.h"
#include "acpi_aarch64.h"
#include "cpu_local.h"
#include "gic_backend_aarch64.h"

/* QEMU virt's redistributor range, searched while there is no MADT. */
#define GICR_VIRT_PHYS 0x080A0000ULL
/* The MADT the redistributors are looked up in (gicv3_set_madt), or 0. */
static const acpi_sdt_header_t* g_madt;
#define GICD_BASE g_gicd_base
/* The calling CPU's redistributor frame (RD_base) and its SGI/PPI frame. */
#define GICR_BASE (cpu_local()->arch.gicr_base)
#define GICR_SGI_BASE (GICR_BASE + 0x10000ULL)
/* Redistributor frames per CPU: RD_base + SGI_base, plus VLPI_base and a
 * reserved frame when GICR_TYPER.VLPIS is set (GICv3 9.10). */
#define GICR_FRAME_STRIDE 0x20000ULL
#define GICR_FRAME_STRIDE_VLPI 0x40000ULL
/* Bound on the walk; QEMU virt's region holds 123 redistributors. */
#define GICR_MAX_FRAMES 128u

#define GICD_CTLR_RWP (1u << 31)
#define GICD_CTLR_ARE (1u << 4)
#define GICD_CTLR_ENABLE_G1 (1u << 1)
/* GICD_CTLR with DS = 1 (single security state view). */
#define GICD_CTLR_ENABLE_G0 (1u << 0)
#define GICD_CTLR_DS (1u << 6)
#define GICD_IROUTER 0x6000u

#define GICR_CTLR 0x0000u
#define GICR_CTLR_ENABLE_LPIS (1u << 0)
#define GICR_TYPER 0x0008u
#define GICR_TYPER_PLPIS (1ULL << 0)
#define GICR_TYPER_VLPIS (1ULL << 1)
#define GICR_TYPER_LAST (1ULL << 4)
#define GICR_PROPBASER 0x0070u
#define GICR_PENDBASER 0x0078u
/* Normal inner write-back read/write-allocate (0b111 at bits 9:7), inner
 * shareable (0b01 at bits 11:10): the attributes the GIC reads the LPI tables
 * with, matching the kernel's own mapping of them. */
#define GICR_BASER_CACHE_WB (7ULL << 7)
#define GICR_BASER_SHARE_INNER (1ULL << 10)
#define GICR_PENDBASER_PTZ (1ULL << 62)
#define GICR_WAKER 0x0014u
#define GICR_WAKER_PROCESSOR_SLEEP (1u << 1)
#define GICR_WAKER_CHILDREN_ASLEEP (1u << 2)
#define GICR_IGROUPR0 0x0080u
#define GICR_ISENABLER0 0x0100u
#define GICR_ICENABLER0 0x0180u
#define GICR_IPRIORITYR 0x0400u

static void gicd_wait_rwp(void) {
    while (arch_mmio_read32((uintptr_t)(GICD_BASE + GICD_CTLR)) & GICD_CTLR_RWP) {
        arch_cpu_relax();
    }
}

void gicv3_set_madt(const acpi_sdt_header_t* madt) {
    g_madt = madt;
}

/* Affinity routing and Group 1, plus Group 0 -- the stop SGI as an FIQ -- on a
 * controller with one security state (GICD_CTLR.DS). */
static void gicv3_dist_enable(void) {
    arch_mmio_write32((uintptr_t)(GICD_BASE + GICD_CTLR), GICD_CTLR_ARE | GICD_CTLR_ENABLE_G1);
    gicd_wait_rwp();
    if (arch_mmio_read32((uintptr_t)(GICD_BASE + GICD_CTLR)) & GICD_CTLR_DS) {
        arch_mmio_write32((uintptr_t)(GICD_BASE + GICD_CTLR),
                          GICD_CTLR_ARE | GICD_CTLR_ENABLE_G1 | GICD_CTLR_ENABLE_G0);
        gicd_wait_rwp();
        g_gic_stop_fiq = 1;
    }
}

/* A 64-bit redistributor register (GICR_TYPER, GICR_PROPBASER, GICR_PENDBASER)
 * is accessed with one 64-bit access, as Linux does (gic_read_typer): QEMU's
 * HVF GICv3 on Apple silicon answers a 32-bit read of either half of
 * GICR_TYPER with 0 (#998), which hides every redistributor's affinity. The
 * barriers are arch_mmio_read32's. */
static uint64_t gicr_frame_read64(uintptr_t frame, uint32_t reg) {
    uint64_t value;
    __asm__ volatile("dmb osh\n"
                     "ldr %0, [%1]\n"
                     "dmb osh"
                     : "=r"(value)
                     : "r"(frame + reg)
                     : "memory");
    return value;
}

static void gicr_frame_write64(uintptr_t frame, uint32_t reg, uint64_t value) {
    __asm__ volatile("dmb osh\n"
                     "str %0, [%1]\n"
                     "dmb osh" ::"r"(value),
                     "r"(frame + reg)
                     : "memory");
}

/* The redistributor frame in [phys, phys + bytes) whose GICR_TYPER.Affinity_Value
 * (bits 63:32: Aff3, Aff2, Aff1, Aff0) is `affinity`, or 0. A `bytes` of 0
 * leaves the walk bounded by GICR_TYPER.Last alone; a range outside the direct
 * map's device GiB is not walked. */
static uintptr_t gicr_walk(uint64_t phys, uint64_t bytes, uint32_t affinity) {
    if (!gic_window_reachable(phys, bytes != 0u ? bytes : GICR_FRAME_STRIDE)) {
        return 0;
    }
    uintptr_t start = (uintptr_t)(KERNEL_HIGHER_HALF_BASE | phys);
    uintptr_t frame = start;
    for (uint32_t i = 0; i < GICR_MAX_FRAMES; ++i) {
        if (bytes != 0u && frame - start >= (uintptr_t)bytes) {
            break;
        }
        uint64_t typer = gicr_frame_read64(frame, GICR_TYPER);
        if ((uint32_t)(typer >> 32) == affinity) {
            return frame;
        }
        if (typer & GICR_TYPER_LAST) {
            break;
        }
        frame += (typer & GICR_TYPER_VLPIS) ? GICR_FRAME_STRIDE_VLPI : GICR_FRAME_STRIDE;
    }
    return 0;
}

/* The redistributor of the CPU with affinity `mpidr`, or 0: searched in every
 * GICR discovery range the MADT lists, or, when it lists none, at the frame
 * that CPU's GICC entry names (a GICC-described redistributor need not sit in
 * a contiguous run with the others). Without a MADT, QEMU virt's range. */
static uintptr_t gicr_find(uint64_t mpidr) {
    uint32_t affinity = (uint32_t)(((mpidr >> 32) & 0xFFu) << 24 | (mpidr & 0xFFFFFFu));
    if (!g_madt) {
        return gicr_walk(GICR_VIRT_PHYS, 0, affinity);
    }
    uint64_t base = 0;
    uint64_t bytes = 0;
    uint32_t index = 0;
    for (; acpi_madt_gicr_range(g_madt, index, &base, &bytes) == 0; ++index) {
        uintptr_t frame = gicr_walk(base, bytes, affinity);
        if (frame) {
            return frame;
        }
    }
    if (index == 0u && acpi_madt_gicc_redistributor(g_madt, mpidr, &base) == 0) {
        return gicr_walk(base, GICR_FRAME_STRIDE, affinity);
    }
    return 0;
}

static int gicv3_cpu_init(void) {
    uint64_t mpidr;
    __asm__ volatile("mrs %0, mpidr_el1" : "=r"(mpidr));
    uintptr_t frame = gicr_find(mpidr);
    if (!frame) {
        return -1;
    }
    cpu_local()->arch.gicr_base = frame;

    /* Redistributor: wake it, then SGIs and PPIs Group 1, disabled. */
    uint32_t waker = arch_mmio_read32((uintptr_t)(GICR_BASE + GICR_WAKER));
    arch_mmio_write32((uintptr_t)(GICR_BASE + GICR_WAKER), waker & ~GICR_WAKER_PROCESSOR_SLEEP);
    while (arch_mmio_read32((uintptr_t)(GICR_BASE + GICR_WAKER)) & GICR_WAKER_CHILDREN_ASLEEP) {
        arch_cpu_relax();
    }
    arch_mmio_write32((uintptr_t)(GICR_SGI_BASE + GICR_ICENABLER0), 0xFFFFFFFFu);
    uint32_t group1 = g_gic_stop_fiq ? ~((1u << GIC_SGI_STOP) | (1u << GIC_SGI_DIAG)) : 0xFFFFFFFFu;
    arch_mmio_write32((uintptr_t)(GICR_SGI_BASE + GICR_IGROUPR0), group1);

    /* CPU interface through system registers (ICC_SRE_EL1.SRE). */
    uint64_t sre;
    __asm__ volatile("mrs %0, icc_sre_el1" : "=r"(sre));
    __asm__ volatile("msr icc_sre_el1, %0\n"
                     "isb" ::"r"(sre | 1u)
                     : "memory");
    __asm__ volatile("msr icc_pmr_el1, %0\n"
                     "msr icc_bpr1_el1, xzr\n"
                     "msr icc_igrpen1_el1, %1\n"
                     "isb" ::"r"((uint64_t)GIC_PMR_ALL),
                     "r"((uint64_t)1)
                     : "memory");
    /* The stop request and the diagnosis request every CPU must be able to
     * take. As Group 0 they arrive as FIQs, which this CPU takes from here on:
     * PSTATE.F stays clear outside the exception entry and exit
     * (aarch64_exception). */
    arch_mmio_write8((uintptr_t)(GICR_SGI_BASE + GICR_IPRIORITYR + GIC_SGI_STOP),
                     GIC_STOP_PRIORITY);
    arch_mmio_write8((uintptr_t)(GICR_SGI_BASE + GICR_IPRIORITYR + GIC_SGI_DIAG),
                     GIC_DIAG_PRIORITY);
    arch_mmio_write32((uintptr_t)(GICR_SGI_BASE + GICR_ISENABLER0),
                      (1u << GIC_SGI_STOP) | (1u << GIC_SGI_DIAG));
    if (g_gic_stop_fiq) {
        __asm__ volatile("msr icc_bpr0_el1, xzr\n"
                         "msr icc_igrpen0_el1, %0\n"
                         "isb\n"
                         "msr daifclr, #1" ::"r"((uint64_t)1)
                         : "memory");
    }
    return 0;
}

static void gicv3_enable_ppi(uint32_t intid) {
    arch_mmio_write8((uintptr_t)(GICR_SGI_BASE + GICR_IPRIORITYR + intid), GIC_DEFAULT_PRIORITY);
    arch_mmio_write32((uintptr_t)(GICR_SGI_BASE + GICR_ISENABLER0), 1u << intid);
}

static void gicv3_send_fiq_sgi_others(uint32_t intid) {
    /* ICC_SGI0R_EL1, laid out as ICC_SGI1R_EL1: a Group 0 SGI. */
    uint64_t value = ((uint64_t)(intid & 0xFu) << 24) | (1ULL << 40);
    __asm__ volatile("dsb ishst\n"
                     "msr icc_sgi0r_el1, %0\n"
                     "isb" ::"r"(value)
                     : "memory");
}

static uint32_t gicv3_fiq_ack(void) {
    uint64_t intid;
    __asm__ volatile("mrs %0, icc_iar0_el1" : "=r"(intid)::"memory");
    return (uint32_t)(intid & 0xFFFFFFu);
}

static void gicv3_fiq_eoi(uint32_t intid) {
    __asm__ volatile("msr icc_eoir0_el1, %0\n"
                     "isb" ::"r"((uint64_t)intid)
                     : "memory");
}

static void gicv3_send_sgi_others(uint32_t intid) {
    /* ICC_SGI1R_EL1: INTID at 27:24, IRM (bit 40) = 1 routes to every PE but
     * the sender, ignoring the target list. The barrier orders the caller's
     * prior stores before the SGI is generated. */
    uint64_t value = ((uint64_t)(intid & 0xFu) << 24) | (1ULL << 40);
    __asm__ volatile("dsb ishst\n"
                     "msr icc_sgi1r_el1, %0\n"
                     "isb" ::"r"(value)
                     : "memory");
}

static void gicv3_spi_route(uint32_t intid) {
    uint64_t mpidr = g_cpus[0].arch.mpidr;
    /* GICD_IROUTER<n>: Aff3 at 39:32, Aff2..Aff0 at 23:0, Interrupt_Routing_Mode
     * 0 (this one PE). */
    uint64_t route = ((mpidr >> 32) & 0xFFu) << 32 | (mpidr & 0xFFFFFFu);
    uintptr_t router = (uintptr_t)(GICD_BASE + GICD_IROUTER + (uint64_t)intid * 8u);
    arch_mmio_write32(router, (uint32_t)route);
    arch_mmio_write32(router + 4u, (uint32_t)(route >> 32));
}

/* The boot CPU's redistributor: the ITS collection target and the one LPIs are
 * enabled on, whichever CPU asks. */
#define GICR_BOOT_BASE (g_cpus[0].arch.gicr_base)

static uint64_t gicr_read64(uint32_t reg) {
    return gicr_frame_read64(GICR_BOOT_BASE, reg);
}

static void gicr_write64(uint32_t reg, uint64_t value) {
    gicr_frame_write64(GICR_BOOT_BASE, reg, value);
}

uint64_t gic_redistributor_phys(void) {
    return (uint64_t)(GICR_BOOT_BASE - (uintptr_t)KERNEL_HIGHER_HALF_BASE);
}

uint32_t gic_redistributor_processor_number(void) {
    return (uint32_t)((gicr_read64(GICR_TYPER) >> 8) & 0xFFFFu);
}

int gic_lpi_enable(uint64_t prop_phys, uint32_t id_bits, uint64_t pend_phys) {
    if (!(gicr_read64(GICR_TYPER) & GICR_TYPER_PLPIS)) {
        return -1;
    }
    gicr_write64(GICR_PROPBASER,
                 prop_phys | GICR_BASER_CACHE_WB | GICR_BASER_SHARE_INNER | (id_bits - 1u));
    gicr_write64(GICR_PENDBASER,
                 pend_phys | GICR_BASER_CACHE_WB | GICR_BASER_SHARE_INNER | GICR_PENDBASER_PTZ);
    uint32_t ctlr = arch_mmio_read32((uintptr_t)(GICR_BOOT_BASE + GICR_CTLR));
    arch_mmio_write32((uintptr_t)(GICR_BOOT_BASE + GICR_CTLR), ctlr | GICR_CTLR_ENABLE_LPIS);
    return 0;
}

static uint32_t gicv3_ack(void) {
    uint64_t intid;
    __asm__ volatile("mrs %0, icc_iar1_el1" : "=r"(intid)::"memory");
    __asm__ volatile("dsb sy" ::: "memory");
    return (uint32_t)(intid & 0xFFFFFFu);
}

static void gicv3_eoi(uint32_t intid) {
    __asm__ volatile("msr icc_eoir1_el1, %0\n"
                     "isb" ::"r"((uint64_t)intid)
                     : "memory");
}

/* Affinity routing reaches every PE the system has. */
static uint32_t gicv3_max_cpus(void) {
    return UINT32_MAX;
}

const gic_backend_t gic_v3_backend = {
    .dist_enable = gicv3_dist_enable,
    .dist_sync = gicd_wait_rwp,
    .cpu_init = gicv3_cpu_init,
    .enable_ppi = gicv3_enable_ppi,
    .spi_route = gicv3_spi_route,
    .send_sgi_others = gicv3_send_sgi_others,
    .send_fiq_sgi_others = gicv3_send_fiq_sgi_others,
    .ack = gicv3_ack,
    .eoi = gicv3_eoi,
    .fiq_ack = gicv3_fiq_ack,
    .fiq_eoi = gicv3_fiq_eoi,
    .max_cpus = gicv3_max_cpus,
};
