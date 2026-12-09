#ifndef WASMOS_WASM3_TRAP_H
#define WASMOS_WASM3_TRAP_H

/* Turning a wasm3 guest store into a read-only window into a guest trap.
 *
 * The wasm3 interpreter runs in ring 0 (EL1) and reaches guest memory through
 * the guest's user-VA window, so a guest store into a read-only window
 * (xfer_buffer_map_borrow with READ only) is a kernel-mode write fault. Every
 * m3_Call runs under a checkpoint (wasm3_trap_push + warp_setjmp); the fault
 * handler asks wasm3_trap_fault whether the fault is such a store and, if so,
 * resumes at the address it returns, which longjmps to the checkpoint. The
 * call then fails like a wasm3 trap and the guest dies; the kernel does not.
 *
 * A fault is recovered only when every condition holds; otherwise it stays a
 * kernel fault and panics, as before:
 *   - a write, from kernel mode, while the thread is inside an m3_Call;
 *   - not inside a host call (wasm3_hostcall_enter/leave): a host call can hold
 *     a mutex, a pin or half-done state that the jump would skip. Host calls
 *     never write a read-only window: the range checks generated from the
 *     host-call IDL refuse such a call before its body runs;
 *   - the IRQ-disable depth equals the one recorded when the checkpoint was
 *     armed: every spinlock that masks interrupts raises it, so none is held.
 *     The preemption depth is no such witness: a host call that parks resumes
 *     with the depth of the CPU it resumes on;
 *   - the address lies in a read-only window of the current process.
 *
 * Checkpoints nest (a host call may run a guest export again); each one saves
 * the thread's previous checkpoint and host-call depth and restores them when
 * it is popped. */

#include <stdint.h>

#include "arch/warp_jmp.h"

typedef struct wasm3_trap_ckpt {
    warp_jmp_buf_t jbuf;
    struct wasm3_trap_ckpt* prev; /* the thread's checkpoint before this one */
    uint32_t prev_hostcall_depth; /* the thread's host-call depth before it */
    uint32_t irq_depth;           /* IRQ-disable depth when armed */
    uint64_t fault_addr;          /* set when a fault resumed here */
} wasm3_trap_ckpt_t;

#ifdef __cplusplus
extern "C" {
#endif

/* Make `ckpt` the calling thread's checkpoint; call immediately before
 * warp_setjmp(ckpt->jbuf), in the same function, and pair with
 * wasm3_trap_pop on every path. */
void wasm3_trap_push(wasm3_trap_ckpt_t* ckpt);
void wasm3_trap_pop(wasm3_trap_ckpt_t* ckpt);

/* Bracket a host call's body (the wasm3 host-call trampoline). */
void wasm3_hostcall_enter(void);
void wasm3_hostcall_leave(void);

/* From a kernel-mode page fault / EL1 data abort at `addr`: the address to
 * resume at when the fault is a recoverable guest store (see above), else 0.
 * Takes no lock unless the depths show none is held. A WARP kernel answers 0. */
uintptr_t wasm3_trap_fault(uint64_t addr, int is_write);

/* Whether the current process may have `len` bytes at guest offset `off`
 * written by a host call: 0 when the range overlaps one of its read-only
 * windows. Implemented with the window table (wasm3/link.c). */
int wasm3_guest_out_writable(uint32_t pid, uint32_t off, uint32_t len);

/* Whether the user VA `addr` lies in a read-only window of `pid`. */
int wasm3_addr_in_readonly_window(uint32_t pid, uint32_t context_id, uint64_t addr);

#ifdef __cplusplus
}
#endif

#endif
