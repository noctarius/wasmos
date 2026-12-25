/* diag_cpus.h - the per-CPU half of a diagnosis dump (#993).
 *
 * A running thread's live stack can only be unwound by the CPU executing it,
 * so a dump that says where every CPU is asks each of them. The receiving CPU
 * (the one a diagnosis request reached: the aarch64 doorbell UART's FIQ, the
 * x86_64 monitor NMI) opens a round naming the CPUs it asks, answers for
 * itself, signals the others (arch_diag_signal_others) and waits a bounded
 * time. Each asked CPU records its interrupted pc/sp/fp, pid/tid and a frame-pointer
 * backtrace into its own slot from the signal handler and returns; it never
 * forwards. The receiver then prints every slot as one block, naming the CPUs
 * that did not answer (kpanic.c), the shape kpanic's g_panic_ctx capture has.
 *
 * One round at a time: diag_cpus_begin refuses while another is open, so two
 * receivers never interleave their blocks. A slot belongs to its CPU while the
 * round asks it and is unanswered; the answer is published with a release store
 * of the round number, after which the slot is the receiver's to read until
 * the next round. Takes no lock anywhere, so every function is safe in an NMI
 * or FIQ on a machine wedged holding any lock.
 *
 * The x86_64 signal is the NMI, which also carries the TLB shootdown signal
 * (tlb_shootdown.h) and kpanic's stop. diag_cpus_signal_sent and
 * diag_cpus_signal_take account diagnosis NMIs per CPU beside the shootdown's
 * own accounting, without touching it; aarch64 signals with a dedicated SGI
 * whose INTID says what it is and needs neither. */
#ifndef WASMOS_DIAG_CPUS_H
#define WASMOS_DIAG_CPUS_H

#include <stdint.h>

#include "cpu_local.h"

_Static_assert(WASMOS_MAX_CPUS <= 32, "diag_cpus masks are 32 bits wide");

/* Return addresses a CPU records of its own stack, innermost first. */
#define DIAG_CPU_FRAMES 16u

/* Spin iterations (each an atomic load per unanswered CPU and a relax hint)
 * the receiver waits for answers before printing what it has: well under a
 * second on QEMU TCG, HVF and KVM, and only spent in full when a CPU cannot
 * answer. */
#define DIAG_CPUS_WAIT_SPINS 20000000ULL

/* What one CPU recorded: its interrupted program counter, stack pointer, frame
 * pointer, flags word (RFLAGS, SPSR_EL1) and mode word (x86_64 CS, 0 on
 * aarch64), the pid and tid it was running (0 for none), and `frames` return
 * addresses from its frame-pointer chain. */
typedef struct {
    uint64_t pc, sp, fp, flags, mode;
    uint32_t pid, tid;
    uint32_t frames;
    uint64_t ret[DIAG_CPU_FRAMES];
} diag_cpu_state_t;

/* Open a round asking every CPU whose bit is set in `targets` (bit n = CPU n,
 * n < WASMOS_MAX_CPUS; the receiver includes itself and answers for itself).
 * Returns the round number, never 0, or 0 when another round is open. */
uint32_t diag_cpus_begin(uint32_t targets);

/* Close the open round; a later diag_cpus_begin may open the next. Called by
 * the receiver once it has printed the block. */
void diag_cpus_end(void);

/* 1 while a round is open: from diag_cpus_begin until the receiver has printed
 * the block and the thread table and called diag_cpus_end. */
int diag_cpus_round_open(void);

/* Whether CPU `self` is asked by the open round and has not answered it. */
int diag_cpus_owed(uint32_t self);

/* Record `state` as CPU `self`'s answer to the round that asks it. Returns 1
 * when it answered, 0 when nothing was owed (no round asks it, or it already
 * answered), in which case the slot is left alone. */
int diag_cpus_answer(uint32_t self, const diag_cpu_state_t* state);

/* Wait until every CPU in `targets` has answered `round`, or `spins` iterations
 * have passed. Returns the CPUs that have not answered, as a mask in the shape
 * of `targets` (0 when all did). */
uint32_t diag_cpus_wait(uint32_t round, uint32_t targets, uint64_t spins);

/* The round CPU `cpu` last answered, 0 before its first answer. */
uint32_t diag_cpus_answered_round(uint32_t cpu);

/* CPU `cpu`'s answer to `round`, or 0 when it has not answered that round.
 * Valid until the next diag_cpus_begin. */
const diag_cpu_state_t* diag_cpus_answer_of(uint32_t cpu, uint32_t round);

/* x86_64 NMI accounting. */

/* Count one diagnosis NMI sent to `cpu`. The sender calls it after the round
 * asks the CPU and before the NMI goes out, so the handler that takes the NMI
 * finds it counted. */
void diag_cpus_signal_sent(uint32_t cpu);

/* Account the NMI CPU `self` is handling, after tlb_shootdown_service has
 * accounted it (`shootdown_signal` is that call's result). Returns 1 when the
 * NMI is a diagnosis signal's: one is counted sent and not yet taken, and the
 * shootdown accounting did not take this NMI as its own. Returns 0 otherwise,
 * and the caller handles the NMI as the shootdown's or as a foreign one.
 *
 * The answer itself (diag_cpus_owed / diag_cpus_answer) does not depend on
 * this: a CPU answers a round on whichever NMI it next takes, and this only
 * keeps the diagnosis NMI that follows from being taken as foreign. An NMI the
 * shootdown took leaves the diagnosis signal counted, since that signal is
 * still on its way or was delivered as part of this one; in the second case
 * the count stays until the next foreign NMI on this CPU, which it takes. On
 * x86_64 a foreign NMI reaches CPU 0 only (the monitor's, through LINT1), and
 * CPU 0 is asked only by a round another CPU opened. Takes no lock. */
int diag_cpus_signal_take(uint32_t self, int shootdown_signal);

/* Deliver the diagnosis signal to every CPU in `targets` but the caller: the
 * dedicated diagnosis SGI on aarch64 (Group 0, an FIQ, where the kernel owns the
 * interrupt groups), an NMI on x86_64. Called by the receiver from its FIQ or
 * NMI handler, after diag_cpus_begin. A CPU outside `targets` that receives it
 * anyway (aarch64 raises the SGI on every other CPU) has nothing owed and
 * ignores it. */
void arch_diag_signal_others(uint32_t targets);

/* Test hooks of debug.kpanic_stop_test=3 (kernel_boot_runtime.c), which raises
 * a diagnosis request at the boot CPU while it panics. */

/* Whether another CPU can raise a diagnosis request that reaches the boot CPU
 * while it has IRQs masked: always on x86_64 (an NMI), on aarch64 only with a
 * diagnosis doorbell taken as an FIQ. */
int arch_diag_test_request_possible(void);

/* On the calling CPU (not the boot CPU): mask every interrupt it can mask --
 * IRQs, and FIQs on aarch64, so kpanic's stop does not reach it there -- store
 * 1 to *masked (release), wait until a panic is in progress, raise a diagnosis
 * request at the boot CPU the way one arrives from outside (an NMI on x86_64;
 * on aarch64 the doorbell's SPI made pending at the distributor, as a received
 * byte makes it) and spin. Never returns; on x86_64 kpanic's stop NMI captures
 * the CPU inside the spin. */
__attribute__((noreturn)) void arch_diag_test_request_during_panic(uint32_t* masked);

#endif
