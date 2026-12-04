/* test_pci_intx.c - pci_intx_swizzle (src/kernel/include/pci_intx.h), the
 * PCI-to-PCI bridge rotation of a legacy interrupt pin, which aarch64 also
 * applies at QEMU virt's host bridge to reach the GIC SPI a pin raises
 * (src/kernel/arch/aarch64/pci_cfg_aarch64.c). */

#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>

#include "pci_intx.h"
#include "test_shuffle.h"

#define CHECK(cond, msg)                                                                           \
    do {                                                                                           \
        if (!(cond)) {                                                                             \
            fprintf(stderr, "FAIL %s:%d: %s\n", __FILE__, __LINE__, msg);                          \
            abort();                                                                               \
        }                                                                                          \
    } while (0)

/* PCI-to-PCI Bridge Architecture 1.2, table 9-1: device 0 passes pins through,
 * device 1 rotates them by one, and the pattern repeats every four devices. */
static void test_the_bridge_table(void) {
    CHECK(pci_intx_swizzle(1, 0) == 1 && pci_intx_swizzle(4, 0) == 4,
          "device 0 passes pins through");
    CHECK(pci_intx_swizzle(1, 1) == 2 && pci_intx_swizzle(2, 1) == 3, "device 1 rotates by one");
    CHECK(pci_intx_swizzle(3, 1) == 4 && pci_intx_swizzle(4, 1) == 1, "and wraps INTD to INTA");
    CHECK(pci_intx_swizzle(2, 3) == 1, "device 3 rotates INTB onto INTA");
    CHECK(pci_intx_swizzle(1, 4) == 1 && pci_intx_swizzle(1, 31) == 4,
          "the rotation repeats every four devices");
}

/* Every result is a pin: a value outside 1..4 would name no host-bridge input. */
static void test_the_result_is_always_a_pin(void) {
    for (uint8_t device = 0; device < 32; ++device) {
        for (uint8_t pin = 1; pin <= 4; ++pin) {
            uint8_t out = pci_intx_swizzle(pin, device);
            CHECK(out >= 1 && out <= 4, "INTA..INTD in, INTA..INTD out");
        }
    }
}

int main(void) {
    static const wasmos_test_void_case_t cases[] = {
        WASMOS_TEST_CASE(test_the_bridge_table),
        WASMOS_TEST_CASE(test_the_result_is_always_a_pin),
    };
    (void)wasmos_test_run_all_void(cases, (int)(sizeof(cases) / sizeof(cases[0])));
    printf("test_pci_intx: ok\n");
    return 0;
}
