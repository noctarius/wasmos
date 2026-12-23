/* warp_ring3_aarch64.c - aarch64 machine code for WARP's ring-3 trampolines and
 * the entry into a JIT wrapper. The contract is in arch/warp_ring3_arch.h; the
 * model is docs/architecture/31-warp-ring3-implementation.md.
 *
 * Instructions are little-endian 32-bit words, written through the kernel alias
 * of the page; ring3_trampolines.c syncs the instruction cache afterwards. */

#include <stddef.h>
#include <stdint.h>

#include "arch/user_enter.h"
#include "arch/warp_ring3_arch.h"
#include "syscall.h"
#include "warp_ring3.h"

#define A64_SVC0 0xD4000001u /* svc #0 */
#define A64_RET 0xD65F03C0u  /* ret (x30) */
#define A64_BRK0 0xD4200000u /* brk #0 */
#define A64_BR_X16 0xD61F0200u
#define A64_MOV_X17_SP 0x910003F1u    /* add x17, sp, #0 */
#define A64_STR_X17_X16_8 0xF9000611u /* str x17, [x16, #8] */
#define A64_LDR_X16_X16 0xF9400210u   /* ldr x16, [x16] */

static void put_insn(uint8_t* p, uint32_t insn) {
    p[0] = (uint8_t)(insn & 0xFFu);
    p[1] = (uint8_t)((insn >> 8) & 0xFFu);
    p[2] = (uint8_t)((insn >> 16) & 0xFFu);
    p[3] = (uint8_t)((insn >> 24) & 0xFFu);
}

/* The stub records the stack pointer at ENTRY_SP with `str x17, [x16, #8]`,
 * x16 holding &ENTRY_TARGET. */
_Static_assert(WARP_R3_FRAME_ENTRY_SP == WARP_R3_FRAME_ENTRY_TARGET + 8u,
               "the entry stub stores the stack pointer 8 bytes past the target");
/* Every syscall number a stub loads fits movz's 16-bit immediate. */
_Static_assert(WARP_HC_SYSCALL_BASE + WARP_HC_MAX - 1u <= 0xFFFFu,
               "host-call syscall numbers must fit movz x8, #imm16");
_Static_assert(WASMOS_SYSCALL_WARP_RETURN <= 0xFFFFu &&
                   WASMOS_SYSCALL_WARP_MEMORY_HELPER <= 0xFFFFu,
               "the return-page syscall numbers must fit movz x8, #imm16");

/* movz x8, #imm16 */
static uint32_t a64_movz_x8(uint32_t imm16) {
    return 0xD2800000u | ((imm16 & 0xFFFFu) << 5) | 8u;
}

/* adr x16, #off (off within +-1 MiB) */
static uint32_t a64_adr_x16(int64_t off) {
    uint32_t imm = (uint32_t)off & 0x1FFFFFu;
    return 0x10000000u | ((imm & 3u) << 29) | ((imm >> 2) << 5) | 16u;
}

void arch_warp_r3_write_hc_stub(uint8_t* dst, uint32_t syscall_nr) {
    put_insn(dst, a64_movz_x8(syscall_nr));
    put_insn(dst + 4, A64_SVC0);
    put_insn(dst + 8, A64_RET);
    put_insn(dst + 12, A64_BRK0);
}

void arch_warp_r3_write_return_page(uint8_t* page) {
    /* Return stub. The wrapper's result is already in x0, syscall argument 0. */
    put_insn(page + 0x00, a64_movz_x8(WASMOS_SYSCALL_WARP_RETURN));
    put_insn(page + 0x04, A64_SVC0);
    put_insn(page + 0x08, A64_BRK0);

    /* Memory-helper stub. */
    put_insn(page + 0x10, a64_movz_x8(WASMOS_SYSCALL_WARP_MEMORY_HELPER));
    put_insn(page + 0x14, A64_SVC0);
    put_insn(page + 0x18, A64_RET);

    /* Entry stub, addressing the scratch slots PC-relatively (the ring-3 stack
     * follows this page): x16 = &entryTarget; [x16 + 8] = sp; br [x16]. x16 and
     * x17 are the intra-procedure-call scratch registers, so x0..x3 and x30 reach
     * the wrapper untouched. */
    uint8_t* et = page + (WARP_R3_ENTRY_TRAMPOLINE - WARP_R3_RET_TRAMPOLINE);
    int64_t target_off = (int64_t)(WARP_R3_STACK_BASE + WARP_R3_FRAME_ENTRY_TARGET) -
                         (int64_t)WARP_R3_ENTRY_TRAMPOLINE;
    put_insn(et + 0, a64_adr_x16(target_off));
    put_insn(et + 4, A64_MOV_X17_SP);
    put_insn(et + 8, A64_STR_X17_X16_8);
    put_insn(et + 12, A64_LDR_X16_X16);
    put_insn(et + 16, A64_BR_X16);
}

