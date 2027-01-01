/* backtrace.h - the return addresses of interrupted kernel code.
 *
 * The kernel keeps frame pointers (-fno-omit-frame-pointer): a function links a
 * frame record whose first word is its caller's frame pointer and whose second
 * is its own return address (arch_context.h, arch_read_fp). A walk of that chain
 * from an interrupted frame pointer misses the interrupted function's caller
 * whenever the function's own record is not linked at that instant: before its
 * prologue has linked it (its first instruction, a shrink-wrapped early-exit
 * path) and after its epilogue has unlinked it (the `ret` or the jump of a tail
 * call). The frame pointer then still is the caller's, so the chain starts one
 * frame too high. backtrace_interrupted asks the architecture for that missing
 * return address (arch_backtrace_unlinked_return) before walking the chain.
 *
 * Callers are the NMI/FIQ diagnosis answer and the panic dump: nothing here
 * takes a lock, and every word read is screened first (backtrace_stack_ok,
 * backtrace_code_ok), so a bad pointer ends the walk instead of faulting.
 * Diagnostic only: on a running machine a stack can change under the walk. */
#ifndef WASMOS_BACKTRACE_H
#define WASMOS_BACKTRACE_H

#include <stdint.h>

/* Up to `max` return addresses of the code interrupted with stack pointer `sp`
 * and frame pointer `fp`, innermost first, stored in `ret`; returns how many.
 * The first may come from the stack (arch_backtrace_unlinked_return), the rest
 * come from the frame-record chain at `fp`, which ends at a record that fails
 * backtrace_stack_ok, at a return address of 0 (a thread's outermost record),
 * or at a record that does not lie above the one before it. */
uint32_t backtrace_interrupted(uint64_t sp, uint64_t fp, uint64_t* ret, uint32_t max);

/* The return address of an interrupted function whose frame record is not
 * linked, read from the stack at `sp`, stored in *ret: returns 1 when there is
 * one, 0 when the record at `fp` is the interrupted function's own (or the
 * stack does not show otherwise). Per architecture (arch/<arch>/backtrace_*.c). */
int arch_backtrace_unlinked_return(uint64_t sp, uint64_t fp, uint64_t* ret);

/* Whether the 8-byte word at `addr` lies in mapped kernel memory and is
 * aligned, so a stack walk can read it without faulting. The kernel defines it
 * in kpanic.c; a host test defines its own. */
int backtrace_stack_ok(uint64_t addr);

/* Whether the code byte at `addr` lies in the kernel image and is mapped, so
 * the bytes before a candidate return address can be read. The kernel defines
 * it in kpanic.c; a host test defines its own. */
int backtrace_code_ok(uint64_t addr);

#endif
