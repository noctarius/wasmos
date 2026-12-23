/* nbridge_switch_x86_64.S - the fiber switch of the native bridge runtime
 * (wasmos/nbridge.h).
 *
 * void wasmos_nbridge_switch(void** save_sp, void* load_sp);
 *
 * Saves the context of the calling stack on that stack, stores its stack
 * pointer in *save_sp, loads `load_sp` and restores the context found there.
 * The context is everything the System V AMD64 ABI (3.2.1, 3.2.3) makes a
 * callee preserve: rbx, rbp, r12-r15, the MXCSR control bits and the x87
 * control word. WARP keeps wasm locals in the callee-saved registers across
 * an import call (libs/warp, x86_64_cc.hpp), so the switch into and out of a
 * fiber preserves the whole set. The direction flag is clear at every call
 * boundary and is not part of the context.
 *
 * Frame, from the saved stack pointer upwards:
 *    0  MXCSR (4 bytes), 4  x87 control word (2 bytes)
 *    8  r15, 16 r14, 24 r13, 32 r12, 40 rbx, 48 rbp
 *   56  return address
 * WASMOS_NBRIDGE_FRAME_BYTES in nbridge.c is this layout. */
    .text
    .globl wasmos_nbridge_switch
    .hidden wasmos_nbridge_switch
    .type wasmos_nbridge_switch, @function
wasmos_nbridge_switch:
    pushq %rbp
    pushq %rbx
    pushq %r12
    pushq %r13
    pushq %r14
    pushq %r15
    subq $8, %rsp
    stmxcsr (%rsp)
    fnstcw 4(%rsp)
    movq %rsp, (%rdi)
    movq %rsi, %rsp
    ldmxcsr (%rsp)
    fldcw 4(%rsp)
    addq $8, %rsp
    popq %r15
    popq %r14
    popq %r13
    popq %r12
    popq %rbx
    popq %rbp
    ret
    .size wasmos_nbridge_switch, .-wasmos_nbridge_switch
    .section .note.GNU-stack,"",@progbits
