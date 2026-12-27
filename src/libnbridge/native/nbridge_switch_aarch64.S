/* nbridge_switch_aarch64.S - the fiber switch of the native bridge runtime
 * (wasmos/nbridge.h).
 *
 * void wasmos_nbridge_switch(void** save_sp, void* load_sp);
 *
 * Saves the context of the calling stack on that stack, stores its stack
 * pointer in *save_sp, loads `load_sp` and restores the context found there.
 * The context is everything AAPCS64 (6.1.1, 6.1.2) makes a callee preserve:
 * x19-x28, x29, x30, the low halves of v8-v15, and FPCR. WARP keeps wasm
 * locals in x19-x25 and d8, d12-d15 across an import call and its
 * linear-memory base in x29 (libs/warp, aarch64_cc.hpp), so x29 is saved as a
 * value, not followed as a frame record.
 *
 * Frame, from the saved stack pointer upwards (176 bytes, 16-byte aligned):
 *    0  x19 x20, 16 x21 x22, 32 x23 x24, 48 x25 x26, 64 x27 x28
 *   80  x29 x30 (the return address)
 *   96  d8 d9, 112 d10 d11, 128 d12 d13, 144 d14 d15
 *  160  FPCR
 * WASMOS_NBRIDGE_FRAME_BYTES in nbridge.c is this layout.
 *
 * A payload is ELF; the Mach-O branch is a macOS host build of the runtime
 * (tests/unit/test_nbridge_fibers.c), where C symbols carry a leading
 * underscore and there is no symbol type, size or stack note. */
#if defined(__APPLE__)
#define WASMOS_NBRIDGE_SWITCH _wasmos_nbridge_switch
#else
#define WASMOS_NBRIDGE_SWITCH wasmos_nbridge_switch
#endif
    .text
    .arch_extension fp
    .globl WASMOS_NBRIDGE_SWITCH
#if defined(__APPLE__)
    .private_extern WASMOS_NBRIDGE_SWITCH
#else
    .hidden WASMOS_NBRIDGE_SWITCH
    .type WASMOS_NBRIDGE_SWITCH, %function
#endif
WASMOS_NBRIDGE_SWITCH:
    sub sp, sp, #176
    stp x19, x20, [sp, #0]
    stp x21, x22, [sp, #16]
    stp x23, x24, [sp, #32]
    stp x25, x26, [sp, #48]
    stp x27, x28, [sp, #64]
    stp x29, x30, [sp, #80]
    stp d8, d9, [sp, #96]
    stp d10, d11, [sp, #112]
    stp d12, d13, [sp, #128]
    stp d14, d15, [sp, #144]
    mrs x9, fpcr
    str x9, [sp, #160]
    mov x9, sp
    str x9, [x0]
    mov sp, x1
    ldr x9, [sp, #160]
    msr fpcr, x9
    ldp x19, x20, [sp, #0]
    ldp x21, x22, [sp, #16]
    ldp x23, x24, [sp, #32]
    ldp x25, x26, [sp, #48]
    ldp x27, x28, [sp, #64]
    ldp x29, x30, [sp, #80]
    ldp d8, d9, [sp, #96]
    ldp d10, d11, [sp, #112]
    ldp d12, d13, [sp, #128]
    ldp d14, d15, [sp, #144]
    add sp, sp, #176
    ret
#if !defined(__APPLE__)
    .size WASMOS_NBRIDGE_SWITCH, .-WASMOS_NBRIDGE_SWITCH
    .section .note.GNU-stack,"",%progbits
#endif
