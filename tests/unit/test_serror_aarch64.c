/* test_serror_aarch64.c - aarch64_serror_classify
 * (src/kernel/arch/aarch64/serror_aarch64.c): which SErrors the kernel survives.
 *
 * Syndromes are built from the ESR_EL1 ISS encoding for an SError interrupt
 * (ARM ARM D17.2.37): IDS [24], AET [12:10], DFSC [5:0]. Pure logic, so the
 * suite runs on any host. */

#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>

#include "arch/aarch64/serror_aarch64.h"
#include "test_shuffle.h"

#define CHECK(cond, msg)                                                                           \
    do {                                                                                           \
        if (!(cond)) {                                                                             \
            fprintf(stderr, "FAIL %s:%d: %s\n", __FILE__, __LINE__, msg);                          \
            abort();                                                                               \
        }                                                                                          \
    } while (0)

#define IDS (1ull << 24)
#define DFSC_UNCATEGORIZED 0x00ull
#define DFSC_ASYNC 0x11ull
#define AET_UC 0ull
#define AET_UEU 1ull
#define AET_UEO 2ull
#define AET_UER 3ull
#define AET_CE 6ull

static uint64_t serror(uint64_t aet, uint64_t dfsc) {
    return ((uint64_t)AARCH64_ESR_EC_SERROR << 26) | (1ull << 25) | (aet << 10) | dfsc;
}

/* Regression: 2026-12-04-serror-ce-panics -- every SError panicked the kernel,
 * including a corrected error, which the RAS syndrome reports precisely so the
 * PE can carry on: no data was lost. On RAS hardware a single corrected ECC
 * event took the machine down. */
static void test_a_corrected_error_continues(void) {
    CHECK(aarch64_serror_classify(serror(AET_CE, DFSC_ASYNC), 1) == AARCH64_SERROR_CONTINUE,
          "a corrected error (CE) continues");
}

static void test_uncorrected_errors_are_fatal(void) {
    /* Survivable only with memory-failure handling that contains the poisoned
     * location when it is consumed, which this kernel does not have. */
    CHECK(aarch64_serror_classify(serror(AET_UEO, DFSC_ASYNC), 1) == AARCH64_SERROR_FATAL,
          "an uncorrected error not yet consumed (UEO) is fatal");
    CHECK(aarch64_serror_classify(serror(AET_UC, DFSC_ASYNC), 1) == AARCH64_SERROR_FATAL,
          "an uncontainable error (UC) is fatal");
    CHECK(aarch64_serror_classify(serror(AET_UEU, DFSC_ASYNC), 1) == AARCH64_SERROR_FATAL,
          "an unrecoverable error (UEU) is fatal");
    /* Recoverable only by whoever consumed the data, and an SError does not say
     * who that was. */
    CHECK(aarch64_serror_classify(serror(AET_UER, DFSC_ASYNC), 1) == AARCH64_SERROR_FATAL,
          "a recoverable error (UER) with no owner to recover it is fatal");
    CHECK(aarch64_serror_classify(serror(4ull, DFSC_ASYNC), 1) == AARCH64_SERROR_FATAL,
          "a reserved AET value is fatal");
}

/* AET is defined only for DFSC = asynchronous SError with an architected
 * syndrome; anything else says nothing about containment. */
static void test_syndromes_without_an_architected_aet_are_fatal(void) {
    CHECK(aarch64_serror_classify(serror(AET_CE, DFSC_ASYNC) | IDS, 1) == AARCH64_SERROR_FATAL,
          "an IMPLEMENTATION DEFINED syndrome (IDS=1) is fatal even if its bits read as CE");
    CHECK(aarch64_serror_classify(serror(AET_CE, DFSC_UNCATEGORIZED), 1) == AARCH64_SERROR_FATAL,
          "an uncategorized error (DFSC=0) is fatal");
    CHECK(aarch64_serror_classify(0, 1) == AARCH64_SERROR_FATAL,
          "an all-zero syndrome, as an SError from a non-RAS PE reports, is fatal");
    CHECK(aarch64_serror_classify(((uint64_t)0x24u << 26) | (AET_CE << 10) | DFSC_ASYNC, 1) ==
              AARCH64_SERROR_FATAL,
          "a syndrome of another exception class is never taken for an SError");
}

/* Regression: 2026-12-04-serror-no-ras -- without FEAT_RAS an SError syndrome
 * is not the architected RAS encoding, so bits that happen to read as CE say
 * nothing about whether the error was corrected; resuming on them would carry
 * on after an uncorrected error. (Copilot review, #118.) */
static void test_without_ras_every_serror_is_fatal(void) {
    CHECK(aarch64_serror_classify(serror(AET_CE, DFSC_ASYNC), 0) == AARCH64_SERROR_FATAL,
          "CE-shaped bits on a PE without RAS are fatal");
}

int main(void) {
    static const wasmos_test_void_case_t cases[] = {
        WASMOS_TEST_CASE(test_a_corrected_error_continues),
        WASMOS_TEST_CASE(test_uncorrected_errors_are_fatal),
        WASMOS_TEST_CASE(test_syndromes_without_an_architected_aet_are_fatal),
        WASMOS_TEST_CASE(test_without_ras_every_serror_is_fatal),
    };
    (void)wasmos_test_run_all_void(cases, (int)(sizeof(cases) / sizeof(cases[0])));
    printf("test_serror_aarch64: ok\n");
    return 0;
}
