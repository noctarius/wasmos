/* gicv2m_aarch64.c - the GICv2m MSI frame (gicv2m_aarch64.h).
 *
 * A frame is one 4 KiB register page in front of a GICv2 distributor: a write
 * of an SPI's INTID to MSI_SETSPI_NS makes that SPI pending, as an
 * edge-triggered interrupt. MSI_TYPER names the SPIs the frame may raise
 * (Arm SBSA, GICv2m appendix: MSI_TYPER at 0x008 with the first SPI at bits
 * 25:16 and the count at 9:0, MSI_SETSPI_NS at 0x040). The firmware's MADT
 * names the frame and may override that range (ACPI 6.5, 5.2.12.16). The SPIs
 * themselves are programmed through the distributor (gic_spi_*), by
 * msi_aarch64.c.
 *
 * The frame is the one the ACPI MADT names (gicv2m_set_frame, from
 * irq_late_init), QEMU virt's until then. It is the MSI controller of a GICv2,
 * and of a GICv3 without an ITS (QEMU virt under HVF); a MADT that names
 * neither leaves MSIs unsupported. The frame is reached through
 * kernel_device_map.
 * TODO(#746): only the first frame the MADT lists is used, so MSI vectors are
 * capped at its SPI count. */
#include "gicv2m_aarch64.h"

#include "arch/aarch64/device_map.h"
#include "arch/arch_mmio.h"
#include "gic_aarch64.h"
#include "klog.h"

/* QEMU virt's frame until gicv2m_set_frame; 0 when the platform has none. */
static uint64_t g_frame_phys = 0x08020000ULL;
static uint16_t g_madt_spi_first;
static uint16_t g_madt_spi_count;
static uint32_t g_spi_first;
static uint32_t g_spi_count;

#define GICV2M_FRAME_BYTES 0x1000ULL
#define MSI_TYPER 0x008u
#define MSI_TYPER_FIRST(v) (((v) >> 16) & 0x3FFu)
#define MSI_TYPER_COUNT(v) ((v) & 0x3FFu)
#define MSI_SETSPI_NS 0x040u

int gicv2m_set_frame(uint64_t phys, uint16_t spi_base, uint16_t spi_count) {
    g_madt_spi_first = spi_base;
    g_madt_spi_count = spi_count;
    if (phys != 0u && !kernel_device_map(phys, GICV2M_FRAME_BYTES)) {
        g_frame_phys = 0;
        return -1;
    }
    g_frame_phys = phys;
    return 0;
}

int gicv2m_init(void) {
    if (g_frame_phys == 0u) {
        klog_write("[gicv2m] no MSI frame: message-signalled interrupts unavailable\n");
        return -1;
    }
    uint32_t first = g_madt_spi_first;
    uint32_t count = g_madt_spi_count;
    if (count == 0u) {
        uintptr_t frame = kernel_device_map(g_frame_phys, GICV2M_FRAME_BYTES);
        if (!frame) {
            klog_printf("[gicv2m] frame %016llx cannot be mapped; MSIs unavailable\n",
                        (unsigned long long)g_frame_phys);
            return -1;
        }
        uint32_t typer = arch_mmio_read32(frame + MSI_TYPER);
        first = MSI_TYPER_FIRST(typer);
        count = MSI_TYPER_COUNT(typer);
    }
    if (count == 0u || !gic_spi_valid(first) || !gic_spi_valid(first + count - 1u)) {
        klog_printf("[gicv2m] frame %016llx: SPIs %u+%u not implemented; MSIs unavailable\n",
                    (unsigned long long)g_frame_phys,
                    (unsigned int)first,
                    (unsigned int)count);
        return -1;
    }
    g_spi_first = first;
    g_spi_count = count;
    klog_printf("[gicv2m] ready frame=%016llx spis=%u+%u\n",
                (unsigned long long)g_frame_phys,
                (unsigned int)first,
                (unsigned int)count);
    return 0;
}

uint32_t gicv2m_spi_first(void) {
    return g_spi_first;
}

uint32_t gicv2m_spi_count(void) {
    return g_spi_count;
}

uint64_t gicv2m_setspi_phys(void) {
    return g_frame_phys + MSI_SETSPI_NS;
}
