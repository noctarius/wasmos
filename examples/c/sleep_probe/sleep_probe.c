/* sleep_probe - the sched_sleep_ms host call's contract, observed by a guest.
 *
 * Measures each sleep against the scheduler clock (sched_ticks) and prints one
 * line:
 *
 *   "sleep-probe: ok"            every check held;
 *   "sleep-probe: FAILED <why>"  the first check that did not.
 *
 * Checked: a sleep lasts at least the ticks its milliseconds round up to; a
 * message queued on the caller's own endpoint does not end it early; sleep(0)
 * returns 0; a negative duration is refused with WASMOS_INVAL; libc usleep and
 * sleep(0) go through the same call. */
#include <stdint.h>
#include <stdio.h>
#include <unistd.h>

#include "wasmos/api.h"
#include "wasmos/ipc.h"

/* The ticks `ms` rounds up to, the least a sleep of `ms` may last. */
static uint32_t ticks_for_ms(uint32_t ms) {
    return (ms * (uint32_t)WASMOS_SCHED_TICK_HZ + 999u) / 1000u;
}

static uint32_t now_ticks(void) {
    return (uint32_t)wasmos_sched_ticks();
}

static int fail(const char* why, int32_t value) {
    printf("sleep-probe: FAILED %s (%d)\n", why, (int)value);
    return 1;
}

int main(int argc, char** argv) {
    (void)argc;
    (void)argv;

    uint32_t start = now_ticks();
    int32_t rc = wasmos_sched_sleep_ms(200);
    uint32_t slept = now_ticks() - start;
    if (rc != 0) {
        return fail("sleep(200) rc", rc);
    }
    if (slept < ticks_for_ms(200)) {
        return fail("sleep(200) returned early, ticks", (int32_t)slept);
    }

    int32_t ep = wasmos_ipc_create_endpoint();
    if (ep < 0) {
        return fail("no endpoint", ep);
    }
    rc = wasmos_ipc_send(ep, ep, 1, 0, 0, 0, 0, 0);
    if (rc != 0) {
        return fail("send to self", rc);
    }
    start = now_ticks();
    (void)wasmos_sched_sleep_ms(100);
    slept = now_ticks() - start;
    if (slept < ticks_for_ms(100)) {
        return fail("a queued message ended the sleep, ticks", (int32_t)slept);
    }

    rc = wasmos_sched_sleep_ms(0);
    if (rc != 0) {
        return fail("sleep(0) rc", rc);
    }
    rc = wasmos_sched_sleep_ms(-1);
    if (rc != WASMOS_INVAL) {
        return fail("sleep(-1) rc", rc);
    }

    start = now_ticks();
    if (usleep(40000u) != 0) {
        return fail("usleep rc", -1);
    }
    slept = now_ticks() - start;
    if (slept < ticks_for_ms(40)) {
        return fail("usleep(40000) returned early, ticks", (int32_t)slept);
    }
    if (sleep(0) != 0) {
        return fail("sleep(0) unslept", -1);
    }

    printf("sleep-probe: ok\n");
    return 0;
}
