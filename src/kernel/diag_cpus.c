/* diag_cpus.c - the per-CPU half of a diagnosis dump. See diag_cpus.h for the
 * protocol. */
#include "diag_cpus.h"

#include "arch/arch_cpu.h"

/* 1 while a round is open (diag_cpus_begin .. diag_cpus_end). */
static uint32_t g_open;
/* The last round number handed out; written only by the receiver holding
 * g_open. */
static uint32_t g_round;
/* The round each CPU is asked, 0 for none. Written by the receiver (release,
 * at begin; cleared at end), read by the CPU itself. */
static uint32_t g_asked[WASMOS_MAX_CPUS];
/* The round each CPU last answered. Written only by that CPU, with a release
 * store after its slot, so a reader that sees the round sees the slot. */
static uint32_t g_answered[WASMOS_MAX_CPUS];
static diag_cpu_state_t g_slot[WASMOS_MAX_CPUS];
/* Diagnosis NMIs sent to each CPU (sender, before the NMI) and the count that
 * CPU has taken (written only by that CPU, in its NMI handler). */
static uint32_t g_signals_sent[WASMOS_MAX_CPUS];
static uint32_t g_signals_taken[WASMOS_MAX_CPUS];

uint32_t diag_cpus_begin(uint32_t targets) {
    if (__atomic_exchange_n(&g_open, 1u, __ATOMIC_ACQ_REL) != 0u) {
        return 0;
    }
    if (++g_round == 0u) {
        g_round = 1u;
    }
    for (uint32_t cpu = 0; cpu < WASMOS_MAX_CPUS; ++cpu) {
        if ((targets >> cpu) & 1u) {
            __atomic_store_n(&g_asked[cpu], g_round, __ATOMIC_RELEASE);
        }
    }
    return g_round;
}

void diag_cpus_end(void) {
    for (uint32_t cpu = 0; cpu < WASMOS_MAX_CPUS; ++cpu) {
        __atomic_store_n(&g_asked[cpu], 0u, __ATOMIC_RELEASE);
    }
    __atomic_store_n(&g_open, 0u, __ATOMIC_RELEASE);
}

int diag_cpus_round_open(void) {
    return __atomic_load_n(&g_open, __ATOMIC_ACQUIRE) != 0u;
}

int diag_cpus_owed(uint32_t self) {
    if (self >= WASMOS_MAX_CPUS) {
        return 0;
    }
    uint32_t asked = __atomic_load_n(&g_asked[self], __ATOMIC_ACQUIRE);
    return asked != 0u && __atomic_load_n(&g_answered[self], __ATOMIC_RELAXED) != asked;
}

int diag_cpus_answer(uint32_t self, const diag_cpu_state_t* state) {
    if (self >= WASMOS_MAX_CPUS || !state) {
        return 0;
    }
    uint32_t asked = __atomic_load_n(&g_asked[self], __ATOMIC_ACQUIRE);
    if (asked == 0u || __atomic_load_n(&g_answered[self], __ATOMIC_RELAXED) == asked) {
        return 0;
    }
    g_slot[self] = *state;
    if (g_slot[self].frames > DIAG_CPU_FRAMES) {
        g_slot[self].frames = DIAG_CPU_FRAMES;
    }
    __atomic_store_n(&g_answered[self], asked, __ATOMIC_RELEASE);
    return 1;
}

uint32_t diag_cpus_wait(uint32_t round, uint32_t targets, uint64_t spins) {
    uint32_t missing = targets;
    for (uint64_t spin = 0;; ++spin) {
        missing = 0;
        for (uint32_t cpu = 0; cpu < WASMOS_MAX_CPUS; ++cpu) {
            if (((targets >> cpu) & 1u) &&
                __atomic_load_n(&g_answered[cpu], __ATOMIC_ACQUIRE) != round) {
                missing |= 1u << cpu;
            }
        }
        if (missing == 0u || spin >= spins) {
            return missing;
        }
        arch_cpu_relax();
    }
}

uint32_t diag_cpus_answered_round(uint32_t cpu) {
    return cpu < WASMOS_MAX_CPUS ? __atomic_load_n(&g_answered[cpu], __ATOMIC_ACQUIRE) : 0u;
}

const diag_cpu_state_t* diag_cpus_answer_of(uint32_t cpu, uint32_t round) {
    if (cpu >= WASMOS_MAX_CPUS || round == 0u ||
        __atomic_load_n(&g_answered[cpu], __ATOMIC_ACQUIRE) != round) {
        return 0;
    }
    return &g_slot[cpu];
}

void diag_cpus_signal_sent(uint32_t cpu) {
    if (cpu < WASMOS_MAX_CPUS) {
        __atomic_fetch_add(&g_signals_sent[cpu], 1u, __ATOMIC_RELEASE);
    }
}

int diag_cpus_signal_take(uint32_t self, int shootdown_signal) {
    if (self >= WASMOS_MAX_CPUS || shootdown_signal) {
        return 0;
    }
    if (g_signals_taken[self] == __atomic_load_n(&g_signals_sent[self], __ATOMIC_ACQUIRE)) {
        return 0;
    }
    ++g_signals_taken[self];
    return 1;
}
