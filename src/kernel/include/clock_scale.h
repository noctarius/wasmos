/* clock_scale.h - conversion of a constant-rate counter to nanoseconds by one
 * multiply and shift, no division on the read path (the mult/shift form Linux
 * uses for its clocksources).
 *
 * ns = count * mult >> CLOCK_SCALE_SHIFT, with mult = 10^9 * 2^32 / freq_hz
 * rounded to nearest. The product is formed in 128 bits, so no count
 * overflows it. mult's rounding errs by at most 0.5 / mult relative: 2e-12 at
 * a 24 MHz counter, 4e-10 at a 3 GHz TSC (0.4 ns per second elapsed). The
 * result is truncated to 64 bits, which holds 584 years of nanoseconds. */
#ifndef WASMOS_CLOCK_SCALE_H
#define WASMOS_CLOCK_SCALE_H

#include <stdint.h>

#define CLOCK_SCALE_SHIFT 32u
#define CLOCK_SCALE_NS_PER_S 1000000000ull

/* The multiplier for a counter running at freq_hz (> 0). 10^9 * 2^32 is below
 * 2^64, so the division is a 64-bit one; any freq_hz >= 1 gives a mult below
 * 2^63. Returns 0 for freq_hz 0. */
static inline uint64_t clock_scale_mult(uint64_t freq_hz) {
    if (freq_hz == 0) {
        return 0;
    }
    return ((CLOCK_SCALE_NS_PER_S << CLOCK_SCALE_SHIFT) + freq_hz / 2u) / freq_hz;
}

/* Nanoseconds for `count` counter ticks at the rate `mult` was made for. */
static inline uint64_t clock_scale_ns(uint64_t count, uint64_t mult) {
    return (uint64_t)(((unsigned __int128)count * mult) >> CLOCK_SCALE_SHIFT);
}

#endif
