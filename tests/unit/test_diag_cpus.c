/* Host unit test for the per-CPU half of a diagnosis dump (src/kernel/diag_cpus.c)
 * and the diagnosis doorbell's option parser (src/kernel/diag_doorbell.c).
 *
 * The protocol cases run the receiver on the test thread and each asked CPU on a
 * pthread of its own, which answers from a loop standing in for its signal
 * handler, as a CPU answers from its FIQ or NMI whatever it was doing. A CPU
 * that never answers is a thread that is never started.
 *
 * Each case returns 0 to pass or __LINE__ to fail (test_shuffle.h). A case that
 * opens a round starts with round_reset(), so its outcome does not depend on
 * whether the case before it reached diag_cpus_end. */
#include "diag_cpus.h"
#include "diag_doorbell.h"

#include <pthread.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>

#include "test_shuffle.h"

/* Answers the open round as CPU `cpu`, once it is asked, with a state whose pc
 * names the CPU. */
static void* answer_when_asked(void* arg) {
    uint32_t cpu = (uint32_t)(uintptr_t)arg;
    diag_cpu_state_t st;
    memset(&st, 0, sizeof(st));
    st.pc = 0x1000u + cpu;
    st.tid = 100u + cpu;
    st.frames = 2;
    st.ret[0] = 0xA0u + cpu;
    st.ret[1] = 0xB0u + cpu;
    for (uint64_t spin = 0; spin < 2000000000ULL; ++spin) {
        if (diag_cpus_owed(cpu)) {
            (void)diag_cpus_answer(cpu, &st);
            return 0;
        }
    }
    return 0;
}

/* Close whatever round is open: the state every round-opening case starts from. */
static void round_reset(void) {
    diag_cpus_end();
}

static int self_answer(uint32_t self) {
    diag_cpu_state_t st;
    memset(&st, 0, sizeof(st));
    st.pc = 0x1000u + self;
    return diag_cpus_answer(self, &st);
}

/* Every asked CPU answers; the receiver's wait returns with nothing missing and
 * each slot holds what its CPU recorded. */
static int test_every_asked_cpu_answers(void) {
    round_reset();
    pthread_t threads[3];
    uint32_t targets = 0xFu; /* the receiver is CPU 0 */
    uint32_t round = diag_cpus_begin(targets);
    if (round == 0u) {
        return __LINE__;
    }
    if (self_answer(0u) != 1) {
        return __LINE__;
    }
    for (uint32_t cpu = 1; cpu < 4u; ++cpu) {
        pthread_create(&threads[cpu - 1u], 0, answer_when_asked, (void*)(uintptr_t)cpu);
    }
    uint32_t missing = diag_cpus_wait(round, targets, 4000000000ULL);
    for (uint32_t i = 0; i < 3u; ++i) {
        pthread_join(threads[i], 0);
    }
    if (missing != 0u) {
        return __LINE__;
    }
    for (uint32_t cpu = 0; cpu < 4u; ++cpu) {
        const diag_cpu_state_t* st = diag_cpus_answer_of(cpu, round);
        if (!st || st->pc != 0x1000u + cpu) {
            return __LINE__;
        }
        if (cpu != 0u && (st->tid != 100u + cpu || st->frames != 2u || st->ret[1] != 0xB0u + cpu)) {
            return __LINE__;
        }
    }
    diag_cpus_end();
    return 0;
}

/* A CPU that never answers is waited for only as long as the bound, and is
 * the one reported missing; the others are still read. */
static int test_a_silent_cpu_is_reported_after_the_bound(void) {
    round_reset();
    pthread_t thread;
    uint32_t targets = (1u << 0) | (1u << 1) | (1u << 2);
    uint32_t round = diag_cpus_begin(targets);
    if (round == 0u || self_answer(0u) != 1) {
        return __LINE__;
    }
    pthread_create(&thread, 0, answer_when_asked, (void*)(uintptr_t)1u);
    pthread_join(thread, 0);
    uint32_t missing = diag_cpus_wait(round, targets, 1000u);
    if (missing != (1u << 2)) {
        return __LINE__;
    }
    if (!diag_cpus_answer_of(1u, round) || diag_cpus_answer_of(2u, round)) {
        return __LINE__;
    }
    diag_cpus_end();
    return 0;
}

/* One round at a time, and a CPU answers a round once; after the round closes
 * nothing is owed and a late answer leaves the slot alone. */
