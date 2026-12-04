/* pci_intx.h - legacy PCI interrupt (INTx) routing arithmetic.
 *
 * A function signals INTx on its interrupt pin (configuration register 0x3D:
 * 1 = INTA .. 4 = INTD, 0 = none). Crossing a PCI-to-PCI bridge -- a PCIe
 * root or switch port included -- rotates the pin by the device number on the
 * bridge's secondary bus (PCI-to-PCI Bridge Architecture Specification 1.2,
 * 9.1), until the pin reaches the host bridge, which wires its four inputs to
 * platform interrupts. Pure arithmetic, free of configuration-space access. */
#pragma once
#include <stdint.h>

/* The pin a device's `pin` appears as one bridge further up. `pin` is 1..4;
 * `device` is the device number (0..31) on the bridge's secondary bus. */
static inline uint8_t pci_intx_swizzle(uint8_t pin, uint8_t device) {
    return (uint8_t)((((uint32_t)pin - 1u + (uint32_t)device) & 3u) + 1u);
}
