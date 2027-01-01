/* platform_aarch64.c - the console UART (a PL011, or an SBSA generic UART,
 * which is its register-compatible subset), and poweroff/reboot through PSCI.
 * Implements arch/arch_platform.h and system_control.h. */
#include <stdint.h>

#include "arch/aarch64/device_map.h"
#include "arch/arch_cpu.h"
#include "arch/arch_mmio.h"
#include "arch/arch_platform.h"
#include "arch/vm_layout.h"
#include "boot.h"
#include "system_control.h"
#include "wasmos_status.h"

#include "klog.h"

/* The console UART. The firmware names it in its SPCR table, which the loader
 * passes in boot_info (arch_platform_early_init); until then, and on firmware
 * without an SPCR, it is QEMU virt's PL011. Until paging_init it is reached
 * through entry.S's bootstrap window, whose first GiB
 * (KERNEL_BOOTSTRAP_DEVICE_BYTES) is Device-nGnRE; a UART above that is driven
 * only from paging_init on, which maps it through kernel_device_map
 * (aarch64_platform_map_devices). */
#define PL011_DEFAULT_PHYS 0x09000000ULL
static uint64_t g_uart_phys = PL011_DEFAULT_PHYS;
static uintptr_t g_uart_base = (uintptr_t)(KERNEL_HIGHER_HALF_BASE | PL011_DEFAULT_PHYS);
/* Zero while the console UART is not driven: a type this file cannot drive,
 * or a UART the bootstrap window does not reach before paging_init, or one
 * kernel_device_map could not map. */
static uint8_t g_uart_present = 1;
/* Nonzero for a UART type this file drives. */
static uint8_t g_uart_supported = 1;
/* Nonzero for QEMU virt's PL011, the fallback, whose 24 MHz clock the baud
 * divisors below are computed for. A UART the firmware names keeps the baud
 * and line settings the firmware gave it -- its clock is not known here, and
 * the SPCR's interface type does not imply one -- as the user-space pl011
 * driver does; an SBSA generic UART has no such registers at all. */
static uint8_t g_uart_set_baud = 1;
/* Nonzero for a PL011, whose control register enables transmit and receive;
 * an SBSA generic UART has none. */
static uint8_t g_uart_has_cr = 1;

/* PL011 register offsets and bits (ARM DDI 0183). */
#define PL011_DR 0x00u
#define PL011_FR 0x18u
#define PL011_IBRD 0x24u
#define PL011_FBRD 0x28u
#define PL011_LCR_H 0x2Cu
#define PL011_CR 0x30u
#define PL011_IMSC 0x38u
#define PL011_ICR 0x44u
#define PL011_FR_TXFF (1u << 5)
#define PL011_LCR_H_FEN (1u << 4)
#define PL011_LCR_H_WLEN8 (3u << 5)
#define PL011_CR_UARTEN (1u << 0)
#define PL011_CR_TXE (1u << 8)
#define PL011_CR_RXE (1u << 9)
#define PL011_IMSC_RXIM (1u << 4)
#define PL011_IMSC_RTIM (1u << 6)

/* PSCI 0.2 function IDs (ARM DEN 0022, SMC32 convention; CPU_ON is the SMC64
 * form, which takes 64-bit addresses). */
#define PSCI_SYSTEM_OFF 0x84000008u
#define PSCI_SYSTEM_RESET 0x84000009u
#define PSCI_CPU_ON_64 0xC4000003u

extern uint32_t aarch64_boot_el;

/* The PSCI conduit the FADT declares: 1 for HVC, 0 for SMC, -1 until
 * aarch64_psci_set_conduit runs or when the FADT declares none -- the conduit
 * is then inferred from the exception level _start was entered at (firmware
 * below an EL2 entry answers SMC, a hypervisor below an EL1 entry HVC). */
static int g_psci_hvc = -1;

void aarch64_psci_set_conduit(int hvc) {
    g_psci_hvc = hvc;
}

static uint32_t pl011_read(uint32_t reg) {
    return arch_mmio_read32(g_uart_base + reg);
}

static void pl011_write(uint32_t reg, uint32_t value) {
    arch_mmio_write32(g_uart_base + reg, value);
}

/* Where the console UART came from, as arch_platform_early_init decided. */
static const char* g_uart_source = "QEMU virt default";

/* Report the console UART's address and its source. Called once the kernel log
 * is up (irq_late_init), since arch_platform_early_init runs before it. */
void aarch64_platform_report(void) {
    klog_printf("[platform] console uart=%016llx %s%s\n",
                (unsigned long long)g_uart_phys,
                g_uart_source,
                g_uart_present ? "" : " (not driven)");
}

/* Adopt the console UART the loader found in the SPCR table. boot_info is not
 * yet validated when this runs (it precedes serial_init, so the kernel can say
 * why a bad one is refused), so it is used only when its version and size
 * match and the loader marked the UART present; otherwise QEMU virt's PL011
 * stays. */
