/* gic_aarch64.c - the GIC front end: backend selection and the distributor's
 * common part (gic_aarch64.h).
 *
 * One kernel image drives a GICv3 (gicv3_aarch64.c) or a GICv2
 * (gicv2_aarch64.c). gic_init picks the backend once, on the boot CPU, before
 * any secondary starts: the GIC version the MADT's GICD entry declares, or,
 * where it declares none or one the kernel does not know, the distributor's own GICD_PIDR2.ArchRev
 * (gic_select_version). Every gic_* call then goes through that backend's
 * gic_backend_t; the pointer is written once and only read afterwards.
 *
 * The distributor registers both architectures lay out alike -- SPI enable,
 * priority, group and trigger -- are programmed here; routing, the CPU
 * interface, SGIs and acknowledgement are the backend's. */
#include "gic_aarch64.h"

#include <stddef.h>

#include "arch/arch_mmio.h"
#include "arch/vm_layout.h"
#include "gic_backend_aarch64.h"
#include "klog.h"
#include "kpanic.h"
#include "sync/spinlock.h"

/* QEMU virt's distributor until gic_set_platform. */
uintptr_t g_gicd_base = (uintptr_t)(KERNEL_HIGHER_HALF_BASE | 0x08000000ULL);
uint8_t g_gic_stop_fiq;
uint8_t g_gic_spi_group1 = 1;

/* GICv3 until gic_init has chosen. */
static const gic_backend_t* g_gic = &gic_v3_backend;
static uint32_t g_gic_version = 3u;
/* The MADT's GIC version and GICv2 CPU interface (gic_set_platform), or 0. */
static uint8_t g_madt_version;
static uint64_t g_madt_gicc;
/* Interrupt lines the distributor implements (GICD_TYPER.ITLinesNumber). */
static uint32_t g_gicd_lines;
/* Set once gic_init has brought the distributor and the boot CPU's interface
 * up. */
static uint8_t g_gic_up;
/* Serialises the read-modify-write of the distributor words several SPIs share
 * (GICD_IGROUPR, GICD_ICFGR): irq_aarch64.c and msi_aarch64.c configure SPIs
 * under their own locks. A leaf lock. */
static ksync_spinlock_t g_gicd_lock;

/* GICD_PIDR2: at 0xFE8 of a GICv1/v2's 4 KiB distributor (IHI 0048B 4.3.26),
 * at 0xFFE8 of a GICv3/v4's 64 KiB one (IHI 0069 12.9.1), where 0xFE8 lies in
 * a reserved, RES0 range. ArchRev is bits 7:4. */
#define GICD_PIDR2_V2 0x0FE8u
#define GICD_PIDR2_V3 0xFFE8u
#define GICD_PIDR2_ARCH_REV(v) (((v) >> 4) & 0xFu)
/* A GICv2 CPU interface's register frame: GICC_CTLR..GICC_DIR. */
#define GICC_SPAN 0x2000u
/* QEMU virt's GICv2 CPU interface, used when the MADT names none. */
#define GICC_VIRT_PHYS 0x08010000ULL

int gic_window_reachable(uint64_t phys, uint64_t bytes) {
    return phys != 0u && bytes <= KERNEL_DIRECT_MAP_DEVICE_BYTES &&
           phys <= KERNEL_DIRECT_MAP_DEVICE_BYTES - bytes;
}

int gic_set_platform(const acpi_gic_t* gic, const acpi_sdt_header_t* madt) {
    /* A distributor spans 64 KiB on a GICv3, 4 KiB on a GICv2; the larger
     * window is required either way. */
    if (!gic || !gic_window_reachable(gic->gicd, 0x10000u)) {
        return -1;
    }
    g_gicd_base = (uintptr_t)(KERNEL_HIGHER_HALF_BASE | gic->gicd);
    g_madt_version = gic->gic_version;
    g_madt_gicc = gic->gicc;
    gicv3_set_madt(madt);
    return 0;
}

/* The distributor's GICD_PIDR2.ArchRev, read at the GICv2 offset first:
 * reading 0xFFE8 of a 4 KiB distributor may abort, and the GICv2 offset reads
 * as zero on a GICv3. */
static uint32_t gicd_arch_rev(void) {
    uint32_t rev = GICD_PIDR2_ARCH_REV(arch_mmio_read32(g_gicd_base + GICD_PIDR2_V2));
    if (rev == ACPI_GIC_VERSION_V1 || rev == ACPI_GIC_VERSION_V2) {
        return rev;
    }
    return GICD_PIDR2_ARCH_REV(arch_mmio_read32(g_gicd_base + GICD_PIDR2_V3));
}

