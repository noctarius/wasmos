/* user_enter.h - the one-way transition from a kernel thread into user mode
 * (CPL 3 / EL0), built in every kernel whatever its WASM runtime. The ring-3
 * native loader (native_driver.c) and WARP's ring-3 call (arch_warp_r3_enter,
 * arch/warp_ring3_arch.h) both leave the kernel through it.
 * docs/architecture/11-ring3-isolation-and-separation.md, "User Entry Setup",
 * owns the contract. Implemented in src/kernel/arch/<arch>/user_enter_<arch>.c. */
#pragma once

#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

/* Register state user mode starts in. Every general-purpose and vector
 * register not named here starts zeroed; the FP control and status registers
 * start in their reset state. The offsets are the aarch64 entry's
 * (user_enter_aarch64.c), checked there. */
typedef struct {
    uint64_t pc;        /* user VA execution starts at */
    uint64_t link;      /* aarch64: x30 at entry; x86_64: unused, the return
                         * address is on the stack where the caller put it */
    uint64_t sp;        /* user stack pointer at entry */
    uint64_t args[4];   /* the first four integer argument registers */
    uint64_t kernel_sp; /* the stack a trap from user mode enters on, installed
                         * on this CPU (cpu_set_kernel_stack) with interrupts
                         * masked; 0 leaves the installed one (see below) */
} arch_user_entry_t;

/* Leave the kernel for user mode with `entry`'s registers and interrupts
 * enabled (x86_64 RFLAGS 0x202: IF set, DF clear; aarch64 SPSR_EL1 0: EL0t,
 * DAIF clear). Never returns: the thread comes back into the kernel only
 * through a syscall, an exception or an interrupt.
 *
 * With a non-zero entry->kernel_sp, the first trap from user mode enters on
 * it: on x86_64 through TSS.rsp0, which this installs; on aarch64 because
 * SP_EL1 is moved to it before the ERET (an ERET does not move SP_EL1). Later
 * traps enter on the stack cpu_set_kernel_stack last installed on the CPU,
 * which the dispatcher sets for the thread on every resume (and
 * context_switch.S loads into SP_EL1 on aarch64). With kernel_sp 0, the first
 * trap enters on TSS.rsp0 as installed on x86_64, and on the caller's own
 * stack, below its frame, on aarch64.
 *
 * Interrupts are masked first, and only then is entry->kernel_sp installed,
 * so the CPU it is installed on is the CPU that enters user mode: a
 * preemption between reading the current CPU and writing its slot cannot put
 * this thread's stack into another CPU's.
 *
 * The caller has made the root table that maps entry->pc and entry->sp
 * current; nothing it leaves on its own stack below the entry stack is used
 * again. */
__attribute__((noreturn)) void arch_user_enter_regs(const arch_user_entry_t* entry);

/* arch_user_enter_regs with `arg0` in the first argument register and no
 * other argument, for an entry point that takes one: the ring-3 native start
 * file's _wasmos_native_start. `kernel_sp` is entry->kernel_sp. */
__attribute__((noreturn)) void arch_user_enter(uint64_t pc, uint64_t sp, uint64_t arg0,
                                               uint64_t kernel_sp);

#ifdef __cplusplus
}
#endif
