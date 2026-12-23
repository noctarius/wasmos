/* user_enter_x86_64.c - the iretq into CPL 3. The contract is in
 * arch/user_enter.h. */

#include <stdint.h>

#include "arch/user_enter.h"
#include "cpu.h"

/* The user code and stack selectors process.c installs for ring 3. */
#define USER_ENTER_CS 0x1Bu
#define USER_ENTER_SS 0x23u
/* IF set, so a timer can preempt the code; DF clear, as the SysV ABI requires
 * on entry; bit 1 is reserved-one. */
#define USER_ENTER_RFLAGS 0x202u

/* The four argument registers are loaded from memory operands so the compiler
 * cannot allocate the iretq frame values to them. Once the frame is pushed,
 * every register user mode does not receive -- rax, rbx, rbp, r8..r15 and
 * xmm0..xmm15 -- is cleared, so no kernel value (a stack or heap address, a
 * callee-saved value) reaches ring 3. */
void arch_user_enter_regs(const arch_user_entry_t* entry) {
    __asm__ volatile("cli" ::: "memory");
    if (entry->kernel_sp != 0u) {
        cpu_set_kernel_stack(entry->kernel_sp);
    }
    uint64_t rsp = entry->sp;
    uint64_t rip = entry->pc;
    uint64_t rflags = USER_ENTER_RFLAGS;
    uint64_t cs = USER_ENTER_CS;
    uint64_t ss = USER_ENTER_SS;
    uint64_t a0 = entry->args[0];
    uint64_t a1 = entry->args[1];
    uint64_t a2 = entry->args[2];
    uint64_t a3 = entry->args[3];
    /* IF is clear from the first push to the iretq, which sets it from the
     * frame. */
    __asm__ volatile("cli\n\t"
                     "movq %[a0], %%rdi\n\t"
                     "movq %[a1], %%rsi\n\t"
                     "movq %[a2], %%rdx\n\t"
                     "movq %[a3], %%rcx\n\t"
                     "pushq %[ss]\n\t"
                     "pushq %[rsp_v]\n\t"
                     "pushq %[rf]\n\t"
                     "pushq %[cs]\n\t"
                     "pushq %[rip_v]\n\t"
                     "xorl %%eax, %%eax\n\t"
                     "xorl %%ebx, %%ebx\n\t"
                     "xorl %%ebp, %%ebp\n\t"
                     "xorl %%r8d, %%r8d\n\t"
                     "xorl %%r9d, %%r9d\n\t"
                     "xorl %%r10d, %%r10d\n\t"
                     "xorl %%r11d, %%r11d\n\t"
                     "xorl %%r12d, %%r12d\n\t"
                     "xorl %%r13d, %%r13d\n\t"
                     "xorl %%r14d, %%r14d\n\t"
                     "xorl %%r15d, %%r15d\n\t"
                     "pxor %%xmm0, %%xmm0\n\t"
                     "pxor %%xmm1, %%xmm1\n\t"
                     "pxor %%xmm2, %%xmm2\n\t"
                     "pxor %%xmm3, %%xmm3\n\t"
                     "pxor %%xmm4, %%xmm4\n\t"
                     "pxor %%xmm5, %%xmm5\n\t"
                     "pxor %%xmm6, %%xmm6\n\t"
                     "pxor %%xmm7, %%xmm7\n\t"
                     "pxor %%xmm8, %%xmm8\n\t"
                     "pxor %%xmm9, %%xmm9\n\t"
                     "pxor %%xmm10, %%xmm10\n\t"
                     "pxor %%xmm11, %%xmm11\n\t"
                     "pxor %%xmm12, %%xmm12\n\t"
                     "pxor %%xmm13, %%xmm13\n\t"
                     "pxor %%xmm14, %%xmm14\n\t"
                     "pxor %%xmm15, %%xmm15\n\t"
                     "iretq"
                     :
                     : [a0] "m"(a0),
                       [a1] "m"(a1),
                       [a2] "m"(a2),
                       [a3] "m"(a3),
                       [ss] "r"(ss),
                       [rsp_v] "r"(rsp),
                       [rf] "r"(rflags),
                       [cs] "r"(cs),
                       [rip_v] "r"(rip)
                     : "memory", "rdi", "rsi", "rdx", "rcx");
    __builtin_unreachable();
}

void arch_user_enter(uint64_t pc, uint64_t sp, uint64_t arg0, uint64_t kernel_sp) {
    arch_user_entry_t entry = {pc, 0u, sp, {arg0, 0u, 0u, 0u}, kernel_sp};
    arch_user_enter_regs(&entry);
}