/* ldr xT, <literal at `off` bytes from this instruction> */
static uint32_t a64_ldr_literal(uint32_t rt, uint32_t off) {
    return 0x58000000u | ((off / 4u) << 5) | rt;
}

static void put_u64(uint8_t* p, uint64_t v) {
    put_insn(p, (uint32_t)v);
    put_insn(p + 4, (uint32_t)(v >> 32));
}

/* AAPCS64: the stub is entered with params in x0, results in x1, ctx in x2;
 * the wrapper takes (x0, x1, x2, x3). The literals follow the code.
 *    0 stp x29, x30, [sp, #-32]!     16 bytes of frame + the trap slot
 *    4 str xzr, [sp, #16]
 *    8 mov x3, x1                     results
 *   12 add x2, sp, #16                &trap
 *   16 ldr x1, linmem
 *   20 ldr x16, wrapper
 *   24 blr x16
 *   28 ldr x9, [sp, #16]
 *   32 cbnz x9, 44
 *   36 ldp x29, x30, [sp], #32
 *   40 ret
 *   44 ldr x10, trap_slot
 *   48 str x9, [x10]
 *   52 ldr x16, return
 *   56 br x16
 *   60 brk #0
 *   64 linmem, 72 wrapper, 80 trap_slot, 88 return */
void arch_warp_r3_write_call_stub(uint8_t* dst, uint64_t wrapper_va, uint64_t linmem_va,
                                  uint64_t trap_slot_va, uint64_t return_va) {
    put_insn(dst + 0, 0xA9BE7BFDu);
    put_insn(dst + 4, 0xF9000BFFu);
    put_insn(dst + 8, 0xAA0103E3u);
    put_insn(dst + 12, 0x910043E2u);
    put_insn(dst + 16, a64_ldr_literal(1u, 64u - 16u));
    put_insn(dst + 20, a64_ldr_literal(16u, 72u - 20u));
    put_insn(dst + 24, 0xD63F0200u);
    put_insn(dst + 28, 0xF9400BE9u);
    put_insn(dst + 32, 0xB5000000u | (((44u - 32u) / 4u) << 5) | 9u);
    put_insn(dst + 36, 0xA8C27BFDu);
    put_insn(dst + 40, A64_RET);
    put_insn(dst + 44, a64_ldr_literal(10u, 80u - 44u));
    put_insn(dst + 48, 0xF9000149u);
    put_insn(dst + 52, a64_ldr_literal(16u, 88u - 52u));
    put_insn(dst + 56, A64_BR_X16);
    put_insn(dst + 60, A64_BRK0);
    put_u64(dst + 64, linmem_va);
    put_u64(dst + 72, wrapper_va);
    put_u64(dst + 80, trap_slot_va);
    put_u64(dst + 88, return_va);
}

/* AAPCS64: ctx is x2; x16 is an intra-procedure-call scratch register.
 *    0 ldr x2, linmem
 *    4 ldr x16, target
 *    8 br x16
 *   12 brk #0
 *   16 linmem, 24 target */
void arch_warp_r3_write_native_stub(uint8_t* dst, uint64_t target_va, uint64_t linmem_va) {
    put_insn(dst + 0, a64_ldr_literal(2u, 16u - 0u));
    put_insn(dst + 4, a64_ldr_literal(16u, 24u - 4u));
    put_insn(dst + 8, A64_BR_X16);
    put_insn(dst + 12, A64_BRK0);
    put_u64(dst + 16, linmem_va);
    put_u64(dst + 24, target_va);
}

/* The return address goes in x30 (arch_user_entry_t.link), so nothing is
 * written to the ring-3 stack. */
void arch_warp_r3_enter(const arch_warp_r3_call_t* call) {
    arch_user_entry_t entry = {call->entry_va,
                               call->return_va,
                               call->stack_top_va,
                               {call->args[0], call->args[1], call->args[2], call->args[3]},
                               call->kernel_entry_sp};
    arch_user_enter_regs(&entry);
}
