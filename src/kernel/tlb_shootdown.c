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
static uint8_t g_online[WASMOS_MAX_CPUS];
/* Set by the sender (release, after the range is published), cleared by the
 * target (release, after its invalidation). */
static uint8_t g_pending[WASMOS_MAX_CPUS];
/* Shootdown signals sent to each CPU (sender, before signalling) and the count
 * that CPU has accounted for (written only by that CPU, in its signal
 * handler). A signal arriving with the two equal was not a shootdown's. */
static uint32_t g_signals_sent[WASMOS_MAX_CPUS];
static uint32_t g_signals_taken[WASMOS_MAX_CPUS];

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
    g_request_va = va;
    g_request_len = len;
    for (uint32_t cpu = 0; cpu < WASMOS_MAX_CPUS; ++cpu) {
        if (cpu == self || !__atomic_load_n(&g_online[cpu], __ATOMIC_ACQUIRE)) {
            continue;
        }
        __atomic_store_n(&g_pending[cpu], 1u, __ATOMIC_RELEASE);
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

int tlb_shootdown_service(uint32_t self) {
    if (self >= WASMOS_MAX_CPUS) {
        return 0;
    }
    /* Read before the pending mark is cleared: the clear lets the next sender
     * mark this CPU and signal it again, and that signal -- held back until
     * this handler returns -- must still find itself owed. */
    uint32_t sent = __atomic_load_n(&g_signals_sent[self], __ATOMIC_ACQUIRE);
    if (__atomic_load_n(&g_pending[self], __ATOMIC_ACQUIRE)) {
        arch_tlb_invalidate_local(g_request_va, g_request_len);
        __atomic_store_n(&g_pending[self], 0u, __ATOMIC_RELEASE);
    }
    if (g_signals_taken[self] == sent) {
        return 0;
    }
    /* Catch up rather than count one: two signals that arrive before the
     * handler runs are delivered as one. */
    g_signals_taken[self] = sent;
    return 1;
}
