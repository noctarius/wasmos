/* test_net_stack_idle.c -- host tests for net-stack's idle-wait arithmetic
 * (src/services/net_stack/net_stack_idle.c; contract in net_stack_idle.h):
 * the earliest of the deadlines across a tick wrap, the wait it allows, the
 * bound on turns a deadline that stays due can cost, and the backoff of a
 * failing bring-up step. */
#include <stdio.h>

#include "net_stack_idle.h"
#include "wasmos_driver_abi.h"

static int g_failures;
static int g_checks;

#define CHECK(cond, msg)                                                                           \
    do {                                                                                           \
        g_checks++;                                                                                \
        if (!(cond)) {                                                                             \
            g_failures++;                                                                          \
            printf("  [FAIL] %s (%s:%d)\n", (msg), __FILE__, __LINE__);                            \
        }                                                                                          \
    } while (0)

#define MS_PER_TICK (1000u / WASMOS_SCHED_TICK_HZ)

/* The earliest deadline wins, compared relative to now across the wrap. */
static void test_earliest_across_the_wrap(void) {
    net_stack_deadlines_t d;
    net_stack_deadlines_init(&d, 0xFFFFFFF0u);
    CHECK(!d.have, "none yet");
    net_stack_deadlines_add(&d, 0x00000020u); /* 48 ticks ahead, past the wrap */
    net_stack_deadlines_add(&d, 0xFFFFFFF8u); /* 8 ticks ahead */
    net_stack_deadlines_add(&d, 0x00000004u);
    CHECK(d.have && d.earliest == 0xFFFFFFF8u, "the nearest one, before the wrap");
}

/* Nothing due: the wait runs to the earliest of lwIP's timer and the other
 * deadlines, rounded up to whole ms; with neither it is unbounded (0). */
static void test_wait_until_the_earliest(void) {
    net_stack_idle_t idle = {0};
    net_stack_deadlines_t d;
    uint32_t ms = 7u;
    net_stack_deadlines_init(&d, 100u);
    CHECK(net_stack_idle_plan(&idle, NET_STACK_IDLE_NO_TIMER, &d, &ms) == 1 && ms == 0u,
          "nothing pending: block until an endpoint is ready");
    CHECK(net_stack_idle_plan(&idle, 500u, &d, &ms) == 1 && ms == 500u, "lwIP's timer alone");
    net_stack_deadlines_add(&d, 125u);
    CHECK(net_stack_idle_plan(&idle, 500u, &d, &ms) == 1 && ms == 25u * MS_PER_TICK,
          "a nearer deadline bounds the wait");
    CHECK(net_stack_idle_plan(&idle, 3u, &d, &ms) == 1 && ms == 3u, "a nearer lwIP timer wins");
    CHECK(net_stack_idle_plan(&idle, NET_STACK_IDLE_NO_TIMER, &d, &ms) == 1 &&
              ms == 25u * MS_PER_TICK,
          "the deadline alone");
}

/* A due deadline runs the main loop at once. One still due after that turn
 * blocks 1 ms, then 2, 4, ... up to NET_STACK_IDLE_DUE_WAIT_MAX_MS, so work
 * that never clears its deadline cannot take the CPU; a turn with nothing due
 * starts over. */
