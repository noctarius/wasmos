/* Host unit test for the system ISA feature set (src/kernel/include/
 * cpu_features.h): decoding FEAT_LSE from ID_AA64ISAR0_EL1, the intersection
 * every CPU joins as it comes up, and the freeze the first consumer applies,
 * after which a CPU lacking a frozen feature is refused. Each case returns 0
 * to pass or __LINE__ to fail (test_shuffle.h). */

#include "cpu_features.h"

#include <pthread.h>
#include <stdint.h>

#include "test_shuffle.h"

/* ID_AA64ISAR0_EL1 with the Atomic field (bits [23:20]) set to `atomic` and
 * every other field at its maximum, so a decoder reading the wrong bits
 * shows. */
static uint64_t isar0_with_atomic(uint32_t atomic) {
    return (~(0xFull << 20)) | ((uint64_t)atomic << 20);
}

/* Atomic = 0 (no LSE) and 1 (reserved) are not LSE; 2 (FEAT_LSE) and 3
 * (FEAT_LSE128, which includes it) are. */
static int test_lse_is_atomic_field_two_or_above(void) {
    if (cpu_features_from_aa64isar0(isar0_with_atomic(0u)) != 0u ||
        cpu_features_from_aa64isar0(isar0_with_atomic(1u)) != 0u) {
        return __LINE__;
    }
    if (cpu_features_from_aa64isar0(isar0_with_atomic(2u)) != WASMOS_APP_CPU_AARCH64_LSE ||
        cpu_features_from_aa64isar0(isar0_with_atomic(3u)) != WASMOS_APP_CPU_AARCH64_LSE) {
        return __LINE__;
    }
    if (cpu_features_from_aa64isar0(0x0000000000200000ull) != WASMOS_APP_CPU_AARCH64_LSE ||
        cpu_features_from_aa64isar0(0xFFFFFFFFFF0FFFFFull) != 0u) {
        return __LINE__;
    }
    return 0;
}

/* The set is what every joined CPU has: one CPU without LSE among CPUs with
 * it removes LSE, whatever the join order (a big.LITTLE system whose little
 * cores lack it). */
static int test_set_is_the_intersection(void) {
    const uint32_t lse = WASMOS_APP_CPU_AARCH64_LSE;
    uint32_t state = CPU_FEATURES_INIT;
    if (cpu_features_join(&state, lse) != 0 || cpu_features_join(&state, lse) != 0) {
        return __LINE__;
    }
    if (cpu_features_freeze(&state, 0) != lse) {
        return __LINE__;
    }
    const uint32_t orders[3][3] = {{0u, lse, lse}, {lse, 0u, lse}, {lse, lse, 0u}};
    for (uint32_t o = 0; o < 3u; ++o) {
        state = CPU_FEATURES_INIT;
        for (uint32_t c = 0; c < 3u; ++c) {
            if (cpu_features_join(&state, orders[o][c]) != 0) {
                return __LINE__;
            }
        }
        if (cpu_features_freeze(&state, 0) != 0u) {
            return __LINE__;
        }
    }
    return 0;
}

/* The first freeze reports itself and every freeze returns the same set; a
 * CPU that joins after it with every frozen feature is accepted and changes
 * nothing, one that lacks a frozen feature is refused and changes nothing. */
static int test_join_after_freeze(void) {
    const uint32_t lse = WASMOS_APP_CPU_AARCH64_LSE;
    uint32_t state = CPU_FEATURES_INIT;
    int first = 0;
    if (cpu_features_join(&state, lse | 0x40u) != 0) {
        return __LINE__;
    }
    if (cpu_features_freeze(&state, &first) != (lse | 0x40u) || !first) {
        return __LINE__;
    }
    if (cpu_features_freeze(&state, &first) != (lse | 0x40u) || first) {
        return __LINE__;
    }
    if (cpu_features_join(&state, lse | 0x40u | 0x2u) != 0 ||
        cpu_features_freeze(&state, 0) != (lse | 0x40u)) {
        return __LINE__;
    }
    uint32_t before = state;
    if (cpu_features_join(&state, 0x40u) != -1 || state != before) {
        return __LINE__;
    }
    /* A frozen empty set accepts every CPU. */
    state = CPU_FEATURES_INIT;
    if (cpu_features_join(&state, 0u) != 0 || cpu_features_freeze(&state, 0) != 0u ||
        cpu_features_join(&state, 0u) != 0) {
        return __LINE__;
    }
    return 0;
}

/* CPUs joining concurrently with a freeze: either a CPU without LSE joined
 * before the freeze and the frozen set lacks LSE, or it joined after and was
 * refused. Never is LSE frozen in while a CPU without it was accepted. */
static uint32_t g_race_state;
static int g_race_join_rc;

static void* race_join(void* arg) {
    (void)arg;
    g_race_join_rc = cpu_features_join(&g_race_state, 0u);
    return 0;
}

static int test_join_racing_the_freeze(void) {
    for (uint32_t round = 0; round < 2000u; ++round) {
        g_race_state = CPU_FEATURES_INIT;
        if (cpu_features_join(&g_race_state, WASMOS_APP_CPU_AARCH64_LSE) != 0) {
            return __LINE__;
        }
        pthread_t t;
        if (pthread_create(&t, 0, race_join, 0) != 0) {
            return __LINE__;
        }
        uint32_t frozen = cpu_features_freeze(&g_race_state, 0);
        pthread_join(t, 0);
        int accepted = g_race_join_rc == 0;
        if (accepted && frozen != 0u) {
            return __LINE__;
        }
        if (!accepted && frozen != WASMOS_APP_CPU_AARCH64_LSE) {
            return __LINE__;
        }
    }
    return 0;
}

int main(void) {
    static const wasmos_test_case_t cases[] = {
        WASMOS_TEST_CASE(test_lse_is_atomic_field_two_or_above),
        WASMOS_TEST_CASE(test_set_is_the_intersection),
        WASMOS_TEST_CASE(test_join_after_freeze),
        WASMOS_TEST_CASE(test_join_racing_the_freeze),
    };
    return wasmos_test_run_all(cases, (int)(sizeof(cases) / sizeof(cases[0])));
}
