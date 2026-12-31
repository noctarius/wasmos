/* user_enter_aarch64.c - the ERET into EL0. The contract is in
 * arch/user_enter.h. */

#include <stddef.h>
#include <stdint.h>

#include "arch/user_enter.h"
#include "cpu.h"

_Static_assert(offsetof(arch_user_entry_t, pc) == 0, "pc offset");
_Static_assert(offsetof(arch_user_entry_t, link) == 8, "link offset");
_Static_assert(offsetof(arch_user_entry_t, sp) == 16, "sp offset");
_Static_assert(offsetof(arch_user_entry_t, args) == 24, "args offset");
_Static_assert(offsetof(arch_user_entry_t, kernel_sp) == 56, "kernel_sp offset");

/* SPSR 0 is EL0t with D, A, I and F clear: user code runs with interrupts
 * enabled. `link` goes in x30. Every load comes from `entry` through x9, so no
 * argument register is needed for anything but its argument. Every register
 * user mode does not receive -- x4..x29, v0..v31, FPCR and FPSR -- is cleared
 * before the ERET, so no kernel value (a stack or heap address, a
 * callee-saved value) reaches EL0; FP/SIMD is enabled at EL1 (entry.S), so the
 * vector registers are writable here. The kernel is compiled with
 * -mgeneral-regs-only, which also withholds FP/SIMD instructions from the
 * assembler; the `.arch_extension` directives grant them to this block. */
void arch_user_enter_regs(const arch_user_entry_t* entry) {
    __asm__ volatile("msr daifset, #0xf" ::: "memory");
    if (entry->kernel_sp != 0u) {
        cpu_set_kernel_stack(entry->kernel_sp);
    }
    register const arch_user_entry_t* c __asm__("x9") = entry;
    __asm__ volatile(".arch_extension fp\n\t"
                     ".arch_extension simd\n\t"
                     "msr daifset, #0xf\n\t"
                     "ldr x10, [x9, #16]\n\t"
                     "msr sp_el0, x10\n\t"
                     "ldr x10, [x9, #0]\n\t"
                     "msr elr_el1, x10\n\t"
                     "msr spsr_el1, xzr\n\t"
                     "ldr x30, [x9, #8]\n\t"
                     "ldp x0, x1, [x9, #24]\n\t"
                     "ldp x2, x3, [x9, #40]\n\t"
                     "mov x4, xzr\n\t"
                     "mov x5, xzr\n\t"
                     "mov x6, xzr\n\t"
                     "mov x7, xzr\n\t"
                     "mov x8, xzr\n\t"
                     "mov x11, xzr\n\t"
                     "mov x12, xzr\n\t"
                     "mov x13, xzr\n\t"
                     "mov x14, xzr\n\t"
                     "mov x15, xzr\n\t"
                     "mov x16, xzr\n\t"
                     "mov x17, xzr\n\t"
                     "mov x18, xzr\n\t"
                     "mov x19, xzr\n\t"
                     "mov x20, xzr\n\t"
                     "mov x21, xzr\n\t"
                     "mov x22, xzr\n\t"
                     "mov x23, xzr\n\t"
                     "mov x24, xzr\n\t"
                     "mov x25, xzr\n\t"
                     "mov x26, xzr\n\t"
                     "mov x27, xzr\n\t"
                     "mov x28, xzr\n\t"
                     "mov x29, xzr\n\t"
                     "movi v0.2d, #0\n\t"
                     "movi v1.2d, #0\n\t"
                     "movi v2.2d, #0\n\t"
                     "movi v3.2d, #0\n\t"
                     "movi v4.2d, #0\n\t"
                     "movi v5.2d, #0\n\t"
                     "movi v6.2d, #0\n\t"
                     "movi v7.2d, #0\n\t"
                     "movi v8.2d, #0\n\t"
                     "movi v9.2d, #0\n\t"
                     "movi v10.2d, #0\n\t"
                     "movi v11.2d, #0\n\t"
                     "movi v12.2d, #0\n\t"
                     "movi v13.2d, #0\n\t"
                     "movi v14.2d, #0\n\t"
                     "movi v15.2d, #0\n\t"
                     "movi v16.2d, #0\n\t"
                     "movi v17.2d, #0\n\t"
                     "movi v18.2d, #0\n\t"
                     "movi v19.2d, #0\n\t"
                     "movi v20.2d, #0\n\t"
                     "movi v21.2d, #0\n\t"
                     "movi v22.2d, #0\n\t"
                     "movi v23.2d, #0\n\t"
                     "movi v24.2d, #0\n\t"
                     "movi v25.2d, #0\n\t"
                     "movi v26.2d, #0\n\t"
                     "movi v27.2d, #0\n\t"
                     "movi v28.2d, #0\n\t"
                     "movi v29.2d, #0\n\t"
                     "movi v30.2d, #0\n\t"
                     "movi v31.2d, #0\n\t"
                     "msr fpcr, xzr\n\t"
                     "msr fpsr, xzr\n\t"
                     /* ERET leaves SP_EL1 where it is, and the first
                      * exception from EL0 enters on it: move it to the entry
                      * stack, 16-byte aligned as cpu_set_kernel_stack stores
                      * it. Nothing on the current stack is used again. */
                     "ldr x10, [x9, #56]\n\t"
                     "and x10, x10, #0xfffffffffffffff0\n\t"
                     "cbz x10, 1f\n\t"
                     "mov sp, x10\n\t"
                     "1:\n\t"
                     "mov x9, xzr\n\t"
                     "mov x10, xzr\n\t"
                     "eret"
                     :
                     : "r"(c)
                     : "memory");
    __builtin_unreachable();
}

void arch_user_enter(uint64_t pc, uint64_t sp, uint64_t arg0, uint64_t kernel_sp) {
    arch_user_entry_t entry = {pc, 0u, sp, {arg0, 0u, 0u, 0u}, kernel_sp};
    arch_user_enter_regs(&entry);
}