static void test_a_deadline_that_stays_due_cannot_spin(void) {
    net_stack_idle_t idle = {0};
    net_stack_deadlines_t d;
    uint32_t ms = 0u;
    uint32_t total_ms = 0u;
    int runs = 0;
    net_stack_deadlines_init(&d, 100u);
    net_stack_deadlines_add(&d, 90u);
    CHECK(net_stack_idle_plan(&idle, 500u, &d, &ms) == 0, "the first due turn runs at once");
    CHECK(net_stack_idle_plan(&idle, 500u, &d, &ms) == 1 && ms == 1u, "the second blocks 1 ms");
    CHECK(net_stack_idle_plan(&idle, 500u, &d, &ms) == 1 && ms == 2u, "the third 2 ms");
    for (int turn = 0; turn < 1000; ++turn) {
        if (net_stack_idle_plan(&idle, 500u, &d, &ms) == 0) {
            runs++;
        } else {
            CHECK(ms >= 1u && ms <= NET_STACK_IDLE_DUE_WAIT_MAX_MS, "a bounded wait");
            total_ms += ms;
        }
    }
    CHECK(runs == 0, "no further turn runs without a wait");
    CHECK(ms == NET_STACK_IDLE_DUE_WAIT_MAX_MS, "the wait settles at the maximum");
    CHECK(total_ms >= 990u * NET_STACK_IDLE_DUE_WAIT_MAX_MS,
          "a stuck deadline costs at most one wake per maximum wait");
    CHECK(net_stack_idle_plan(&idle, 0u, &d, &ms) == 1 && ms == NET_STACK_IDLE_DUE_WAIT_MAX_MS,
          "a due lwIP timer counts as due");
    net_stack_deadlines_init(&d, 100u);
    CHECK(net_stack_idle_plan(&idle, 500u, &d, &ms) == 1 && ms == 500u, "nothing due: reset");
    net_stack_deadlines_add(&d, 100u);
    CHECK(net_stack_idle_plan(&idle, 500u, &d, &ms) == 0, "a deadline due now runs at once again");
}

/* A failing step is retried after NET_STACK_BACKOFF_FIRST_TICKS, then at a
 * doubling delay up to NET_STACK_BACKOFF_MAX_TICKS; turns before the retry
 * tick (woken by something else) leave the schedule; success clears it. */
static void test_backoff_doubles_to_its_maximum(void) {
    net_stack_backoff_t b = {0};
    uint32_t tick = 0u;
    uint32_t now = 1000u;
    net_stack_backoff_note(&b, 0, now);
    CHECK(!net_stack_backoff_deadline(&b, &tick), "nothing owed, no deadline");
    net_stack_backoff_note(&b, 1, now);
    CHECK(net_stack_backoff_deadline(&b, &tick) && tick == now + NET_STACK_BACKOFF_FIRST_TICKS,
          "the first retry");
    net_stack_backoff_note(&b, 1, now + 1u);
    CHECK(net_stack_backoff_deadline(&b, &tick) && tick == now + NET_STACK_BACKOFF_FIRST_TICKS,
          "a turn before the retry tick leaves it");
    uint32_t delay = NET_STACK_BACKOFF_FIRST_TICKS;
    for (int i = 0; i < 12; ++i) {
        now = tick;
        net_stack_backoff_note(&b, 1, now);
        delay = delay * 2u < NET_STACK_BACKOFF_MAX_TICKS ? delay * 2u : NET_STACK_BACKOFF_MAX_TICKS;
        CHECK(net_stack_backoff_deadline(&b, &tick) && tick == now + delay,
              "each failed retry doubles the delay, up to the maximum");
    }
    CHECK(delay == NET_STACK_BACKOFF_MAX_TICKS, "the delay reached its maximum");
    net_stack_backoff_note(&b, 0, tick);
    CHECK(!net_stack_backoff_deadline(&b, &tick), "success clears it");
    net_stack_backoff_note(&b, 1, 0xFFFFFFFEu);
    CHECK(net_stack_backoff_deadline(&b, &tick) &&
              tick == 0xFFFFFFFEu + NET_STACK_BACKOFF_FIRST_TICKS,
          "a new failure starts at the first delay, across the wrap");
}

int main(void) {
    printf("test_net_stack_idle\n");
    test_earliest_across_the_wrap();
    test_wait_until_the_earliest();
    test_a_deadline_that_stays_due_cannot_spin();
    test_backoff_doubles_to_its_maximum();
    printf("  %d checks, %d failures\n", g_checks, g_failures);
    return g_failures ? 1 : 0;
}
