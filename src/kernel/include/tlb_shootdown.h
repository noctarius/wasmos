/* tlb_shootdown.h - cross-CPU TLB invalidation by request and acknowledgement.
 *
 * The protocol behind paging_invalidate_range_all on an architecture whose TLB
 * invalidation acts on the executing CPU only (x86_64 INVLPG). An architecture
 * that broadcasts invalidation in hardware (aarch64 TLBI ...IS) does not use it.
 *
 * One request is in flight at a time. The sender takes the request lock,
 * invalidates the range locally, publishes it, marks every other online CPU
 * pending with the request's sequence number, signals each one, and returns
 * once every mark has been cleared. A target clears its mark only AFTER it has
 * invalidated the range, and only while the mark still holds the number it
 * read, so a cleared mark is the acknowledgement of that request.
 *
 * A target answers from the signal handler, and also from a spinlock wait with
 * interrupts masked (tlb_shootdown_poll). The signal must reach a target
 * whatever it is doing, including spinning with interrupts masked on a lock the
 * sender holds; otherwise the sender waits on a CPU that waits on the sender.
 * x86_64 signals with the NMI. The spin-loop answer covers the one wait that
 * otherwise depends on the NMI being delivered: an emulator that holds a CPU's
 * NMI back (QEMU TCG on an arm64 host, #796) leaves it spinning masked. */
#ifndef WASMOS_TLB_SHOOTDOWN_H
#define WASMOS_TLB_SHOOTDOWN_H

#include <stdint.h>

/* Make `cpu` a shootdown target. A CPU calls it for itself once it can take the
 * signal (its NMI vector is installed) and before it runs anything that could
 * cache a translation a later shootdown must reach. Never undone: an online CPU
 * stays a target until the machine stops. */
void tlb_shootdown_cpu_online(uint32_t cpu);

/* Invalidate [va, va + len) on the calling CPU and on every other online CPU,
 * and return once each of them has. The page tables are already updated. Takes
 * the request lock with interrupts masked; callable with other spinlocks held,
 * never from the signal handler. Returns early, after the local invalidation,
 * when a panic is in progress, since a stopped CPU never acknowledges. */
void tlb_shootdown_range(uint64_t va, uint64_t len);

/* The signal handler's half, run first on every signal: if the calling CPU
 * `self` has a pending request, invalidate the published range locally and
 * acknowledge it. Returns 1 when the signal is accounted to shootdown signals
 * sent to this CPU, 0 when none is owed -- the signal was someone else's (on
 * x86_64 an NMI injected for diagnosis), and the caller handles it as such.
 * A foreign signal that arrives between a request's mark and its own signal
 * services the request and is taken as its signal; the request's signal then
 * counts as foreign. A signal whose count a catch-up passed before it arrived
 * (two signals delivered as one, or a request the poll answered first) is
 * still taken as a shootdown's when it arrives; one that never arrives takes
 * the next foreign signal instead. Takes no lock; safe in an NMI. */
int tlb_shootdown_service(uint32_t self);

/* The waiting CPU's half, run by `self` while it spins with interrupts masked
 * (spinlock_lock's retry loop, through arch_spin_masked_poll): if it has a
 * pending request, invalidate the published range locally and acknowledge it,
 * so the request is answered even when the signal is held back. Leaves signal
 * accounting to tlb_shootdown_service: the signal that follows still counts as
 * the request's. Safe to interrupt with the signal handler. Takes no lock. */
void tlb_shootdown_poll(uint32_t self);

/* Architecture hooks the protocol calls. */

/* Invalidate [va, va + len) in the calling CPU's TLB. May flush more. */
void arch_tlb_invalidate_local(uint64_t va, uint64_t len);
/* Deliver the shootdown signal to logical CPU `cpu`, which is not the caller. */
void arch_tlb_shootdown_signal(uint32_t cpu);
/* The calling CPU's logical id. Called with preemption disabled. */
uint32_t arch_tlb_shootdown_self(void);

#endif
