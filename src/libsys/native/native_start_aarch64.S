/* native_start_aarch64.S - _wasmos_native_start, the ELF entry of a native
 * image that runs in ring 3 (native_start.c).
 *
 * The kernel enters it at EL0 with SP_EL0 at the top of the main-thread
 * stack, 16-byte aligned as AAPCS64 requires at every public interface
 * (arch_user_enter, src/kernel/include/arch/user_enter.h). x29 and x30 are
 * zeroed so a frame-record walk ends here. wasmos_native_start_main does not
 * return. */
    .text
    .globl _wasmos_native_start
    .type _wasmos_native_start, %function
_wasmos_native_start:
    mov x29, #0
    mov x30, #0
    mov x9, sp
    and x9, x9, #~15
    mov sp, x9
    bl wasmos_native_start_main
    brk #0
    .size _wasmos_native_start, . - _wasmos_native_start

    .section .note.GNU-stack, "", %progbits
