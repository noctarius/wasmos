/* Host unit test for the kernel's nanosecond clock: timer_now_ns (timer.c)
 * over a stand-in clock counter, and the counter-to-nanosecond conversion it
 * uses (clock_scale.h).
 *
 * The conversion is checked against the exact value, count * 10^9 / freq
 * computed in 128 bits, at the counter rates the targets have (QEMU virt's
 * 62.5 MHz generic timer, Apple's 24 MHz, TSCs of 1-5 GHz, the 1 GHz an
 * arm64 v8.6 counter runs at) and at counts whose product with the multiplier
 * a 64-bit integer could not hold. timer_now_ns is checked to start at 0 at timer_init, to scale
 * the counter, to count ticks when the platform has no counter, and never to
 * step backwards. */
#include <stdint.h>
#include <stdio.h>

#include "clock_scale.h"
#include "timer.h"

static uint64_t g_counter_freq;
static uint64_t g_counter;

void process_tick(void) {}
void arch_timer_start(uint32_t hz) {
    (void)hz;
}
void trace_write(const char* s) {
    (void)s;
}
uint64_t arch_clock_init(void) {
    return g_counter_freq;
}
uint64_t arch_clock_read(void) {
    return g_counter;
}

static int g_failures;
#define CHECK(cond, msg)                                                                           \
    do {                                                                                           \
        if (!(cond)) {                                                                             \
            g_failures++;                                                                          \
            printf("  [FAIL] %s (%s:%d)\n", (msg), __FILE__, __LINE__);                            \
        }                                                                                          \
    } while (0)

static uint64_t exact_ns(uint64_t count, uint64_t freq) {
    return (uint64_t)((unsigned __int128)count * CLOCK_SCALE_NS_PER_S / freq);
}

/* |scaled - exact| for `count` at `freq`, in nanoseconds. */
static uint64_t scale_error(uint64_t count, uint64_t freq) {
    const uint64_t got = clock_scale_ns(count, clock_scale_mult(freq));
    const uint64_t want = exact_ns(count, freq);
    return got > want ? got - want : want - got;
}

static void test_scale_matches_exact_value(void) {
    static const uint64_t freqs[] = {
        24000000u, 62500000u, 1000000000u, 1193182u, 2399987654u, 3000000000u, 4999999999u};
    for (unsigned f = 0; f < sizeof freqs / sizeof freqs[0]; ++f) {
        const uint64_t freq = freqs[f];
        CHECK(clock_scale_ns(0, clock_scale_mult(freq)) == 0, "count 0 is 0 ns");
        CHECK(scale_error(freq, freq) <= 1, "one second of counts is 10^9 ns");
        /* An hour, a year and a century, whose products with mult do not fit
         * 64 bits: off by at most mult's relative rounding (0.5 / mult) plus
         * one for truncation. */
        const uint64_t year = freq * 3600u * 24u * 365u;
        const uint64_t counts[] = {freq * 3600u, year, year * 100u};
        for (unsigned c = 0; c < 3; ++c) {
            const uint64_t want = exact_ns(counts[c], freq);
            const uint64_t mult = clock_scale_mult(freq);
            const uint64_t bound = (uint64_t)(want / (2.0 * (double)mult)) + 2u;
            CHECK(scale_error(counts[c], freq) <= bound,
                  "long spans stay exact to mult's rounding");
        }
    }
    CHECK(clock_scale_mult(0) == 0, "no frequency, no multiplier");
}

static void test_now_ns_scales_the_counter_from_timer_init(void) {
    g_counter_freq = 62500000u;
    g_counter = 123456789u; /* the counter ran before the kernel */
    timer_init(250);
    CHECK(timer_now_ns() == 0, "timer_init is nanosecond 0");
    g_counter += 62500000u / 1000u; /* 1 ms */
    CHECK(timer_now_ns() == 1000000u, "1 ms of counts reads 1,000,000 ns");
    g_counter += 1u; /* 16 ns at 62.5 MHz */
    CHECK(timer_now_ns() == 1000016u, "one count is 16 ns");
    uint64_t last = timer_now_ns();
    for (int i = 0; i < 100000; ++i) {
        g_counter += (uint64_t)(i % 7);
        const uint64_t now = timer_now_ns();
        CHECK(now >= last, "never steps backwards");
        last = now;
    }
}

static void test_now_ns_counts_ticks_without_a_counter(void) {
    g_counter_freq = 0;
    g_counter = 999u; /* never read */
    timer_init(250);
    CHECK(timer_now_ns() == 0, "timer_init is nanosecond 0");
    for (int i = 0; i < 3; ++i) {
        timer_handle_irq();
    }
    CHECK(timer_now_ns() == 12000000u, "three 250 Hz ticks are 12 ms");
    timer_init(300); /* a period that is not a whole number of ns */
    for (int i = 0; i < 301; ++i) {
        timer_handle_irq();
    }
    CHECK(timer_now_ns() == 1003333333u, "301 ticks at 300 Hz truncate to the nanosecond");
}

int main(void) {
    test_scale_matches_exact_value();
    test_now_ns_scales_the_counter_from_timer_init();
    test_now_ns_counts_ticks_without_a_counter();
    if (g_failures) {
        printf("test_timer_clock: %d failure(s)\n", g_failures);
        return 1;
    }
    printf("test_timer_clock: ok\n");
    return 0;
}
