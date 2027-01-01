/* gicv2m_aarch64.h - the GICv2m MSI frame, which turns a device's message write
 * of an SPI number into that SPI: the MSI controller of a GICv2, which has no
 * ITS, and of a GICv3 built without one (Arm Server Base System Architecture,
 * GICv2m appendix; ACPI 6.5, 5.2.12.16). Private to arch/aarch64;
 * msi_aarch64.c serialises every call but the dispatch-time range check. */
#pragma once

#include <stdint.h>

/* Use the MSI frame at physical `phys` in place of QEMU virt's; 0 means the
 * platform has none. `spi_base` and `spi_count` are the MADT's SPI range, or 0
 * to read it from the frame's MSI_TYPER. Call before gicv2m_init. Returns 0, or
 * -1 when kernel_device_map refuses or cannot map the frame
 * (arch/aarch64/device_map.h) -- it is then treated as absent. */
int gicv2m_set_frame(uint64_t phys, uint16_t spi_base, uint16_t spi_count);

/* Take the frame's SPI range (the MADT's, else MSI_TYPER's) and check that the
 * distributor implements every SPI in it. Returns 0, or -1 when the platform
 * has no frame or its range is empty or unimplemented; MSIs are then
 * unsupported. Call after gic_init. */
int gicv2m_init(void);

/* The frame's first SPI (an INTID) and how many SPIs it serves; 0 SPIs until
 * gicv2m_init has succeeded. Written once, so readable without the lock. */
uint32_t gicv2m_spi_first(void);
uint32_t gicv2m_spi_count(void);

/* Physical address of MSI_SETSPI_NS, the doorbell a device writes an SPI
 * number to. */
uint64_t gicv2m_setspi_phys(void);
