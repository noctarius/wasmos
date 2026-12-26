/* cpu_features.h - the optional ISA features every CPU of the system
 * implements, the set WARP may generate code for (docs/architecture/
 * 06-memory-management.md, "WASM Atomics"). Bits are WASMOS_APP_CPU_*
 * (wasmos_wap_format.h), the namespace AOT records name their required
 * features in, for this kernel's ARCH_ELF_MACHINE.
 *
 * The set is one 32-bit word. Every CPU joins it as it comes up, which keeps
 * only the features all of them have, so a big.LITTLE mix offers what its
 * weakest core executes. The first consumer freezes it (cpu_isa_features):
 * code may be generated for the set from then on, so a CPU that joins later
 * and lacks a feature of it must not run guest code, and the join refuses it.
 * The functions here are the arithmetic, free of any CPU access, so a host
 * test runs them. */
#ifndef WASMOS_CPU_FEATURES_H
#define WASMOS_CPU_FEATURES_H

#include <stdint.h>

#include "wasmos_wap_format.h"

/* Set in the state word once a consumer has read the set. */
#define CPU_FEATURES_FROZEN (1u << 31)
/* The state before any CPU joined: every feature, not frozen. */
#define CPU_FEATURES_INIT (~CPU_FEATURES_FROZEN)

/* The WASMOS_APP_CPU_* features an aarch64 CPU implements, from its
 * ID_AA64ISAR0_EL1: FEAT_LSE when the Atomic field, bits [23:20], is 0b0010
 * or above (Arm ARM D17.2.61; 0b0011 adds FEAT_LSE128, which implies it). */
static inline uint32_t cpu_features_from_aa64isar0(uint64_t isar0) {
    uint32_t features = 0u;
    if (((isar0 >> 20) & 0xFu) >= 2u) {
        features |= WASMOS_APP_CPU_AARCH64_LSE;
    }
    return features;
}

/* Joins a CPU implementing `mine` to the set in *state: the set keeps only
 * the features in both. Returns 0, or -1, leaving *state unchanged, when the
 * set is frozen and holds a feature the CPU lacks -- code generated for the
 * set may already exist, and this CPU cannot execute it. Lock-free, so any
 * number of CPUs join concurrently with each other and with a freeze. */
static inline int cpu_features_join(uint32_t* state, uint32_t mine) {
    uint32_t old = __atomic_load_n(state, __ATOMIC_ACQUIRE);
    for (;;) {
        if ((old & CPU_FEATURES_FROZEN) != 0u && (old & ~CPU_FEATURES_FROZEN & ~mine) != 0u) {
            return -1;
        }
        uint32_t next = old & (mine | CPU_FEATURES_FROZEN);
        if (__atomic_compare_exchange_n(
                state, &old, next, 0, __ATOMIC_ACQ_REL, __ATOMIC_ACQUIRE)) {
            return 0;
        }
    }
}

/* Freezes the set in *state and returns its features. *first, when non-NULL,
 * says whether this call froze it (every later call returns the same set,
 * since a join can no longer narrow it). */
static inline uint32_t cpu_features_freeze(uint32_t* state, int* first) {
    uint32_t old = __atomic_fetch_or(state, CPU_FEATURES_FROZEN, __ATOMIC_ACQ_REL);
    if (first) {
        *first = (old & CPU_FEATURES_FROZEN) == 0u;
    }
    return old & ~CPU_FEATURES_FROZEN;
}

#endif
