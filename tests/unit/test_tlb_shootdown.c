/* Host unit test for the TLB shootdown protocol (src/kernel/tlb_shootdown.c).
 *
 * Each simulated CPU is two pthreads sharing one CPU id: a worker that sends
 * requests, and a signal thread standing in for the NMI, which interrupts the
 * CPU whatever the worker is doing (including spinning on the request lock).
 * The arch hooks record which CPU invalidated which range and how often each
 * CPU was signalled.
 *
 * Each case returns 0 to pass or __LINE__ to fail (test_shuffle.h). */
#include "tlb_shootdown.h"

#include <pthread.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>
#include <time.h>

#include "cpu_local.h"
#include "test_shuffle.h"

#define NCPU 4u

static _Thread_local uint32_t t_cpu;
static uint32_t g_signalled[WASMOS_MAX_CPUS];
static uint32_t g_signal_pending[WASMOS_MAX_CPUS];
static uint32_t g_invalidations[WASMOS_MAX_CPUS];
static uint64_t g_last_va[WASMOS_MAX_CPUS];
static uint32_t g_deaf[WASMOS_MAX_CPUS]; /* a CPU that never answers */
static uint32_t g_panicking;
static uint32_t g_stop;
static uint8_t g_online_set;

int kpanic_in_progress(void) {
    return (int)__atomic_load_n(&g_panicking, __ATOMIC_ACQUIRE);
}

void arch_tlb_invalidate_local(uint64_t va, uint64_t len) {
    (void)len;
    __atomic_store_n(&g_last_va[t_cpu], va, __ATOMIC_RELAXED);
    __atomic_fetch_add(&g_invalidations[t_cpu], 1u, __ATOMIC_ACQ_REL);
}

void arch_tlb_shootdown_signal(uint32_t cpu) {
    __atomic_fetch_add(&g_signalled[cpu], 1u, __ATOMIC_ACQ_REL);
    __atomic_store_n(&g_signal_pending[cpu], 1u, __ATOMIC_RELEASE);
}

uint32_t arch_tlb_shootdown_self(void) {
    return t_cpu;
}

static void pause_us(long us) {
    struct timespec ts = {0, us * 1000L};
    nanosleep(&ts, 0);
}

/* The NMI of CPU `arg`: services a signal as soon as it is raised. */
static void* signal_thread(void* arg) {
    t_cpu = (uint32_t)(uintptr_t)arg;
    while (!__atomic_load_n(&g_stop, __ATOMIC_ACQUIRE)) {
        if (__atomic_exchange_n(&g_signal_pending[t_cpu], 0u, __ATOMIC_ACQ_REL) &&
            !__atomic_load_n(&g_deaf[t_cpu], __ATOMIC_ACQUIRE)) {
            (void)tlb_shootdown_service(t_cpu);
        }
    }
    return 0;
}

static pthread_t g_signal_threads[NCPU];

static void reset_counters(void) {
    memset(g_signalled, 0, sizeof(g_signalled));
    memset(g_signal_pending, 0, sizeof(g_signal_pending));
    memset(g_invalidations, 0, sizeof(g_invalidations));
    memset(g_last_va, 0, sizeof(g_last_va));
    memset(g_deaf, 0, sizeof(g_deaf));
    __atomic_store_n(&g_panicking, 0u, __ATOMIC_RELEASE);
}

/* CPUs 0..NCPU-1 are online with a live signal thread; CPU NCPU never comes
 * online. The online set is never undone, so it is set up once. */
static void start_cpus(void) {
    reset_counters();
    __atomic_store_n(&g_stop, 0u, __ATOMIC_RELEASE);
    if (!g_online_set) {
        for (uint32_t cpu = 0; cpu < NCPU; ++cpu) {
            tlb_shootdown_cpu_online(cpu);
        }
        g_online_set = 1;
    }
    for (uint32_t cpu = 0; cpu < NCPU; ++cpu) {
        pthread_create(&g_signal_threads[cpu], 0, signal_thread, (void*)(uintptr_t)cpu);
    }
}

static void stop_cpus(void) {
    __atomic_store_n(&g_stop, 1u, __ATOMIC_RELEASE);
    for (uint32_t cpu = 0; cpu < NCPU; ++cpu) {
        pthread_join(g_signal_threads[cpu], 0);
    }
}

/* Every other online CPU has invalidated the range by the time the call
 * returns, and the sender invalidated it too. */
static int test_every_online_cpu_has_invalidated_on_return(void) {
    int rc = 0;
    start_cpus();
    t_cpu = 0;
    tlb_shootdown_range(0xFFFF800000123000ull, 0x2000ull);
    for (uint32_t cpu = 0; cpu < NCPU; ++cpu) {
        if (__atomic_load_n(&g_invalidations[cpu], __ATOMIC_ACQUIRE) != 1u ||
            g_last_va[cpu] != 0xFFFF800000123000ull) {
            rc = __LINE__;
        }
    }
    stop_cpus();
    return rc;
}