void arch_platform_early_init(const boot_info_t* boot_info) {
    if (!boot_info || boot_info->version != BOOT_INFO_VERSION ||
        boot_info->size < sizeof(*boot_info) ||
        (boot_info->flags & BOOT_INFO_FLAG_CONSOLE_UART_PRESENT) == 0u) {
        return;
    }
    uint32_t type = boot_info->console_uart_type;
    uint64_t base = boot_info->console_uart_base;
    g_uart_phys = base;
    if (type != BOOT_CONSOLE_UART_PL011 && type != BOOT_CONSOLE_UART_SBSA &&
        type != BOOT_CONSOLE_UART_SBSA_32BIT) {
        g_uart_present = 0;
        g_uart_supported = 0;
        g_uart_source = "from SPCR, unsupported type";
        return;
    }
    g_uart_present = base != 0u && base + 0x1000u <= KERNEL_BOOTSTRAP_DEVICE_BYTES;
    g_uart_base = (uintptr_t)(KERNEL_HIGHER_HALF_BASE | base);
    g_uart_source = type == BOOT_CONSOLE_UART_PL011 ? "PL011 from SPCR" : "SBSA UART from SPCR";
    g_uart_set_baud = 0;
    g_uart_has_cr = type == BOOT_CONSOLE_UART_PL011;
}

/* Called by paging_init right after it switches TTBR1, before the next
 * console write: entry.S's bootstrap window is gone, so the console UART moves
 * to its kernel_device_map mapping, which also reaches a UART the window did
 * not. A UART that cannot be mapped is no longer driven. */
void aarch64_platform_map_devices(void) {
    uint8_t was_present = g_uart_present;
    uintptr_t uart = g_uart_supported ? kernel_device_map(g_uart_phys, 0x1000u) : 0u;
    g_uart_base = uart;
    g_uart_present = uart != 0u;
    if (g_uart_supported && !uart) {
        g_uart_source = "cannot be mapped";
    }
    if (g_uart_present && !was_present) {
        arch_console_uart_init();
    }
}

/* Receive and receive-timeout interrupts unmasked, and a PL011 enabled for
 * transmit and receive. QEMU virt's fallback PL011 is also set to 115200 8N1
 * with FIFOs, from its 24 MHz clock (IBRD 13, FBRD 1); a UART the firmware
 * names keeps the baud and line settings it already has. */
void arch_console_uart_init(void) {
    if (!g_uart_present) {
        return;
    }
    if (g_uart_set_baud) {
        pl011_write(PL011_CR, 0);
    }
    pl011_write(PL011_ICR, 0x7FFu);
    if (g_uart_set_baud) {
        pl011_write(PL011_IBRD, 13u);
        pl011_write(PL011_FBRD, 1u);
        pl011_write(PL011_LCR_H, PL011_LCR_H_FEN | PL011_LCR_H_WLEN8);
    }
    pl011_write(PL011_IMSC, PL011_IMSC_RXIM | PL011_IMSC_RTIM);
    if (g_uart_has_cr) {
        pl011_write(PL011_CR, pl011_read(PL011_CR) | PL011_CR_UARTEN | PL011_CR_TXE | PL011_CR_RXE);
    }
}

/* With no usable console UART, writes are dropped (ready at once, so no
 * writer waits on it). */
int arch_console_uart_tx_ready(void) {
    return !g_uart_present || (pl011_read(PL011_FR) & PL011_FR_TXFF) == 0;
}

void arch_console_uart_write(uint8_t byte) {
    if (g_uart_present) {
        pl011_write(PL011_DR, byte);
    }
}

/* QEMU virt has a single UART; the kernel log goes to the virtio console. */
int32_t arch_log_uart_enable(void) {
    return WASMOS_NOENT;
}

void arch_log_uart_write(uint8_t byte) {
    (void)byte;
}

/* Issue a PSCI call through the FADT's conduit (or the one the boot exception
 * level implies) and return x0 (a PSCI status: 0 success, negative errors). SMCCC lets the callee
 * clobber x0-x17. A SYSTEM_OFF or SYSTEM_RESET that succeeds does not return. */
static int64_t psci_call(uint32_t function, uint64_t arg1, uint64_t arg2, uint64_t arg3) {
    register uint64_t x0 __asm__("x0") = function;
    register uint64_t x1 __asm__("x1") = arg1;
    register uint64_t x2 __asm__("x2") = arg2;
    register uint64_t x3 __asm__("x3") = arg3;
    int use_smc = g_psci_hvc >= 0 ? g_psci_hvc == 0 : aarch64_boot_el == 2u;
    if (use_smc) {
        __asm__ volatile("smc #0"
                         : "+r"(x0),
                           "+r"(x1),
                           "+r"(x2),
                           "+r"(x3)::"x4",
                           "x5",
                           "x6",
                           "x7",
                           "x8",
                           "x9",
                           "x10",
                           "x11",
                           "x12",
                           "x13",
                           "x14",
                           "x15",
                           "x16",
                           "x17",
                           "memory");
    } else {
        __asm__ volatile("hvc #0"
                         : "+r"(x0),
                           "+r"(x1),
                           "+r"(x2),
                           "+r"(x3)::"x4",
                           "x5",
                           "x6",
                           "x7",
                           "x8",
                           "x9",
                           "x10",
                           "x11",
                           "x12",
                           "x13",
                           "x14",
                           "x15",
                           "x16",
                           "x17",
                           "memory");
    }
    return (int64_t)x0;
}

/* PSCI CPU_ON: start the CPU with affinity `mpidr` at physical `entry`, MMU
 * off, with `context` in x0. Returns the PSCI status (0 on success). */
int64_t aarch64_psci_cpu_on(uint64_t mpidr, uint64_t entry, uint64_t context) {
    return psci_call(PSCI_CPU_ON_64, mpidr, entry, context);
}

void kernel_system_poweroff(void) {
    arch_irq_disable();
    (void)psci_call(PSCI_SYSTEM_OFF, 0, 0, 0);
    arch_halt_forever();
}

void kernel_system_reboot(void) {
    arch_irq_disable();
    (void)psci_call(PSCI_SYSTEM_RESET, 0, 0, 0);
    arch_halt_forever();
}
