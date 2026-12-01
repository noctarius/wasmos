/* kpanic.h - Unified kernel panic: stop the whole machine and dump every CPU.
 *
 * kpanic() is the single fatal-error entry point. It:
 *   1. wins a global first-panicker race (so concurrent panics don't interleave),
 *   2. NMI-IPIs every other CPU (NMI cannot be masked by cli, so even a CPU
 *      spinning with interrupts disabled is stopped),
 *   3. each stopped CPU snapshots its interrupted register context/stack into a
 *      per-CPU slot and halts,
 *   4. the panicking CPU dumps the reason plus every CPU's context + backtrace,
 *   5. halts forever.
 *
 * kpanic_nmi() is what the arch NMI entry calls with the interrupted register
 * state (x86_64: isr_nmi -> x86_nmi_handler). During a panic it performs the
 * per-CPU capture; outside a panic an NMI is unexpected and it just logs and
 * returns.
 */
#pragma once

#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

/* Stop the machine.  `reason` is a short NUL-terminated description and `a`/`b` are two
 * free-form context values printed as hex alongside it (0 when there is nothing useful
 * to pass).  Disables interrupts immediately and never returns; a second caller — on any
 * CPU — halts silently so the first panicker's dump is not interleaved.  Callable from
 * any context, including an ISR and before scheduling exists. */
__attribute__((noreturn)) void kpanic(const char* reason, uint64_t a, uint64_t b);

/* Record the register context a fault came from, so a later kpanic reports the faulting
 * instruction instead of the panic call site.  Called by exception entry paths with the
 * faulting program counter, stack pointer, frame pointer, flags word and mode word
 * (x86_64: rip, rsp, rbp, rflags, cs from the IRET frame); the calling CPU's slot is
 * filled in, and once captured it is not overwritten by kpanic's own self-capture.  A
 * CPU id past WASMOS_MAX_CPUS is silently ignored. */
void kpanic_capture_origin(uint64_t pc, uint64_t sp, uint64_t fp, uint64_t flags, uint64_t mode);

/* 1 once some CPU has entered kpanic, 0 before. A loop that waits on another CPU
 * checks it: a stopped CPU never answers. */
int kpanic_in_progress(void);

/* NMI handler body, called by the arch NMI entry with the interrupted state (same five
 * values as kpanic_capture_origin).  During a panic it captures this CPU and halts
 * forever; otherwise it logs the unexpected NMI, dumps the thread table and returns. */
void kpanic_nmi(uint64_t pc, uint64_t sp, uint64_t fp, uint64_t flags, uint64_t mode);

/* One line per live thread -- state, block reason, run-queue membership and the
 * wake handshake flags -- written with the UNLOCKED serial writer and taking no
 * locks, so it also works on a machine that is wedged holding them.  `reason` is
 * printed verbatim as the dump's tag.  Diagnostic only: fields are read racily
 * and a single implausible line is a torn read, not evidence.  Reached from the
 * NMI path, which is how a wedged guest is asked what its threads are doing. */
void diag_dump_threads(const char* reason);

/* Every scheduler tripwire's running total on one line.  Called by
 * diag_dump_threads, and separately callable because the counters are the only
 * honest reading of those tripwires: each one rate-limits its own log to powers
 * of two, so an absent log line is not evidence that the event did not fire. */
void diag_dump_sched_counters(void);

#ifdef __cplusplus
}
#endif