/* Only the other online CPUs are signalled: never the sender, never a CPU that
 * has not come online. */
static int test_only_other_online_cpus_are_signalled(void) {
    int rc = 0;
    start_cpus();
    t_cpu = 2;
    tlb_shootdown_range(0x1000ull, 0x1000ull);
    if (g_signalled[2] != 0u || g_signalled[NCPU] != 0u || g_invalidations[NCPU] != 0u) {
        rc = __LINE__;
    }
    for (uint32_t cpu = 0; cpu < NCPU; ++cpu) {
        if (cpu != 2u && g_signalled[cpu] != 1u) {
            rc = __LINE__;
        }
    }
    stop_cpus();
    return rc;
}

/* A zero-length range is not a request. */
static int test_an_empty_range_does_nothing(void) {
    int rc = 0;
    start_cpus();
    t_cpu = 0;
    tlb_shootdown_range(0x1000ull, 0u);
    for (uint32_t cpu = 0; cpu < NCPU; ++cpu) {
        if (g_signalled[cpu] != 0u || g_invalidations[cpu] != 0u) {
            rc = __LINE__;
        }
    }
    stop_cpus();
    return rc;
}

#define ROUNDS 200u

static void* sender_thread(void* arg) {
    t_cpu = (uint32_t)(uintptr_t)arg;
    for (uint32_t i = 0; i < ROUNDS; ++i) {
        tlb_shootdown_range(0x100000ull * (t_cpu + 1u) + 0x1000ull * i, 0x1000ull);
    }
    return 0;
}

/* Every CPU sends at once. Each request is serviced by every other CPU
 * exactly once, and no sender waits forever on a CPU that is itself waiting to
 * send. */
static int test_concurrent_senders_all_complete(void) {
    pthread_t senders[NCPU];
    start_cpus();
    for (uint32_t cpu = 0; cpu < NCPU; ++cpu) {
        pthread_create(&senders[cpu], 0, sender_thread, (void*)(uintptr_t)cpu);
    }
    for (uint32_t cpu = 0; cpu < NCPU; ++cpu) {
        pthread_join(senders[cpu], 0);
    }
    stop_cpus();
    /* Each CPU invalidates its own ROUNDS requests locally and services the
     * other CPUs' ROUNDS each. */
    for (uint32_t cpu = 0; cpu < NCPU; ++cpu) {
        if (g_invalidations[cpu] != ROUNDS * NCPU) {
            return __LINE__;
        }
    }
    return 0;
}

static void* panic_later(void* arg) {
    (void)arg;
    pause_us(20000);
    __atomic_store_n(&g_panicking, 1u, __ATOMIC_RELEASE);
    return 0;
}

/* A CPU that never answers -- one a panic has stopped -- does not hold the
 * sender once the panic is in progress, and the request lock is free after. */
static int test_a_panic_releases_a_waiting_sender(void) {
    pthread_t panicker;
    int rc = 0;
    start_cpus();
    __atomic_store_n(&g_deaf[1], 1u, __ATOMIC_RELEASE);
    pthread_create(&panicker, 0, panic_later, 0);
    t_cpu = 0;
    tlb_shootdown_range(0x5000ull, 0x1000ull);
    pthread_join(panicker, 0);
    if (g_invalidations[1] != 0u) {
        rc = __LINE__;
    }
    /* Lock released: a second request returns (locally only, mid-panic). */
    tlb_shootdown_range(0x6000ull, 0x1000ull);
    if (g_last_va[0] != 0x6000ull) {
        rc = __LINE__;
    }
    stop_cpus();
    /* CPU 1's mark is left set by the abandoned request; clear it so a later
     * case does not see a stale acknowledgement owed. */
    t_cpu = 1;
    (void)tlb_shootdown_service(1);
    return rc;
}

int main(void) {
    static const wasmos_test_case_t cases[] = {
        WASMOS_TEST_CASE(test_every_online_cpu_has_invalidated_on_return),
        WASMOS_TEST_CASE(test_only_other_online_cpus_are_signalled),
        WASMOS_TEST_CASE(test_an_empty_range_does_nothing),
        WASMOS_TEST_CASE(test_concurrent_senders_all_complete),
        WASMOS_TEST_CASE(test_a_panic_releases_a_waiting_sender),
    };
    if (wasmos_test_run_all(cases, (int)(sizeof(cases) / sizeof(cases[0]))) != 0) {
        return 1;
    }
    printf("test_tlb_shootdown: ok\n");
    return 0;
}
