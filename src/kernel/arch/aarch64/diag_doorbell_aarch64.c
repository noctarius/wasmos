/* diag_doorbell_aarch64.c - the diagnosis doorbell's UART on aarch64: a PL011
 * the kernel owns outright, named by the boot option debug.diag_doorbell
 * (diag_doorbell.h).
 *
 * The UART is programmed to interrupt on every received byte, and its SPI is
 * Group 0 at GIC_DIAG_PRIORITY routed to the boot CPU (gic_spi_configure_diag),
 * so the boot CPU takes it as an FIQ even while it runs with IRQs masked or
 * sits inside an IRQ handler. Where the kernel does not own the interrupt
 * groups (#382) it is an ordinary IRQ, handled the same way by the IRQ
 * dispatch. Only that handler touches the UART after bring-up: it drains the
 * receive FIFO and clears the interrupt before the caller ends it, without a
 * lock, since nothing else reads or writes these registers. */
#include <stdint.h>

#include "arch/arch_mmio.h"
#include "arch/vm_layout.h"
#include "diag_doorbell.h"
#include "gic_aarch64.h"
#include "kenv.h"
#include "klog.h"
#include "wasmos_status.h"

int aarch64_msi_owns_spi(uint32_t intid);

/* PL011 registers and bits (ARM DDI 0183). */
#define PL011_DR 0x00u
#define PL011_FR 0x18u
#define PL011_LCR_H 0x2Cu
#define PL011_CR 0x30u
#define PL011_IMSC 0x38u
#define PL011_ICR 0x44u
#define PL011_FR_RXFE (1u << 4)
#define PL011_LCR_H_WLEN8 (3u << 5)
#define PL011_CR_UARTEN (1u << 0)
#define PL011_CR_TXE (1u << 8)
#define PL011_CR_RXE (1u << 9)
#define PL011_IMSC_RXIM (1u << 4)
#define PL011_IMSC_RTIM (1u << 6)
#define PL011_ICR_ALL 0x7FFu
/* Reads per ring before the FIFO counts as drained: a PL011 FIFO holds 16
 * bytes (32 on r1p5), so anything past this is a stream, not a ring. */
#define DOORBELL_DRAIN_MAX 64u

/* The UART through the direct map's device GiB, and its INTID; 0 while there
 * is no doorbell. Written once by aarch64_diag_doorbell_init on the boot CPU,
 * before any other CPU starts. */
static uintptr_t g_uart;
static uint32_t g_intid;

void aarch64_diag_doorbell_init(void) {
    char value[48];
    uint32_t written = 0;
    if (kenv_get("debug.diag_doorbell", value, sizeof(value), &written) != WASMOS_OK) {
        return;
    }
    uint64_t base = 0;
    uint32_t intid = 0;
    if (diag_doorbell_parse(value, &base, &intid) != 0) {
        klog_printf("[diag] doorbell option '%s' is not <base>,<gsi>; no doorbell\n", value);
        return;
    }
    if ((base & (DIAG_DOORBELL_WINDOW - 1u)) != 0u || base == 0u ||
        base > KERNEL_DIRECT_MAP_DEVICE_BYTES - DIAG_DOORBELL_WINDOW) {
        klog_printf("[diag] doorbell base %016llx is not a page in the device GiB; no doorbell\n",
                    (unsigned long long)base);
        return;
    }
    if (!gic_spi_valid(intid) || aarch64_msi_owns_spi(intid)) {
        klog_printf("[diag] doorbell intid %u is not a free SPI; no doorbell\n",
                    (unsigned int)intid);
        return;
    }
    /* Claimed before the UART is touched: from here on no driver is granted it,
     * whatever happens below. */
    diag_doorbell_claim(base, intid);
    uintptr_t uart = (uintptr_t)(KERNEL_HIGHER_HALF_BASE | base);
    /* Off while reprogrammed; no FIFO, so the receive interrupt asserts on the
     * first byte; every interrupt cleared; then on with the receive and
     * receive-timeout interrupts unmasked. */
    arch_mmio_write32(uart + PL011_CR, 0u);
    arch_mmio_write32(uart + PL011_IMSC, 0u);
    arch_mmio_write32(uart + PL011_LCR_H, PL011_LCR_H_WLEN8);
    for (uint32_t i = 0; i < DOORBELL_DRAIN_MAX; ++i) {
        if (arch_mmio_read32(uart + PL011_FR) & PL011_FR_RXFE) {
            break;
        }
        (void)arch_mmio_read32(uart + PL011_DR);
    }
    arch_mmio_write32(uart + PL011_ICR, PL011_ICR_ALL);
    arch_mmio_write32(uart + PL011_CR, PL011_CR_UARTEN | PL011_CR_TXE | PL011_CR_RXE);
    arch_mmio_write32(uart + PL011_IMSC, PL011_IMSC_RXIM | PL011_IMSC_RTIM);
    g_uart = uart;
    g_intid = intid;
    int fiq = gic_spi_configure_diag(intid, 1);
    gic_spi_enable(intid);
    klog_printf("[diag] doorbell pl011 mmio=%016llx intid=%u as %s\n",
                (unsigned long long)base,
                (unsigned int)intid,
                fiq ? "FIQ (Group 0)" : "IRQ (Group 1: the kernel does not own Group 0)");
}

int aarch64_diag_doorbell_is(uint32_t intid) {
    return g_uart != 0u && intid == g_intid;
}

void aarch64_diag_doorbell_drain(void) {
    if (g_uart == 0u) {
        return;
    }
    for (uint32_t i = 0; i < DOORBELL_DRAIN_MAX; ++i) {
        if (arch_mmio_read32(g_uart + PL011_FR) & PL011_FR_RXFE) {
            break;
        }
        (void)arch_mmio_read32(g_uart + PL011_DR);
    }
    arch_mmio_write32(g_uart + PL011_ICR, PL011_ICR_ALL);
}