/* Choose the backend gic_init brings up. An architecture neither the MADT nor
 * the distributor names keeps the GICv3 backend, which QEMU virt's default
 * addresses describe. A GICv2 whose CPU interface is unreachable cannot take
 * an interrupt at all. */
static void gic_select_backend(void) {
    /* The distributor is asked whenever the MADT's version is absent or one the
     * kernel does not know. */
    int probed = gic_select_version(g_madt_version, 0) == 0u;
    uint32_t rev = probed ? gicd_arch_rev() : 0u;
    uint32_t version = gic_select_version(g_madt_version, rev);
    if (version == 0u) {
        klog_printf("[gic] version unknown (MADT %u, ArchRev %u): driving it as a GICv3\n",
                    (unsigned int)g_madt_version,
                    (unsigned int)rev);
        version = 3u;
    }
    if (version == 2u) {
        uint64_t gicc = g_madt_gicc != 0u ? g_madt_gicc : GICC_VIRT_PHYS;
        if (gicv2_set_cpu_interface(gicc) != 0) {
            klog_printf("[gic] GICv2 CPU interface %016llx outside the direct map\n",
                        (unsigned long long)gicc);
            kpanic("aarch64_gicc_unreachable", gicc, 0);
        }
        g_gic = &gic_v2_backend;
    } else {
        g_gic = &gic_v3_backend;
    }
    g_gic_version = version;
    klog_printf("[gic] GICv%u (%s)\n", (unsigned int)version, probed ? "GICD_PIDR2" : "MADT");
}

void gic_init(void) {
    ksync_spinlock_init(&g_gicd_lock);
    gic_select_backend();
    /* Distributor: off while reprogrammed, every SPI disabled, then on as the
     * backend chooses. */
    arch_mmio_write32(g_gicd_base + GICD_CTLR, 0);
    g_gic->dist_sync();
    uint32_t lines = ((arch_mmio_read32(g_gicd_base + GICD_TYPER) & 0x1Fu) + 1u) * 32u;
    g_gicd_lines = lines;
    for (uint32_t i = 32; i < lines; i += 32) {
        arch_mmio_write32(g_gicd_base + GICD_ICENABLER + (uintptr_t)(i / 32u) * 4u, 0xFFFFFFFFu);
    }
    g_gic->dist_sync();
    g_gic->dist_enable();
    (void)g_gic->cpu_init();
    g_gic_up = 1;
}

int gic_cpu_init(void) {
    return g_gic->cpu_init();
}

uint32_t gic_version(void) {
    return g_gic_version;
}

uint32_t gic_max_cpus(void) {
    return g_gic->max_cpus();
}

void gic_enable_ppi(uint32_t intid) {
    g_gic->enable_ppi(intid);
}

void gic_send_sgi_others(uint32_t intid) {
    g_gic->send_sgi_others(intid);
}

void gic_send_stop_others(void) {
    /* Before gic_init the CPU interface is not enabled, and only the boot CPU
     * runs (smp_init follows irq_late_init): there is nothing to stop, and an
     * SGI write would fault inside a panic. */
    if (!g_gic_up) {
        return;
    }
    if (g_gic_stop_fiq) {
        g_gic->send_fiq_sgi_others(GIC_SGI_STOP);
    } else {
        g_gic->send_sgi_others(GIC_SGI_STOP);
    }
}

void gic_send_diag_others(void) {
    if (!g_gic_up) {
        return;
    }
    if (g_gic_stop_fiq) {
        g_gic->send_fiq_sgi_others(GIC_SGI_DIAG);
    } else {
        g_gic->send_sgi_others(GIC_SGI_DIAG);
    }
}

uint32_t gic_fiq_ack(void) {
    return g_gic->fiq_ack();
}

void gic_fiq_eoi(uint32_t intid) {
    g_gic->fiq_eoi(intid);
}

uint32_t gic_irq_adopt_fiq(void) {
    return g_gic->irq_adopt_fiq != NULL ? g_gic->irq_adopt_fiq() : 0u;
}

void gic_irq_restore(uint32_t saved) {
    if (g_gic->irq_restore != NULL) {
        g_gic->irq_restore(saved);
    }
}

