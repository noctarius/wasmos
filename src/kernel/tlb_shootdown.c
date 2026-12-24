/* tlb_shootdown.c - cross-CPU TLB invalidation by request and acknowledgement.
 * See tlb_shootdown.h for the protocol. */
#include "tlb_shootdown.h"

#include "cpu_local.h"
#include "kpanic.h"
#include "sync/spinlock.h"

/* Serialises requests: the published range belongs to the holder until every
 * target has acknowledged it. */
static ksync_spinlock_t g_request_lock;
static uint64_t g_request_va;
static uint64_t g_request_len;
/* The sequence number of the last request, under the request lock. Never 0
 * once a request has been made: 0 marks no request pending. */
static uint32_t g_request_seq;
static uint8_t g_online[WASMOS_MAX_CPUS];
/* The sequence number of the request owed by each CPU, 0 for none. Set by the
 * sender (release, after the range is published), cleared by the target
 * (release, after its invalidation) only while it still holds the number the
 * target read: an acknowledgement belongs to the request it invalidated. */
static uint32_t g_pending[WASMOS_MAX_CPUS];
/* Shootdown signals sent to each CPU (sender, before signalling) and the count
 * that CPU has accounted for (written only by that CPU, in its signal
 * handler). A signal arriving with the two equal was not a shootdown's. */
static uint32_t g_signals_sent[WASMOS_MAX_CPUS];
static uint32_t g_signals_taken[WASMOS_MAX_CPUS];
/* Signals a CPU's handler counted as taken before they arrived (written only
 * by that CPU, in its signal handler): each one's NMI may still come, and finds
 * nothing owed when it does. */
static uint32_t g_signals_ahead[WASMOS_MAX_CPUS];

void tlb_shootdown_cpu_online(uint32_t cpu) {
    if (cpu < WASMOS_MAX_CPUS) {
        __atomic_store_n(&g_online[cpu], 1u, __ATOMIC_RELEASE);
    }
}

void tlb_shootdown_range(uint64_t va, uint64_t len) {
    uint32_t targets[WASMOS_MAX_CPUS];
    uint32_t count = 0;
    if (len == 0u) {
        return;
    }
    ksync_spinlock_lock(&g_request_lock);
    uint32_t self = arch_tlb_shootdown_self();
    arch_tlb_invalidate_local(va, len);
    if (kpanic_in_progress()) {
        ksync_spinlock_unlock(&g_request_lock);
        return;
    }
    __atomic_store_n(&g_request_va, va, __ATOMIC_RELAXED);
    __atomic_store_n(&g_request_len, len, __ATOMIC_RELAXED);
    if (++g_request_seq == 0u) {
        g_request_seq = 1u;
    }
    for (uint32_t cpu = 0; cpu < WASMOS_MAX_CPUS; ++cpu) {
        if (cpu == self || !__atomic_load_n(&g_online[cpu], __ATOMIC_ACQUIRE)) {
            continue;
        }
        __atomic_store_n(&g_pending[cpu], g_request_seq, __ATOMIC_RELEASE);
        targets[count++] = cpu;
    }
    for (uint32_t i = 0; i < count; ++i) {
        __atomic_fetch_add(&g_signals_sent[targets[i]], 1u, __ATOMIC_RELEASE);
        arch_tlb_shootdown_signal(targets[i]);
    }
    for (uint32_t i = 0; i < count; ++i) {
        while (__atomic_load_n(&g_pending[targets[i]], __ATOMIC_ACQUIRE)) {
            if (kpanic_in_progress()) {
                ksync_spinlock_unlock(&g_request_lock);
                return;
            }
        }
    }
    ksync_spinlock_unlock(&g_request_lock);
}

/* Invalidate and acknowledge the request `self` owes, if any. The range is read
 * after the sequence number, so it is the one published for that request
 * unless the request was acknowledged meanwhile (by the signal handler
 * interrupting a poll) and the next one published: the range is then the next
 * request's, an invalidation it is owed anyway, and the exchange fails
 * because the mark holds the next number, leaving that request pending. */
static void service_pending(uint32_t self) {
    uint32_t seq = __atomic_load_n(&g_pending[self], __ATOMIC_ACQUIRE);
    if (seq == 0u) {
        return;
    }
    arch_tlb_invalidate_local(__atomic_load_n(&g_request_va, __ATOMIC_RELAXED),
                              __atomic_load_n(&g_request_len, __ATOMIC_RELAXED));
    __atomic_compare_exchange_n(&g_pending[self], &seq, 0u, 0, __ATOMIC_RELEASE, __ATOMIC_RELAXED);
}

void tlb_shootdown_poll(uint32_t self) {
    if (self < WASMOS_MAX_CPUS) {
        service_pending(self);
    }
}

int tlb_shootdown_service(uint32_t self) {
    if (self >= WASMOS_MAX_CPUS) {
        return 0;
    }
    /* Read before the pending mark is cleared: the clear lets the next sender
     * mark this CPU and signal it again, and that signal -- held back until
     * this handler returns -- must still find itself owed. */
    uint32_t sent = __atomic_load_n(&g_signals_sent[self], __ATOMIC_ACQUIRE);
    service_pending(self);
    if (g_signals_taken[self] != sent) {
        /* Catch up rather than count one: two signals that arrive before the
         * handler runs are delivered as one. The signals counted beyond this
         * one may also still be on their way: the poll answers a request
         * without its signal, so the next request can be marked and
         * signalled before that signal arrives, and this catch-up then
         * passes the next request's signal too. */
        g_signals_ahead[self] += sent - g_signals_taken[self] - 1u;
        g_signals_taken[self] = sent;
        return 1;
    }
    /* Nothing owed: the late signal of one counted ahead, while any is. One
     * that was delivered as part of an earlier signal never arrives, and its
     * count takes the next foreign NMI instead.
     * TODO(#969): such a count never expires, so each one swallows a later
     * diagnosis NMI. */
    if (g_signals_ahead[self] != 0u) {
        --g_signals_ahead[self];
        return 1;
    }
    return 0;
}