static int test_rounds_are_exclusive_and_answered_once(void) {
    round_reset();
    uint32_t round = diag_cpus_begin(0x3u);
    if (round == 0u) {
        return __LINE__;
    }
    if (diag_cpus_begin(0x3u) != 0u) {
        return __LINE__; /* a second receiver is refused */
    }
    if (!diag_cpus_round_open()) {
        return __LINE__;
    }
    if (!diag_cpus_owed(1u) || diag_cpus_owed(2u)) {
        return __LINE__; /* only the asked CPUs owe */
    }
    if (self_answer(1u) != 1 || self_answer(1u) != 0 || diag_cpus_owed(1u)) {
        return __LINE__;
    }
    if (diag_cpus_answered_round(1u) != round) {
        return __LINE__;
    }
    diag_cpus_end();
    if (diag_cpus_round_open() || diag_cpus_owed(0u) || self_answer(0u) != 0) {
        return __LINE__; /* the closed round asks nothing */
    }
    uint32_t next = diag_cpus_begin(0x1u);
    if (next == 0u || next == round) {
        return __LINE__;
    }
    if (diag_cpus_answer_of(1u, next)) {
        return __LINE__; /* the old answer is not the new round's */
    }
    diag_cpus_end();
    return 0;
}

/* A frame count past the slot's capacity is clamped rather than trusted. */
static int test_an_overlong_backtrace_is_clamped(void) {
    round_reset();
    uint32_t round = diag_cpus_begin(0x1u);
    diag_cpu_state_t st;
    memset(&st, 0, sizeof(st));
    st.frames = DIAG_CPU_FRAMES + 5u;
    if (round == 0u || diag_cpus_answer(0u, &st) != 1) {
        return __LINE__;
    }
    const diag_cpu_state_t* got = diag_cpus_answer_of(0u, round);
    diag_cpus_end();
    return got && got->frames == DIAG_CPU_FRAMES ? 0 : __LINE__;
}

/* x86_64 accounting: a diagnosis NMI counted sent is taken once, and an NMI
 * the shootdown took leaves it outstanding for the NMI that follows. With
 * nothing outstanding an NMI is not a diagnosis signal's (it is foreign). */
static int test_diagnosis_nmis_are_counted_apart_from_shootdowns(void) {
    const uint32_t cpu = 5u;
    if (diag_cpus_signal_take(cpu, 0) != 0) {
        return __LINE__; /* nothing sent: foreign */
    }
    diag_cpus_signal_sent(cpu);
    if (diag_cpus_signal_take(cpu, 1) != 0) {
        return __LINE__; /* the shootdown's NMI is not the diagnosis one */
    }
    if (diag_cpus_signal_take(cpu, 0) != 1) {
        return __LINE__; /* the diagnosis NMI arriving after it */
    }
    if (diag_cpus_signal_take(cpu, 0) != 0) {
        return __LINE__; /* taken once */
    }
    diag_cpus_signal_sent(cpu);
    diag_cpus_signal_sent(cpu);
    if (diag_cpus_signal_take(cpu, 0) != 1 || diag_cpus_signal_take(cpu, 0) != 1 ||
        diag_cpus_signal_take(cpu, 0) != 0) {
        return __LINE__;
    }
    return 0;
}

static int test_the_doorbell_option_parses_base_and_gsi(void) {
    uint64_t base = 0;
    uint32_t gsi = 0;
    if (diag_doorbell_parse("0x9040000,40", &base, &gsi) != 0 || base != 0x9040000u || gsi != 40u) {
        return __LINE__;
    }
    if (diag_doorbell_parse("9040000,40", &base, &gsi) != 0 || base != 0x9040000u) {
        return __LINE__;
    }
    if (diag_doorbell_parse("0X9040ABC,4000000000", &base, &gsi) != 0 || base != 0x9040ABCu ||
        gsi != 4000000000u) {
        return __LINE__;
    }
    static const char* const bad[] = {
        "",
        ",40",
        "0x9040000",
        "0x9040000,",
        "0x,40",
        "0x9040000,40,1",
        "0x9040000;40",
        "0x9040000, 40",
        "0x9040000,-1",
        "0x9040000,4294967296",
        "0x10000000000000000,1",
        "zz,40",
    };
    for (uint32_t i = 0; i < sizeof(bad) / sizeof(bad[0]); ++i) {
        base = 7u;
        gsi = 7u;
        if (diag_doorbell_parse(bad[i], &base, &gsi) != -1 || base != 7u || gsi != 7u) {
            return __LINE__;
        }
    }
    return diag_doorbell_parse(0, &base, &gsi) == -1 ? 0 : __LINE__;
}

int main(void) {
    static const wasmos_test_case_t cases[] = {
        WASMOS_TEST_CASE(test_every_asked_cpu_answers),
        WASMOS_TEST_CASE(test_a_silent_cpu_is_reported_after_the_bound),
        WASMOS_TEST_CASE(test_rounds_are_exclusive_and_answered_once),
        WASMOS_TEST_CASE(test_an_overlong_backtrace_is_clamped),
        WASMOS_TEST_CASE(test_diagnosis_nmis_are_counted_apart_from_shootdowns),
        WASMOS_TEST_CASE(test_the_doorbell_option_parses_base_and_gsi),
    };
    if (wasmos_test_run_all(cases, (int)(sizeof(cases) / sizeof(cases[0]))) != 0) {
        return 1;
    }
    printf("test_diag_cpus: ok\n");
    return 0;
}
