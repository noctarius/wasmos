/* fp_preempt - floating-point state across preemption.
 *
 * Runs a tight f64 loop with eight accumulators, which a JIT or AOT compiler
 * keeps in floating-point registers (xmm on x86_64, d/v registers on aarch64)
 * for the whole loop, and checks every accumulator against its closed form
 * after each round. Every partial sum is an integer below 2^53, so the result
 * is exact and any difference means a register's value changed under the
 * loop. Several instances with different tags run at once on one CPU, so the
 * timer preempts each of them mid-loop and the others run in between.
 *
 * Usage: fp_preempt <tag 1..1000> [rounds]. Prints one line:
 *
 *   "fp-preempt <tag>: ok <rounds>"                       every round exact;
 *   "fp-preempt <tag>: FAILED round <r> acc <k> got <v>"  the first mismatch;
 *   "fp-preempt: usage"                                   bad arguments. */
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>

#define FP_ITERS 32768u
#define FP_ACCS 8u
#define FP_DEFAULT_ROUNDS 400u

/* sum over i in [0, FP_ITERS) of (i * (k + 1) + base + k). */
static double expected_sum(uint32_t k, double base) {
    double n = (double)FP_ITERS;
    return (double)(k + 1u) * (n * (n - 1.0) / 2.0) + (base + (double)k) * n;
}

/* One round: returns the index of the first wrong accumulator, or FP_ACCS
 * when all are exact; *got receives the wrong value. */
static uint32_t run_round(double base, double* got) {
    double a0 = 0.0, a1 = 0.0, a2 = 0.0, a3 = 0.0;
    double a4 = 0.0, a5 = 0.0, a6 = 0.0, a7 = 0.0;
    double x = 0.0;
    for (uint32_t i = 0; i < FP_ITERS; ++i) {
        a0 += x + base;
        a1 += x * 2.0 + (base + 1.0);
        a2 += x * 3.0 + (base + 2.0);
        a3 += x * 4.0 + (base + 3.0);
        a4 += x * 5.0 + (base + 4.0);
        a5 += x * 6.0 + (base + 5.0);
        a6 += x * 7.0 + (base + 6.0);
        a7 += x * 8.0 + (base + 7.0);
        x += 1.0;
    }
    double acc[FP_ACCS] = {a0, a1, a2, a3, a4, a5, a6, a7};
    for (uint32_t k = 0; k < FP_ACCS; ++k) {
        if (acc[k] != expected_sum(k, base)) {
            *got = acc[k];
            return k;
        }
    }
    return FP_ACCS;
}

int main(int argc, char** argv) {
    if (argc < 2) {
        puts("fp-preempt: usage");
        return 2;
    }
    long tag = strtol(argv[1], 0, 10);
    long rounds = argc > 2 ? strtol(argv[2], 0, 10) : (long)FP_DEFAULT_ROUNDS;
    if (tag < 1 || tag > 1000 || rounds < 1) {
        puts("fp-preempt: usage");
        return 2;
    }
    /* A per-instance base keeps the instances' register contents apart, so a
     * value carried over from another instance is always wrong here. */
    double base = (double)tag * 1000.0;
    for (long r = 0; r < rounds; ++r) {
        double got = 0.0;
        uint32_t k = run_round(base, &got);
        if (k != FP_ACCS) {
            printf("fp-preempt %ld: FAILED round %ld acc %u got %lld\n",
                   tag,
                   r,
                   (unsigned)k,
                   (long long)got);
            return 1;
        }
    }
    printf("fp-preempt %ld: ok %ld\n", tag, rounds);
    return 0;
}
