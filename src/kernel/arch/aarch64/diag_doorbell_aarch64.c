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
 * lock, since nothing else reads or writes these registers.
 *
 * The boot option asserts a UART that may not exist: QEMU 8.2's virt maps
 * nothing at 0x09040000 however many -serial options it is given, and a load
 * there is a synchronous external abort. So the UART's identification
 * registers are read first through a load whose external abort is caught
 * (probe_read32, aarch64_mmio_probe_fault) and must name a PL011 (ARM DDI 0183
 * 3.3.11-3.3.18); anything else -- an abort, or a region that reads as zero,
 * as an unmapped address does under KVM and HVF -- leaves the boot without a
 * doorbell and logs why. An external abort the platform reports as an SError
 * instead is not caught; QEMU's TCG, KVM and HVF report it synchronously. */
#include <stdint.h>

#include "arch/aarch64/device_map.h"
#include "arch/arch_cpu.h"
#include "arch/arch_mmio.h"
#include "diag_cpus.h"
#include "diag_doorbell.h"
#include "gic_aarch64.h"
#include "kenv.h"
#include "klog.h"
#include "kpanic.h"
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
/* Identification registers: PeriphID0..3 then PCellID0..3, one byte each in
 * the low bits of consecutive words. */
#define PL011_PERIPH_ID0 0xFE0u
#define DFSC_SYNC_EXTERNAL_ABORT 0x10u
/* Reads per ring before the FIFO counts as drained: a PL011 FIFO holds 16
 * bytes (32 on r1p5), so anything past this is a stream, not a ring. */
#define DOORBELL_DRAIN_MAX 64u

/* The UART's kernel VA (kernel_device_map) and its INTID; 0 while there
 * is no doorbell. Written once by aarch64_diag_doorbell_init on the boot CPU,
 * before any other CPU starts. */
static uintptr_t g_uart;
static uint32_t g_intid;
/* 1 when the doorbell's SPI is Group 0, taken as an FIQ (gic_spi_configure_diag). */
static uint32_t g_fiq;

/* Set around probe_read32's one load; boot CPU only, before any other CPU
 * starts, so a plain flag suffices. */
static volatile uint32_t g_probe_armed;
static volatile uint32_t g_probe_faulted;

/* One 32-bit load of `addr`, or 0xFFFFFFFF with *faulted set when the load
 * took a synchronous external abort (aarch64_mmio_probe_fault skips it). The
 * load is the asm's only memory access, so the abort is the probe's. */
static __attribute__((noinline)) uint32_t probe_read32(uintptr_t addr, uint32_t* faulted) {
    uint32_t value = 0xFFFFFFFFu;
    g_probe_faulted = 0u;
    g_probe_armed = 1u;
    __asm__ volatile("dmb osh\n"
                     "ldr %w0, [%1]\n"
                     "dmb osh"
                     : "+r"(value)
                     : "r"(addr)
                     : "memory");
    g_probe_armed = 0u;
    *faulted = g_probe_faulted;
    return value;
}

int aarch64_mmio_probe_fault(uint64_t esr, uint64_t* elr) {
    if (!g_probe_armed || (esr & 0x3Fu) != DFSC_SYNC_EXTERNAL_ABORT) {
        return 0;
    }
    g_probe_faulted = 1u;
    *elr += 4u;
    return 1;
}

/* Whether a PL011 answers at `uart`: its eight identification bytes read
 * 0x11 0x10 0x?4 0x00 and 0x0D 0xF0 0x05 0xB1 (the high nibble of PeriphID2 is
 * the revision). */
static int pl011_present(uintptr_t uart) {
    static const uint8_t k_id[8] = {0x11u, 0x10u, 0x04u, 0x00u, 0x0Du, 0xF0u, 0x05u, 0xB1u};
    for (uint32_t i = 0; i < 8u; ++i) {
        uint32_t faulted = 0;
        uint32_t v = probe_read32(uart + PL011_PERIPH_ID0 + 4u * i, &faulted);
        uint32_t mask = i == 2u ? 0x0Fu : 0xFFu;
        if (faulted || (v & mask) != k_id[i]) {
            return 0;
        }
    }
    return 1;
}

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
    uintptr_t uart = (base & (DIAG_DOORBELL_WINDOW - 1u)) == 0u
                         ? kernel_device_map(base, DIAG_DOORBELL_WINDOW)
                         : 0u;
    if (!uart) {
        klog_printf("[diag] doorbell base %016llx is not a device page the kernel can map; "
                    "no doorbell\n",
                    (unsigned long long)base);
        return;
    }
    if (!gic_spi_valid(intid) || aarch64_msi_owns_spi(intid)) {
        klog_printf("[diag] doorbell intid %u is not a free SPI; no doorbell\n",
                    (unsigned int)intid);
        return;
    }
    if (!pl011_present(uart)) {
        klog_printf("[diag] doorbell: no PL011 answers at %016llx; no doorbell\n",
                    (unsigned long long)base);
        return;
    }
    /* Claimed before the UART is programmed: from here on no driver is granted
     * it, whatever happens below. */
    diag_doorbell_claim(base, intid);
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
    g_fiq = fiq ? 1u : 0u;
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

int arch_diag_test_request_possible(void) {
    return g_uart != 0u && g_fiq != 0u;
}

void arch_diag_test_request_during_panic(uint32_t* masked) {
    __asm__ volatile("msr daifset, #3" ::: "memory"); /* I and F */
    __atomic_store_n(masked, 1u, __ATOMIC_RELEASE);
    while (!kpanic_in_progress()) {
        arch_cpu_relax();
    }
    gic_spi_set_pending(g_intid);
    for (;;) {
        arch_cpu_relax();
    }
}
