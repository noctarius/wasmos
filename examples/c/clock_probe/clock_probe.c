/* clock_probe - the clock_monotonic_ns host call's contract, observed by a
 * guest. Prints one line:
 *
 *   "clock-probe: ok sleep_ns=<ns> ticks_ns=<ns> span_ns=<ns>"  every check held;
 *   "clock-probe: FAILED <why> (<value>)"                       the first that did not.
 *
 * Checked: the clock never steps backwards over 20,000 consecutive reads; a
 * sched_sleep_ms(20) spans at least 20 ms of it, less CALIBRATION_SLACK, and
 * well under a second; over a 200 ms sleep it advances at the scheduler
 * tick's rate (sched_ticks, WASMOS_SCHED_TICK_HZ) to within two ticks plus
 * CALIBRATION_SLACK; and an `ns` outside linear memory is refused with
 * WASMOS_ERR_KERNEL_BAD_POINTER. */
#include <stdint.h>
#include <stdio.h>

#include "wasmos/api.h"
#include "wasmos/ipc.h" /* WASMOS_SCHED_TICK_HZ */

#define MONOTONIC_READS 20000u
#define NS_PER_MS 1000000ull
/* The relative error allowed between the clock and the scheduler tick. On
 * aarch64 both run off the generic timer and agree exactly; on x86_64 the TSC
 * and the LAPIC tick are each calibrated against the PIT, each to about 1e-4. */
#define CALIBRATION_SLACK_PPM 5000u

static int fail(const char* why, int64_t value) {
    printf("clock-probe: FAILED %s (%lld)\n", why, (long long)value);
    return 1;
}

static uint64_t now_ns(void) {
    uint64_t ns = 0;
    if (wasmos_clock_monotonic_ns(&ns) != 0) {
        return 0;
    }
    return ns;
}

static uint64_t less_slack(uint64_t ns) {
    return ns - ns / 1000000u * CALIBRATION_SLACK_PPM;
}

int main(int argc, char** argv) {
    (void)argc;
    (void)argv;

    uint64_t first = 0;
    int32_t rc = wasmos_clock_monotonic_ns(&first);
    if (rc != 0) {
        return fail("clock_monotonic_ns", rc);
    }
    uint64_t last = first;
    for (uint32_t i = 0; i < MONOTONIC_READS; ++i) {
        const uint64_t now = now_ns();
        if (now < last) {
            return fail("stepped backwards by ns", (int64_t)(last - now));
        }
        last = now;
    }
    const uint64_t span = last - first;

    const uint64_t before = now_ns();
    rc = wasmos_sched_sleep_ms(20);
    const uint64_t slept = now_ns() - before;
    if (rc != 0) {
        return fail("sched_sleep_ms", rc);
    }
    if (slept < less_slack(20u * NS_PER_MS)) {
        return fail("a 20 ms sleep spanned fewer ns", (int64_t)slept);
    }
    if (slept >= 1000u * NS_PER_MS) {
        return fail("a 20 ms sleep spanned a second or more, ns", (int64_t)slept);
    }

    const uint64_t tick_ns = 1000u * NS_PER_MS / (uint64_t)WASMOS_SCHED_TICK_HZ;
    const uint64_t clock_start = now_ns();
    const uint32_t tick_start = (uint32_t)wasmos_sched_ticks();
    wasmos_sched_sleep_ms(200);
    const uint32_t ticks = (uint32_t)wasmos_sched_ticks() - tick_start;
    const uint64_t clock_span = now_ns() - clock_start;
    const uint64_t ticks_span = (uint64_t)ticks * tick_ns;
    const uint64_t diff =
        clock_span > ticks_span ? clock_span - ticks_span : ticks_span - clock_span;
    if (diff > 2u * tick_ns + clock_span / 1000000u * CALIBRATION_SLACK_PPM) {
        return fail("clock and tick disagree over 200 ms by ns", (int64_t)diff);
    }

    rc = wasmos_clock_monotonic_ns((uint64_t*)(uintptr_t)0xFFFFFFF0u);
    if (rc != WASMOS_ERR_KERNEL_BAD_POINTER) {
        return fail("an ns outside linear memory was not refused", rc);
    }

    printf("clock-probe: ok sleep_ns=%llu ticks_ns=%llu span_ns=%llu\n",
           (unsigned long long)slept,
           (unsigned long long)clock_span,
           (unsigned long long)span);
    return 0;
}
