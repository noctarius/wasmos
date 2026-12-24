/* arch_cpu.h - selects the target architecture's per-CPU control primitives.
 * Each architecture provides ARCH_ELF_MACHINE (the ELF e_machine of its native
 * code) and, as static inline functions acting on the calling CPU:
 *   arch_irq_flags_t, arch_irq_save(), arch_irq_restore()
 *   arch_irq_enable(), arch_irq_disable()
 *   arch_wait_for_interrupt()  unmask + wait, with no lost-wakeup window
 *   arch_halt_forever()        mask + stop, never returns
 *   arch_stop_other_cpus()     NMI-style stop of every other CPU (SMP only,
 *                              out of line)
 *   arch_cpu_relax()           spin-wait hint
 *   arch_spin_masked_poll()    work owed to other CPUs while waiting for a
 *                              spinlock with interrupts masked (out of line
 *                              on x86_64)
 * The contract of each is documented at the x86_64 implementation. This header
 * is the single selection point; x86_64 and aarch64 are the targets. */
#pragma once

#if defined(WASMOS_ARCH_AARCH64)
#include "arch/aarch64/arch_cpu.h"
#else
#include "arch/x86_64/arch_cpu.h"
#endif
