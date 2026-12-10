/* pci_cfg_aarch64.c - PCI configuration space through ECAM (PCI Firmware
 * Specification 3.3, 4.1.2), located by the ACPI MCFG. Implements
 * arch/arch_pci.h; pci_config.c serialises every access.
 *
 * The window is far above the direct map on QEMU virt (0x4010000000), so each
 * bus's 1 MiB is mapped Device-nGnRE into KERNEL_ECAM_VA the first time a
 * function on it is touched, and stays mapped. Only the MCFG's first
 * allocation (segment 0) is used. A function outside the decoded bus range
 * reads as absent (all ones) and ignores writes, which is what an empty slot
 * looks like through ECAM itself.
 *
 * Each access is one 32-bit load or store through arch_mmio_*, which a
 * hypervisor can emulate from the fault syndrome.
 *
 * Legacy interrupts. UEFI on this platform leaves a function's Interrupt Line
 * register (0x3C) at 0xFF, "unknown", where x86 firmware writes the IRQ the
 * function's pin is wired to. A read of that register therefore routes the pin
 * first, the way that firmware would: the pin is swizzled through every bridge
 * above the function (pci_intx.h) to the host bridge, whose INTA..INTD are
 * QEMU virt's SPIs 3..6 under the same swizzle (hw/arm/virt.c,
 * create_pcie_irq_map), and the GIC INTID is written to the register and
 * returned. Everything above the kernel reads the line as it would on x86
 * (irq.h: an aarch64 irq_line is the INTID). A line already programmed is left
 * as it is.
 * TODO: the routing is QEMU virt's fixed wiring; other platforms describe it in
 * the host bridge's ACPI _PRT (#285). */
#include "arch/arch_pci.h"

#include "acpi_aarch64.h"
#include "arch/arch_mmio.h"
#include "arch/vm_layout.h"
#include "klog.h"
#include "memory.h"
#include "paging.h"
#include "pci_intx.h"

/* MCFG (PCI Firmware 3.3, 4.1.2): the SDT header, 8 reserved bytes, then
 * 16-byte allocations. */
typedef struct {
    uint64_t base;
    uint16_t segment;
    uint8_t start_bus;
    uint8_t end_bus;
    uint32_t reserved;
} __attribute__((packed)) mcfg_allocation_t;

#define MCFG_ALLOCATIONS_OFFSET (sizeof(acpi_sdt_header_t) + 8u)
#define ECAM_BUS_BYTES (1ULL << 20)
#define ECAM_PAGE 0x1000ULL

static uint64_t g_ecam_phys;
static uint8_t g_ecam_start_bus;
static uint8_t g_ecam_end_bus;
static uint8_t g_ecam_probed;
static uint8_t g_ecam_bus_mapped[256];

static void ecam_probe(void) {
    g_ecam_probed = 1;
    const acpi_sdt_header_t* mcfg = acpi_find_table("MCFG");
    if (!mcfg || mcfg->length < MCFG_ALLOCATIONS_OFFSET + sizeof(mcfg_allocation_t)) {
        klog_write("[pci] no ACPI MCFG: configuration space unavailable\n");
        return;
    }
    mcfg_allocation_t alloc;
    __builtin_memcpy(&alloc, (const uint8_t*)mcfg + MCFG_ALLOCATIONS_OFFSET, sizeof(alloc));
    uint64_t span = (uint64_t)(alloc.end_bus - alloc.start_bus + 1u) * ECAM_BUS_BYTES;
    if (span > KERNEL_ECAM_BYTES) {
        klog_write("[pci] MCFG window exceeds the ECAM VA span\n");
        return;
    }
    g_ecam_phys = alloc.base;
    g_ecam_start_bus = alloc.start_bus;
    g_ecam_end_bus = alloc.end_bus;
    klog_printf("[pci] ECAM base=%016llx buses %u-%u\n",
                (unsigned long long)g_ecam_phys,
                (unsigned int)g_ecam_start_bus,
                (unsigned int)g_ecam_end_bus);
}

/* Kernel VA of `reg` of function `bdf`, mapping its bus on first use, or 0
 * when the function lies outside the ECAM window. */
static uintptr_t ecam_address(uint16_t bdf, uint8_t reg) {
    if (!g_ecam_probed) {
        ecam_probe();
    }
    uint8_t bus = (uint8_t)(bdf >> 8);
    if (!g_ecam_phys || bus < g_ecam_start_bus || bus > g_ecam_end_bus) {
        return 0;
    }
    uint64_t bus_offset = (uint64_t)(bus - g_ecam_start_bus) * ECAM_BUS_BYTES;
    if (!g_ecam_bus_mapped[bus]) {
        for (uint64_t off = 0; off < ECAM_BUS_BYTES; off += ECAM_PAGE) {
            if (paging_map_4k(KERNEL_ECAM_VA + bus_offset + off,
                              g_ecam_phys + bus_offset + off,
                              MEM_REGION_FLAG_READ | MEM_REGION_FLAG_WRITE |
                                  MEM_REGION_FLAG_DEVICE) != 0) {
                klog_printf("[pci] ECAM map failed bus=%u\n", (unsigned int)bus);
                return 0;
            }
        }
        g_ecam_bus_mapped[bus] = 1;
    }
    /* bdf's low byte is device << 3 | function: ECAM offset bits 19:12. */
    return (uintptr_t)(KERNEL_ECAM_VA + bus_offset + ((uint64_t)(bdf & 0xFFu) << 12) +
                       (reg & 0xFCu));
}

