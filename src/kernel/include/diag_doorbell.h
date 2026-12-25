/* diag_doorbell.h - the diagnosis doorbell: a UART the kernel owns outright,
 * whose receive interrupt asks for a diagnosis dump (#993).
 *
 * QEMU's aarch64 virt machine refuses the monitor's `nmi`, so the test harness
 * rings a doorbell instead: it starts QEMU with a second `-serial`, which virt
 * maps as a second PL011 (0x09040000, SPI 8 = INTID 40), names that UART to the
 * kernel with the boot option `debug.diag_doorbell=<base>,<gsi>` (base in hex,
 * GSI in decimal: `0x9040000,40`) and writes a byte to it. The kernel takes the
 * UART at boot (diag_doorbell_aarch64.c): any byte received raises its
 * interrupt, which the FIQ handler of the boot CPU answers with the dump
 * (kpanic_diag_request). The firmware's tables cannot name it: QEMU's DBG2
 * lists the console UART only, and the DSDT that describes the second one is
 * evaluated in user space.
 *
 * The kernel owns the UART's register page and its interrupt from the claim on:
 * a driver grant naming either is refused (the process manager checks
 * diag_doorbell_owns_region / diag_doorbell_owns_irq), and so is an interrupt
 * route or reconfiguration of the line. The claim is made once on the boot CPU
 * before any process exists, and never changes. */
#ifndef WASMOS_DIAG_DOORBELL_H
#define WASMOS_DIAG_DOORBELL_H

#include <stdint.h>

/* The register window the kernel claims: one page at the UART's base. */
#define DIAG_DOORBELL_WINDOW 0x1000ULL

/* Parse the boot option's value: `<base>,<gsi>`, base in hex with or without a
 * 0x prefix, gsi in decimal, nothing else. Returns 0 with both stored, or -1
 * for any other text (nothing stored). Pure. */
int diag_doorbell_parse(const char* text, uint64_t* out_base, uint32_t* out_gsi);

/* Record that the kernel owns the window at `base` and interrupt `gsi`. Called
 * once, on the boot CPU, before any process exists. */
void diag_doorbell_claim(uint64_t base, uint32_t gsi);

/* Whether [base, base + length) overlaps the claimed window. 0 with no claim. */
int diag_doorbell_owns_region(uint64_t base, uint64_t length);

/* Whether `gsi` is the claimed interrupt. 0 with no claim. */
int diag_doorbell_owns_irq(uint32_t gsi);

#endif
