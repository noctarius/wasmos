/* warp_ring3_arch.h - the architecture half of WARP's ring-3 execution model
 * (docs/architecture/31-warp-ring3-implementation.md): the machine code in the
 * trampoline pages, the transition into user mode, and where a host call's
 * arguments are found. Everything else in the model -- the user address space,
 * the VA layout in warp_ring3.h, the syscall numbers and the dispatch -- is
 * neutral.
 *
 * Each architecture header defines WARP_R3_HC_STUB_BYTES, WARP_R3_HC_REG_ARGS,
 * WARP_R3_HC_STACK_ARGS_AT and the inline arch_warp_r3_hostcall_arg; the
 * functions declared below are implemented in
 * src/kernel/arch/<arch>/warp_ring3_<arch>.c. This header is the single
 * selection point. */
#pragma once

#include <stdint.h>

#include "arch/arch_context.h"
#include "warp_ring3.h"

#if defined(WASMOS_ARCH_AARCH64)
#include "arch/aarch64/warp_ring3_arch.h"
#else
#include "arch/x86_64/warp_ring3_arch.h"
#endif

#ifdef __cplusplus
static_assert(WARP_HC_MAX * WARP_R3_HC_STUB_BYTES <= 4096u,
              "the host-call stubs must fit the one WARP_R3_HC_TRAMPOLINE page");
#else
_Static_assert(WARP_HC_MAX* WARP_R3_HC_STUB_BYTES <= 4096u,
               "the host-call stubs must fit the one WARP_R3_HC_TRAMPOLINE page");
#endif

/* Whether every stack slot a host call of `nargs` arguments reads lies inside
 * the ring-3 stack, [WARP_R3_STACK_BASE, WARP_R3_STACK_TOP). The stack pointer
 * is the guest's to set, so it is checked before any argument is read through
 * it; a call that needs no stack argument needs no check. */
static inline int arch_warp_r3_hostcall_stack_ok(const syscall_frame_t* frame, unsigned nargs) {
    if (nargs <= WARP_R3_HC_REG_ARGS) {
        return 1;
    }
    uint64_t span = WARP_R3_HC_STACK_ARGS_AT + (uint64_t)(nargs - WARP_R3_HC_REG_ARGS) * 8u;
    uint64_t sp = arch_syscall_user_sp(frame);
    return sp >= WARP_R3_STACK_BASE && sp <= WARP_R3_STACK_TOP - span;
}

#ifdef __cplusplus
extern "C" {
#endif

/* Write the host-call stub for syscall number `syscall_nr` at `dst`, exactly
 * WARP_R3_HC_STUB_BYTES bytes. The JIT calls the stub with its native calling
 * convention; the stub raises the syscall with `syscall_nr` as the number and
 * the caller's argument registers untouched, and returns to the JIT with the
 * syscall result in the native return register. */
void arch_warp_r3_write_hc_stub(uint8_t* dst, uint32_t syscall_nr);

/* Write the return-trampoline page at `page` (one zeroed 4 KiB page, the
 * kernel alias of the page mapped at WARP_R3_RET_TRAMPOLINE):
 *   +0x00  return stub: raises WASMOS_SYSCALL_WARP_RETURN with the JIT
 *          wrapper's return value as syscall argument 0; never returns.
 *   +0x10  memory-helper stub (WARP_R3_MEMHELPER_TRAMPOLINE): raises
 *          WASMOS_SYSCALL_WARP_MEMORY_HELPER with the caller's argument
 *          registers untouched and returns the result.
 *   +0x20  entry stub (WARP_R3_ENTRY_TRAMPOLINE): records the user stack
 *          pointer at WARP_R3_STACK_BASE + 64 and jumps to the address stored
 *          at WARP_R3_STACK_BASE + 56, preserving the argument registers and
 *          the return-address register.
 * The first two stubs fit in their 16 bytes; the entry stub is the last and may
 * run on towards the end of the page. */
void arch_warp_r3_write_return_page(uint8_t* page);

/* One ring-3 call into a JIT wrapper. */
typedef struct {
    uint64_t entry_va;         /* user VA execution starts at */
    uint64_t return_va;        /* user VA the wrapper returns to */
    uint64_t stack_top_va;     /* user VA one past the top of the ring-3 stack */
    uint8_t* stack_top_kernel; /* kernel alias of stack_top_va */
    uint64_t args[4];          /* the wrapper's first four integer arguments */
    uint64_t kernel_entry_sp;  /* the stack a trap from ring 3 enters on, installed on
                                * the entering CPU with interrupts masked
                                * (arch_user_enter_regs) */
} arch_warp_r3_call_t;

/* The bytes one cross-instance call stub takes (arch_warp_r3_write_call_stub). */
#define WARP_R3_CALL_STUB_BYTES 128u

/* Write the stub through which one instance of a dylink.0 link set calls a
 * function another instance exports (docs/architecture/41-dynamic-libraries.md,
 * "WARP: One Instance per Module"), at `dst`, at most WARP_R3_CALL_STUB_BYTES.
 * The caller binds it as a WARP V2 import, f(params, results, ctx) with the
 * native calling convention: params and results are 8-byte slots in signature
 * order, the slot layout the export wrapper `wrapper_va` reads its serialized
 * arguments in. The stub calls wrapper(params, linmem_va, &trap, results), the
 * target instance's linear-memory base as linMem, and returns when trap is 0.
 * A trap ends the process (doc 41, rule 6): the stub stores the trap code at
 * `trap_slot_va`, the outermost ring-3 frame's trap code, and jumps to
 * `return_va`, the return trampoline, which leaves ring 3 through
 * WASMOS_SYSCALL_WARP_RETURN. Only caller-saved registers are written. */
void arch_warp_r3_write_call_stub(uint8_t* dst, uint64_t wrapper_va, uint64_t linmem_va,
                                  uint64_t trap_slot_va, uint64_t return_va);

/* Write the stub through which a native-backed library's facade instance calls
 * one function of its native payload (docs/architecture/41-dynamic-
 * libraries.md; wasmos_native_lib.h), at `dst`, at most
 * WARP_R3_CALL_STUB_BYTES. The facade binds it as a WARP V2 import,
 * f(params, results, ctx) with the native calling convention. The stub
 * replaces ctx, the third argument, with `linmem_va`, the facade instance's
 * linear-memory base, and jumps to `target_va`, which returns to the caller
 * itself. Only the third argument register and one caller-saved scratch
 * register are written; the stack is untouched. */
void arch_warp_r3_write_native_stub(uint8_t* dst, uint64_t target_va, uint64_t linmem_va);

/* Leave the kernel for user mode at call->entry_va, with interrupts enabled,
 * call->args in the first four argument registers, and the stack pointer and
 * return address arranged so that the wrapper's return lands on
 * call->return_va. Writes to the top of the ring-3 stack through
 * call->stack_top_kernel where the architecture keeps the return address
 * there. The current page-table root must already be the guest's. Never
 * returns: the guest comes back through a syscall. */
__attribute__((noreturn)) void arch_warp_r3_enter(const arch_warp_r3_call_t* call);

#ifdef __cplusplus
}
#endif