static uint32_t ecam_read_raw(uint16_t bdf, uint8_t reg) {
    uintptr_t addr = ecam_address(bdf, reg);
    return addr ? arch_mmio_read32(addr) : 0xFFFFFFFFu;
}

/* Configuration registers the INTx routing reads (PCI Local Bus 3.0, 6.1). */
#define PCI_REG_ID 0x00u
#define PCI_REG_HEADER 0x0Cu
#define PCI_REG_BRIDGE_BUSES 0x18u
#define PCI_REG_INTERRUPT 0x3Cu
#define PCI_HEADER_TYPE(v) (((v) >> 16) & 0x7Fu)
#define PCI_HEADER_MULTIFUNCTION(v) ((((v) >> 16) & 0x80u) != 0u)
#define PCI_HEADER_TYPE_BRIDGE 1u
#define PCI_INTX_LINE_UNKNOWN 0xFFu

/* GIC INTID of the host bridge's INTA: QEMU virt's PCIe INTx are SPIs 3..6. */
#define VIRT_PCI_INTX_INTID_BASE (32u + 3u)
/* Bridges crossed before giving up: deeper than any real hierarchy, and a
 * bound on a malformed bus numbering that loops. */
#define PCI_INTX_MAX_DEPTH 32u

static uint16_t make_bdf(uint32_t bus, uint32_t device, uint32_t function) {
    return (uint16_t)((bus << 8) | (device << 3) | function);
}

/* The PCI-to-PCI bridge whose secondary bus is `bus`, searched on the buses
 * numbered below it (firmware numbers a bridge's secondary above its own bus).
 * Returns 1 and sets *out_bdf, or 0 when none is found. */
static int ecam_find_bridge_to(uint8_t bus, uint16_t* out_bdf) {
    for (uint32_t b = g_ecam_start_bus; b < bus; ++b) {
        for (uint32_t d = 0; d < 32u; ++d) {
            for (uint32_t f = 0; f < 8u; ++f) {
                uint16_t bdf = make_bdf(b, d, f);
                if ((ecam_read_raw(bdf, PCI_REG_ID) & 0xFFFFu) == 0xFFFFu) {
                    if (f == 0) {
                        break;
                    }
                    continue;
                }
                uint32_t header = ecam_read_raw(bdf, PCI_REG_HEADER);
                if (PCI_HEADER_TYPE(header) == PCI_HEADER_TYPE_BRIDGE &&
                    ((ecam_read_raw(bdf, PCI_REG_BRIDGE_BUSES) >> 8) & 0xFFu) == bus) {
                    *out_bdf = bdf;
                    return 1;
                }
                if (f == 0 && !PCI_HEADER_MULTIFUNCTION(header)) {
                    break;
                }
            }
        }
    }
    return 0;
}

/* The GIC INTID that pin `pin` (1..4) of function `bdf` raises, or 0 when the
 * path to the host bridge cannot be traced. */
static uint32_t ecam_intx_intid(uint16_t bdf, uint8_t pin) {
    for (uint32_t depth = 0; depth < PCI_INTX_MAX_DEPTH; ++depth) {
        uint8_t bus = (uint8_t)(bdf >> 8);
        pin = pci_intx_swizzle(pin, (uint8_t)((bdf >> 3) & 0x1Fu));
        if (bus == g_ecam_start_bus) {
            return VIRT_PCI_INTX_INTID_BASE + (uint32_t)pin - 1u;
        }
        if (!ecam_find_bridge_to(bus, &bdf)) {
            return 0;
        }
    }
    return 0;
}

/* `value` is the Interrupt Line/Pin register of `bdf` as read. A function that
 * drives a pin and whose line is unknown gets the line routed, written back,
 * and returned in place; any other value is returned unchanged. */
static uint32_t ecam_route_intx(uint16_t bdf, uint32_t value) {
    uint8_t pin = (uint8_t)((value >> 8) & 0xFFu);
    if (pin < 1u || pin > 4u || (value & 0xFFu) != PCI_INTX_LINE_UNKNOWN) {
        return value;
    }
    uint32_t intid = ecam_intx_intid(bdf, pin);
    /* The register holds eight bits, and 0xFF is "unknown". */
    if (intid == 0u || intid >= PCI_INTX_LINE_UNKNOWN) {
        return value;
    }
    value = (value & ~0xFFu) | intid;
    uintptr_t addr = ecam_address(bdf, PCI_REG_INTERRUPT);
    if (addr) {
        arch_mmio_write32(addr, value);
    }
    return value;
}

uint32_t arch_pci_cfg_read32(uint16_t bdf, uint8_t reg) {
    uint32_t value = ecam_read_raw(bdf, reg);
    if ((reg & 0xFCu) == PCI_REG_INTERRUPT && value != 0xFFFFFFFFu) {
        value = ecam_route_intx(bdf, value);
    }
    return value;
}

void arch_pci_cfg_write32(uint16_t bdf, uint8_t reg, uint32_t value) {
    uintptr_t addr = ecam_address(bdf, reg);
    if (addr) {
        arch_mmio_write32(addr, value);
    }
}

/* ECAM maps every configuration byte, so a narrow store reaches exactly its
 * bytes (ecam_address names the dword; the low bits are added here). */
void arch_pci_cfg_write(uint16_t bdf, uint8_t reg, uint32_t width, uint32_t value) {
    uintptr_t addr = ecam_address(bdf, reg);
    if (!addr) {
        return;
    }
    addr += reg & 3u;
    if (width == 1u) {
        arch_mmio_write8(addr, (uint8_t)value);
    } else if (width == 2u) {
        arch_mmio_write16(addr, (uint16_t)value);
    } else {
        arch_mmio_write32(addr, value);
    }
}
