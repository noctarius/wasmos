/* test_pty_registry.c - the kernel's record of vt pseudo-slot owners
 * (src/kernel/pty_registry.c).
 *
 * Any context may pin a spawned child to a fixed vt slot. A slot past them may
 * be pinned only by the context the vt recorded as its owner: not by another
 * context, not by context 0, and not at all before the vt records it or after
 * it forgets it, so the next slot number cannot be claimed early. Recording an
 * owner for a fixed slot is refused; recording again replaces the owner, and
 * forgetting an unknown slot succeeds. A vt's entries go when it releases its
 * console ring, and another registrar's entries stay.
 */
#include <stdint.h>
#include <stdio.h>

#include "pty_registry.h"
#include "wasmos_driver_abi.h"
#include "wasmos_status.h"

static int g_failures;

#define CHECK(cond, what)                                                                          \
    do {                                                                                           \
        if (!(cond)) {                                                                             \
            printf("  FAIL %s:%d: %s\n", __func__, __LINE__, (what));                              \
            g_failures++;                                                                          \
        }                                                                                          \
    } while (0)

#define VT 5u
#define MASTER 21u
#define OTHER 22u
#define SLOT (VT_CONSOLE_FIXED_SLOTS + 3u)

static void test_any_context_may_pin_a_fixed_slot(void) {
    pty_registry_reset();
    for (uint32_t slot = 0; slot < VT_CONSOLE_FIXED_SLOTS; ++slot) {
        CHECK(pty_registry_may_pin(slot, OTHER), "fixed slot");
    }
    CHECK(pty_registry_set(VT, 1u, MASTER) == WASMOS_ERR_KERNEL_PTY_FIXED_SLOT,
          "a fixed slot has no master to record");
}

static void test_only_the_recorded_owner_may_pin_a_pseudo_slot(void) {
    pty_registry_reset();
    CHECK(!pty_registry_may_pin(SLOT, MASTER), "not before the vt records it");
    CHECK(pty_registry_set(VT, SLOT, MASTER) == 0, "record");
    CHECK(pty_registry_may_pin(SLOT, MASTER), "the owner may");
    CHECK(!pty_registry_may_pin(SLOT, OTHER), "another context may not");
    CHECK(!pty_registry_may_pin(SLOT, 0u), "context 0 may not");
    CHECK(!pty_registry_may_pin(SLOT + 1u, MASTER), "nor the next slot number");
    CHECK(pty_registry_set(VT, SLOT, OTHER) == 0, "record again");
    CHECK(pty_registry_may_pin(SLOT, OTHER) && !pty_registry_may_pin(SLOT, MASTER),
          "the owner is replaced");
    CHECK(pty_registry_set(VT, SLOT, 0u) == 0, "forget");
    CHECK(!pty_registry_may_pin(SLOT, OTHER), "a closed slot may not be pinned");
    CHECK(pty_registry_set(VT, SLOT, 0u) == 0, "forgetting twice succeeds");
}

static void test_a_releasing_vt_takes_only_its_entries(void) {
    pty_registry_reset();
    CHECK(pty_registry_set(VT, SLOT, MASTER) == 0, "record");
    CHECK(pty_registry_set(VT, SLOT + 1u, OTHER) == 0, "record");
    CHECK(pty_registry_set(VT + 1u, SLOT + 2u, OTHER) == 0, "another registrar");
    pty_registry_release(VT);
    CHECK(!pty_registry_may_pin(SLOT, MASTER) && !pty_registry_may_pin(SLOT + 1u, OTHER),
          "the vt's entries are gone");
    CHECK(pty_registry_may_pin(SLOT + 2u, OTHER), "another registrar's entry stays");
    pty_registry_release(VT);
    CHECK(pty_registry_may_pin(SLOT + 2u, OTHER), "releasing again changes nothing");
}

static void test_many_slots_have_no_fixed_ceiling(void) {
    pty_registry_reset();
    for (uint32_t i = 0; i < 500u; ++i) {
        CHECK(pty_registry_set(VT, SLOT + i, MASTER + i) == 0, "record");
    }
    CHECK(pty_registry_may_pin(SLOT + 499u, MASTER + 499u), "the last one");
    CHECK(!pty_registry_may_pin(SLOT + 499u, MASTER), "keyed by slot");
    pty_registry_release(VT);
    CHECK(!pty_registry_may_pin(SLOT, MASTER), "all released");
}

int main(void) {
    test_any_context_may_pin_a_fixed_slot();
    test_only_the_recorded_owner_may_pin_a_pseudo_slot();
    test_a_releasing_vt_takes_only_its_entries();
    test_many_slots_have_no_fixed_ceiling();
    if (g_failures != 0) {
        printf("test_pty_registry: %d failure(s)\n", g_failures);
        return 1;
    }
    printf("test_pty_registry: ok\n");
    return 0;
}
