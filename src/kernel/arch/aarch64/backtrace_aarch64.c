/* backtrace_aarch64.c - the unlinked return address of interrupted aarch64 code
 * (backtrace.h).
 *
 * `bl`/`blr` leave the return address in x30 (LR). A function compiled with
 * frame pointers stores it in its frame record (`stp x29, x30, [sp, ...]`, then
 * x29 = the record; AAPCS64, "The Frame Pointer"), and clang links a record
 * only in a function that makes a call or spills LR. Outside its
 * linked range -- a leaf function that links no record, the instructions before
 * the prologue's `mov x29, sp`, those after the epilogue's `ldp x29, x30`, the
 * jump of a tail call -- x29 is still its caller's frame pointer and LR holds
 * the return address into that caller, which the walk from x29 never reads.
 *
 * LR alone does not say which case applies: inside the linked range it holds
 * the return address the record already carries (before the function's first
 * call), a return address into the function itself (after one), or, once saved,
 * any value the register allocator puts in x30. LR is taken as the missing
 * return address only when all of these hold:
 *
 *   a `bl` or `blr` ends at it (it is a return address at all);
 *   that call lies in a different function from pc (it is not the interrupted
 *       function's own call returning, and not the caller itself interrupted
 *       after the call came back, where the record at x29 is the caller's own);
 *   the record at x29 does not hold it (the function has linked its record but
 *       has made no call yet).
 *
 * The first two tests read only the kernel's .text (backtrace_code_ok,
 * backtrace_function_start), so LR is not taken when pc or LR lies outside it:
 * a kernel leaf called from ring-0 JIT code in the physmap loses its caller, as
 * the walk from x29 alone does. A value the allocator keeps in a saved x30 that
 * happens to pass adds one spurious frame; the walk then still reports every
 * real frame unless the bound (DIAG_CPU_FRAMES) cuts off the outermost one. A
 * recursive call interrupted in its unlinked range fails the second test and
 * loses the frame, as the walk from x29 alone does. */
#include "backtrace.h"

/* BL imm26 and BLR Xn (Arm ARM C6.2, "BL", "BLR"). */
#define INSN_BL_MASK 0xfc000000u
#define INSN_BL 0x94000000u
#define INSN_BLR_MASK 0xfffffc1fu
#define INSN_BLR 0xd63f0000u

/* Whether a call instruction ends at `addr`: the 4-byte instruction before it
 * is in the kernel image, mapped, and a BL or BLR. An aligned instruction never
 * straddles a page, so one screen covers it. */
static int is_return_address(uint64_t addr) {
    if ((addr & 3u) != 0u || addr < sizeof(uint32_t) ||
        !backtrace_code_ok(addr - sizeof(uint32_t))) {
        return 0;
    }
    uint32_t insn = *ptr_cast(const uint32_t, addr - sizeof(uint32_t));
    return (insn & INSN_BL_MASK) == INSN_BL || (insn & INSN_BLR_MASK) == INSN_BLR;
}

int arch_backtrace_unlinked_return(const backtrace_regs_t* regs, uint64_t* ret) {
    uint64_t lr = regs->lr;
    if (!is_return_address(lr)) {
        return 0;
    }
    /* The call is named by its own address: a return address past a call to a
     * noreturn function is the first byte of the next function. */
    uint64_t pc_function = 0;
    uint64_t call_function = 0;
    if (!backtrace_function_start(regs->pc, &pc_function) ||
        !backtrace_function_start(lr - sizeof(uint32_t), &call_function) ||
        pc_function == call_function) {
        return 0;
    }
    uint64_t fp = regs->fp;
    if (backtrace_stack_ok(fp) && backtrace_stack_ok(fp + sizeof(uint64_t)) &&
        ptr_cast(const uint64_t, fp)[1] == lr) {
        return 0;
    }
    *ret = lr;
    return 1;
}
