/* test_kernel_math.c - the kernel's libm (src/kernel/include/math.h), the
 * functions the wasm3 interpreter calls for WebAssembly's float operations,
 * compiled with the kernel's own -fno-builtin and no optimization.
 *
 * Regression: #490 -- each function was a static inline over a clang builtin
 * that, at -O0 with C's errno semantics, lowers to a call to the libm function
 * of the same name: itself. sqrt and sqrtf recursed on both architectures,
 * and on x86_64, where the baseline CPU has no rounding instruction, so did
 * floor, ceil, trunc and rint. A wasm3 guest's f32.sqrt ran the kernel out of
 * stack in ring 0: the midi service panicked the kernel on its first note.
 * Here a recursing function crashes the test. */

#include <stdint.h>
#include <stdio.h>
#include <string.h>

#include "math.h"

static int g_failures;

static uint64_t bits(double x) {
    uint64_t u;
    memcpy(&u, &x, sizeof(u));
    return u;
}

static uint32_t bitsf(float x) {
    uint32_t u;
    memcpy(&u, &x, sizeof(u));
    return u;
}

/* Exact equality, -0.0 told from 0.0; NaN equals NaN. */
static void same(const char* what, double got, double want) {
    if (isnan(want) ? !isnan(got) : bits(got) != bits(want)) {
        printf("FAIL %s: got %.17g, want %.17g\n", what, got, want);
        ++g_failures;
    }
}

static void samef(const char* what, float got, float want) {
    if (isnanf(want) ? !isnanf(got) : bitsf(got) != bitsf(want)) {
        printf("FAIL %s: got %.9g, want %.9g\n", what, (double)got, (double)want);
        ++g_failures;
    }
}

static const double INF = 1.0 / 0.0;

static void test_sqrt(void) {
    same("sqrt(4)", sqrt(4.0), 2.0);
    same("sqrt(2)", sqrt(2.0), 1.4142135623730951);
    same("sqrt(-0)", sqrt(-0.0), -0.0);
    same("sqrt(inf)", sqrt(INF), INF);
    same("sqrt(-1)", sqrt(-1.0), NAN);
    samef("sqrtf(9)", sqrtf(9.0f), 3.0f);
    samef("sqrtf(2)", sqrtf(2.0f), 1.41421354f);
    samef("sqrtf(-1)", sqrtf(-1.0f), (float)NAN);
}

static void test_floor_ceil_trunc(void) {
    same("floor(1.5)", floor(1.5), 1.0);
    same("floor(-1.5)", floor(-1.5), -2.0);
    same("floor(-0.5)", floor(-0.5), -1.0);
    same("floor(-0)", floor(-0.0), -0.0);
    same("ceil(1.5)", ceil(1.5), 2.0);
    same("ceil(-1.5)", ceil(-1.5), -1.0);
    same("ceil(-0.5)", ceil(-0.5), -0.0);
    same("trunc(1.7)", trunc(1.7), 1.0);
    same("trunc(-1.7)", trunc(-1.7), -1.0);
    same("trunc(-0.3)", trunc(-0.3), -0.0);
    /* Past 2^52 every double is an integer. */
    same("floor(2^53+2)", floor(9007199254740994.0), 9007199254740994.0);
    same("ceil(-2^60)", ceil(-1152921504606846976.0), -1152921504606846976.0);
    same("floor(inf)", floor(INF), INF);
    same("ceil(-inf)", ceil(-INF), -INF);
    same("trunc(nan)", trunc(NAN), NAN);
    samef("floorf(-2.5)", floorf(-2.5f), -3.0f);
    samef("ceilf(2.25)", ceilf(2.25f), 3.0f);
    samef("ceilf(-0.25)", ceilf(-0.25f), -0.0f);
    samef("truncf(-3.99)", truncf(-3.99f), -3.0f);
    samef("floorf(2^24+2)", floorf(16777218.0f), 16777218.0f);
    samef("truncf(nan)", truncf((float)NAN), (float)NAN);
}

static void test_rounding_to_nearest_even(void) {
    same("rint(2.5)", rint(2.5), 2.0);
    same("rint(3.5)", rint(3.5), 4.0);
    same("rint(-2.5)", rint(-2.5), -2.0);
    same("rint(-0.5)", rint(-0.5), -0.0);
    same("rint(0.49999999999999994)", rint(0.49999999999999994), 0.0);
    same("rint(1.6)", rint(1.6), 2.0);
    same("nearbyint(-1.5)", nearbyint(-1.5), -2.0);
    same("nearbyint(2^52+1)", nearbyint(4503599627370497.0), 4503599627370497.0);
    same("rint(inf)", rint(INF), INF);
    samef("rintf(0.5)", rintf(0.5f), 0.0f);
    samef("rintf(1.5)", rintf(1.5f), 2.0f);
    samef("rintf(-3.5)", rintf(-3.5f), -4.0f);
    samef("nearbyintf(2.5)", nearbyintf(2.5f), 2.0f);
    samef("nearbyintf(-0.75)", nearbyintf(-0.75f), -1.0f);
}

int main(void) {
    test_sqrt();
    test_floor_ceil_trunc();
    test_rounding_to_nearest_even();
    if (g_failures) {
        printf("test_kernel_math: %d failure(s)\n", g_failures);
        return 1;
    }
    printf("test_kernel_math: ok\n");
    return 0;
}
