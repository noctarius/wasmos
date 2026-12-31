/* arch_timer.h - the scheduler tick source and the clock counter. Implemented
 * per architecture (arch/x86_64/timer_x86_64.c, arch/aarch64/timer_aarch64.c);
 * timer.c owns the tick bookkeeping and the nanosecond conversion. */
#pragma once

#include <stdint.h>

/* Program the boot CPU's periodic tick at `hz` interrupts per second (hz is
 * non-zero) and unmask it, so every tick reaches timer_handle_irq(). Called
 * once from timer_init(), after paging can map device registers. The achieved
 * rate may differ from the requested one where the hardware cannot divide to
 * it exactly; timer.c converts with the requested rate. Secondary CPUs start
 * their own tick at the same rate during SMP bring-up. */
void arch_timer_start(uint32_t hz);

/* Find the clock counter behind timer_now_ns: a free-running counter that
 * ticks at one constant rate, is never written, and reads the same on every
 * CPU at the same instant, so values read on different CPUs are ordered.
 * Returns its frequency in Hz, or 0 when the platform offers none, and
 * timer.c then counts nanoseconds in scheduler ticks. Called once on the boot
 * CPU from timer_init, before arch_timer_start; may busy-wait to calibrate. */
uint64_t arch_clock_init(void);

/* Read the clock counter, ordered after every instruction before it, so a
 * read placed after an operation is not taken before the operation ends.
 * Only called once arch_clock_init returned a non-zero frequency. */
uint64_t arch_clock_read(void);