void gic_fiq_repend(uint32_t intid) {
    if (g_gic->fiq_repend != NULL) {
        g_gic->fiq_repend(intid);
    } else {
        g_gic->fiq_eoi(intid);
    }
}

uint32_t gic_ack(void) {
    return g_gic->ack();
}

void gic_eoi(uint32_t intid) {
    g_gic->eoi(intid);
}

int gic_spi_valid(uint32_t intid) {
    return intid >= GIC_SPI_FIRST && intid < GIC_SPI_END && intid < g_gicd_lines;
}

void gic_spi_configure(uint32_t intid, int level) {
    ksync_spinlock_lock(&g_gicd_lock);
    g_gic->spi_route(intid);
    arch_mmio_write8(g_gicd_base + GICD_IPRIORITYR + intid, GIC_DEFAULT_PRIORITY);
    /* The group the backend enabled (g_gic_spi_group1). Write-ignored where the
     * kernel cannot assign groups (a GICv2's Non-secure view), which leaves the
     * group the firmware chose -- the one the backend enabled there. */
    uintptr_t group = g_gicd_base + GICD_IGROUPR + (uintptr_t)(intid / 32u) * 4u;
    uint32_t bit = 1u << (intid % 32u);
    uint32_t groups = arch_mmio_read32(group);
    arch_mmio_write32(group, g_gic_spi_group1 ? (groups | bit) : (groups & ~bit));
    /* GICD_ICFGR: two bits per INTID, the upper one set for edge-triggered. */
    uintptr_t cfg = g_gicd_base + GICD_ICFGR + (uintptr_t)(intid / 16u) * 4u;
    uint32_t edge = 2u << ((intid % 16u) * 2u);
    uint32_t value = arch_mmio_read32(cfg);
    arch_mmio_write32(cfg, level ? (value & ~edge) : (value | edge));
    ksync_spinlock_unlock(&g_gicd_lock);
}

int gic_spi_configure_diag(uint32_t intid, int level) {
    ksync_spinlock_lock(&g_gicd_lock);
    g_gic->spi_route(intid);
    arch_mmio_write8(g_gicd_base + GICD_IPRIORITYR + intid, GIC_DIAG_PRIORITY);
    uintptr_t group = g_gicd_base + GICD_IGROUPR + (uintptr_t)(intid / 32u) * 4u;
    uint32_t bit = 1u << (intid % 32u);
    uint32_t groups = arch_mmio_read32(group);
    if (g_gic_stop_fiq) {
        arch_mmio_write32(group, groups & ~bit);
        if (g_gic_version == 3u) {
            uintptr_t mod = g_gicd_base + GICD_IGRPMODR + (uintptr_t)(intid / 32u) * 4u;
            arch_mmio_write32(mod, arch_mmio_read32(mod) & ~bit);
        }
    } else {
        /* The group gic_spi_configure gives every SPI. */
        arch_mmio_write32(group, g_gic_spi_group1 ? (groups | bit) : (groups & ~bit));
    }
    uintptr_t cfg = g_gicd_base + GICD_ICFGR + (uintptr_t)(intid / 16u) * 4u;
    uint32_t edge = 2u << ((intid % 16u) * 2u);
    uint32_t value = arch_mmio_read32(cfg);
    arch_mmio_write32(cfg, level ? (value & ~edge) : (value | edge));
    g_gic->dist_sync();
    ksync_spinlock_unlock(&g_gicd_lock);
    return g_gic_stop_fiq ? 1 : 0;
}

void gic_spi_enable(uint32_t intid) {
    arch_mmio_write32(g_gicd_base + GICD_ISENABLER + (uintptr_t)(intid / 32u) * 4u,
                      1u << (intid % 32u));
}

void gic_spi_disable(uint32_t intid) {
    arch_mmio_write32(g_gicd_base + GICD_ICENABLER + (uintptr_t)(intid / 32u) * 4u,
                      1u << (intid % 32u));
    g_gic->dist_sync();
}

void gic_spi_set_pending(uint32_t intid) {
    arch_mmio_write32(g_gicd_base + GICD_ISPENDR + (uintptr_t)(intid / 32u) * 4u,
                      1u << (intid % 32u));
}

int gic_spi_enabled(uint32_t intid) {
    uint32_t value = arch_mmio_read32(g_gicd_base + GICD_ISENABLER + (uintptr_t)(intid / 32u) * 4u);
    return (value >> (intid % 32u)) & 1u;
}
