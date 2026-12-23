/* native_start_x86_64.S - _wasmos_native_start, the ELF entry of a native
 * image that runs in ring 3 (native_start.c).
 *
 * The kernel enters it with RSP at the top of the main-thread stack, 16-byte
 * aligned, and every other general register zero (arch_user_enter,
 * src/kernel/include/arch/user_enter.h). The call below pushes the return
 * address, so wasmos_native_start_main starts with RSP + 8 16-byte aligned, as
 * the System V AMD64 ABI requires; RBP is zero, ending a frame-pointer walk.
 * wasmos_native_start_main does not return. */
    .text
    .globl _wasmos_native_start
    .type _wasmos_native_start, @function
_wasmos_native_start:
    xorl %ebp, %ebp
    andq $-16, %rsp
    call wasmos_native_start_main
    ud2
    .size _wasmos_native_start, . - _wasmos_native_start

    .section .note.GNU-stack, "", @progbits
