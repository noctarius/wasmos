/* cpu.h - per-CPU processor setup. Implemented by the architecture (x86_64:
 * arch/x86_64/cpu_x86_64.c). Every entry point acts on the CALLING CPU only. */
#ifndef WASMOS_CPU_H
#define WASMOS_CPU_H

#include <stdint.h>

/* Bring the boot CPU's processor state up -- exception and interrupt entry,
 * the per-CPU slot behind cpu_local(), and the early interrupt controller
 * (irq_init) -- with interrupts still masked. Call once, early; cpu_local()
 * must not be used before it returns. x86_64: NX in IA32_EFER, kernel SIMD,
 * the BSP's GDT/TSS, the shared IDT and the GS base. */
void cpu_init(void);

/* Re-point every processor structure the boot CPU reaches by address at its
 * higher-half alias, so none is reached through a low address once the low
 * identity map goes away. Boot CPU only, and idempotent. x86_64: GDTR/IDTR,
 * the TSS descriptor base, the TSS stack tops and the GS base. */
void cpu_relocate_tables_high(void);

/* Set the kernel stack top the calling CPU switches to on the next user ->
 * kernel transition. Called by the scheduler on every switch to a thread that
 * can enter user mode. A zero value is ignored, leaving the previous stack in
 * place. x86_64: TSS.rsp0. */
void cpu_set_kernel_stack(uint64_t rsp0);

/* Name the FP/SIMD save area (process_context_t.fp_state) of the thread the
 * calling CPU is about to run, so a kernel entry from that thread's user mode
 * saves its FP/SIMD state there and a return to user mode loads it back.
 * Called by the scheduler on every dispatch, next to cpu_set_kernel_stack.
 * x86_64: cpu_local_t.arch.user_fp_state, which the trap stubs read (cpu_isr.S
 * USER_FP_SAVE / USER_FP_RESTORE).
 * aarch64: no effect; its exception vectors save the FP/SIMD registers on the
 * kernel stack. */
void cpu_set_user_fp_area(uint8_t* fp_state);

/* Fill `len` bytes at `buf` from the CPU's random-number instruction. Returns
 * 0 when every byte came from it, and -1 when the CPU has no such instruction
 * or it kept reporting failure; then `buf` holds nothing to use. Never fills
 * with a fallback value. x86_64: RDRAND (CPUID.01H:ECX[30]); aarch64: RNDR
 * (FEAT_RNG, ID_AA64ISAR0_EL1.RNDR). Callable from any CPU, with interrupts
 * in any state. */
int cpu_random_fill(uint8_t* buf, uint64_t len);

/* The optional ISA features every CPU of the system implements, as
 * WASMOS_APP_CPU_* bits (cpu_features.h): the features WARP may generate code
 * for and an AOT binary may require. The first call freezes the set and logs
 * it ("[cpu] ISA features of every CPU: ..."); a CPU brought up afterwards
 * that lacks one of its features is not brought online. Callable from any
 * CPU once the boot CPU's cpu_init returned. x86_64: none (0); aarch64:
 * FEAT_LSE (ID_AA64ISAR0_EL1.Atomic >= 2). */
uint32_t cpu_isa_features(void);

#endif
