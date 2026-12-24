/* arch_platform.h - the platform's console and kernel-log UARTs. Implemented
 * per architecture (x86_64: arch/x86_64/platform_x86_64.c, 16550s at COM1 and
 * COM2). The platform also implements system_control.h (poweroff/reboot).
 *
 * The console UART carries the kernel console; serial.c owns everything above
 * the byte level. Its input is the vt's, read by the user-space serial driver
 * (src/drivers/tty/serial), not by the kernel. None of these take a lock. */
#pragma once

#include <stdint.h>

#include "boot.h"

/* Adopt the platform devices the loader describes in boot_info (the console
 * UART from the ACPI SPCR on aarch64). Called first in kmain, before
 * serial_init and before boot_info is validated, so it checks boot_info's
 * version and size itself and keeps its defaults when they do not match. */
void arch_platform_early_init(const boot_info_t* boot_info);

/* Program the console UART: 115200 8N1, FIFO on, receive interrupts enabled.
 * Safe to call again; it only rewrites the UART registers. */
void arch_console_uart_init(void);

/* Non-zero when the console UART can accept a byte. */
int arch_console_uart_tx_ready(void);

/* Write one byte; the caller has seen tx_ready. */
void arch_console_uart_write(uint8_t byte);

/* Probe and program the kernel-log UART (115200 8N1, FIFO on, interrupts off).
 * Returns 0, or WASMOS_NOENT when no UART answers, leaving it untouched. */
int32_t arch_log_uart_enable(void);

/* Write one byte to the kernel-log UART. The wait for transmit-ready is
 * bounded: a UART that stops draining drops bytes rather than wedging every
 * kernel-log writer behind it. Only after arch_log_uart_enable returned 0. */
void arch_log_uart_write(uint8_t byte);
