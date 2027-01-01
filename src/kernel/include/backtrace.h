/* backtrace.h - the return addresses of interrupted kernel code.
 *
 * The kernel keeps frame pointers (-fno-omit-frame-pointer): a function links a
 * frame record whose first word is its caller's frame pointer and whose second
 * is its own return address (arch_context.h, arch_read_fp). A walk of that chain
 * from an interrupted frame pointer misses the interrupted function's caller
 * whenever the function's own record is not linked at that instant: before its
 * prologue has linked it (its first instruction, a shrink-wrapped early-exit
 * path), after its epilogue has unlinked it (the return or the jump of a tail
 * call), and throughout a leaf function that links none. The frame pointer then
 * still is the caller's, so the chain starts one frame too high.
 * backtrace_interrupted asks the architecture for that missing return address
 * (arch_backtrace_unlinked_return) before walking the chain.
 *
 * Callers are the NMI/FIQ diagnosis answer and the panic dump: nothing here
 * takes a lock, and every word read is screened first (backtrace_stack_ok,
 * backtrace_code_ok), so a bad pointer ends the walk instead of faulting.
 * Diagnostic only: on a running machine a stack can change under the walk. */
#ifndef WASMOS_BACKTRACE_H
#define WASMOS_BACKTRACE_H

#include <stdint.h>

/* The interrupted state a backtrace starts from: program counter, stack
 * pointer, frame pointer, and link register (aarch64 x30; 0 on x86_64, whose
 * return addresses are on the stack). */
typedef struct {
    uint64_t pc, sp, fp, lr;
} backtrace_regs_t;

/* Up to `max` return addresses of the code interrupted in state `regs`,
 * innermost first, stored in `ret`; returns how many. The first may come from
 * the architecture (arch_backtrace_unlinked_return), the rest come from the
 * frame-record chain at regs->fp, which ends at a record that fails
 * backtrace_stack_ok, at a return address of 0 (a thread's outermost record),
 * or at a record that does not lie above the one before it. */
uint32_t backtrace_interrupted(const backtrace_regs_t* regs, uint64_t* ret, uint32_t max);

/* The return address of an interrupted function whose frame record is not
 * linked, stored in *ret: returns 1 when there is one, 0 when the record at
 * regs->fp is the interrupted function's own (or the state does not show
 * otherwise). Per architecture (arch/<arch>/backtrace_*.c): x86_64 reads it
 * from the stack, aarch64 from the link register. */
int arch_backtrace_unlinked_return(const backtrace_regs_t* regs, uint64_t* ret);

/* Whether the 8-byte word at `addr` lies in mapped kernel memory and is
 * aligned, so a stack walk can read it without faulting. The kernel defines it
 * in kpanic.c; a host test defines its own. */
int backtrace_stack_ok(uint64_t addr);

/* Whether the code byte at `addr` lies in the kernel's code (.text) and is
 * mapped, so the bytes before a candidate return address can be read. The kernel defines
 * it in kpanic.c; a host test defines its own. */
int backtrace_code_ok(uint64_t addr);

/* The start of the kernel function containing the code byte at `addr`, stored
 * in *start: returns 1 when `addr` lies in the kernel's code (.text) and a
 * function starts at or below it, 0 otherwise. Two addresses with the same start lie in
 * the same function. The kernel defines it in kpanic.c (kallsyms); a host test
 * defines its own. */
int backtrace_function_start(uint64_t addr, uint64_t* start);

#endif
