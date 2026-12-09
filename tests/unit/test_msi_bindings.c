/* test_msi_bindings.c - pci-bus's record of the functions whose interrupts it
 * programmed (src/services/pci_bus/msi_bindings.c): one record per function,
 * found by bus/device/function, kept until released, and as many as there are
 * functions to drive.
 *
 * Regression: #456 -- the table held eight records, and the default aarch64
 * boot binds eight functions, so the ninth MSI-capable device (a virtio-snd
 * card) was refused and fell back to INTx. */

#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>

#include "msi_bindings.h"
#include "test_shuffle.h"

#define CHECK(cond, msg)                                                                           \
    do {                                                                                           \
        if (!(cond)) {                                                                             \
            fprintf(stderr, "FAIL %s:%d: %s\n", __FILE__, __LINE__, msg);                          \
            abort();                                                                               \
        }                                                                                          \
    } while (0)

/* Far more functions than any fixed table would have been sized for: a PCI
 * segment can hold 256 buses of 32 devices of 8 functions. */
#define FUNCTIONS 300u

static uint16_t bdf_of(uint32_t i) {
    return (uint16_t)(((i / 8u) << 3) | (i % 8u));
}

/* Each case works on its own range of functions, so the cases hold no order
 * between them. */
#define SECOND (FUNCTIONS + 8u)

static void test_every_function_gets_a_record(void) {
    for (uint32_t i = 0; i < FUNCTIONS; ++i) {
        msi_binding_t* b = msi_binding_claim(bdf_of(i), 2, 0x40, (int32_t)(100 + i));
        CHECK(b != NULL, "a function's record is refused while memory lasts");
        b->bound_mask = 1u;
    }
    for (uint32_t i = 0; i < FUNCTIONS; ++i) {
        msi_binding_t* b = msi_binding_find(bdf_of(i));
        CHECK(b != NULL, "every claimed record is found");
        CHECK(b->bdf == bdf_of(i) && b->owner_endpoint == (int32_t)(100 + i),
              "and is that function's, with its owner");
        CHECK(b->kind == 2 && b->cap_offset == 0x40 && b->bound_mask == 1u,
              "and keeps what was recorded in it, across later claims");
    }
}

static void test_a_released_record_is_gone_and_reusable(void) {
    const uint32_t n = 16u;
    for (uint32_t i = SECOND; i < SECOND + n; ++i) {
        msi_binding_t* b = msi_binding_claim(bdf_of(i), 2, 0x40, (int32_t)(100 + i));
        CHECK(b != NULL, "a function's record is refused while memory lasts");
        b->bound_mask = 1u;
    }
    for (uint32_t i = SECOND; i < SECOND + n; i += 2) {
        msi_binding_release(msi_binding_find(bdf_of(i)));
    }
    for (uint32_t i = SECOND; i < SECOND + n; ++i) {
        msi_binding_t* b = msi_binding_find(bdf_of(i));
        CHECK(((i - SECOND) % 2u == 0u) == (b == NULL), "only the released records are gone");
    }
    msi_binding_t* again = msi_binding_claim(bdf_of(SECOND), 1, 0x50, 7);
    CHECK(again != NULL && msi_binding_find(bdf_of(SECOND)) == again,
          "a released function is claimed anew");
    CHECK(again->bound_mask == 0u && again->owner_endpoint == 7, "with a fresh record");
    for (uint32_t i = SECOND + 1u; i < SECOND + n; i += 2) {
        CHECK(msi_binding_find(bdf_of(i))->owner_endpoint == (int32_t)(100 + i),
              "the records still held are untouched");
    }
}

int main(void) {
    static const wasmos_test_void_case_t cases[] = {
        WASMOS_TEST_CASE(test_every_function_gets_a_record),
        WASMOS_TEST_CASE(test_a_released_record_is_gone_and_reusable),
    };
    (void)wasmos_test_run_all_void(cases, (int)(sizeof(cases) / sizeof(cases[0])));
    printf("test_msi_bindings: ok\n");
    return 0;
}
