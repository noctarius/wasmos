/* test_libc_math.c - unit tests for the wasmos libc math library: openlibm
 * (libs/openlibm) as src/libc/BUILD.py builds it, and libc's powf over pow,
 * compiled for the host with openlibm's own flags.
 *
 * These are checks that libc links the functions guests call and that they
 * behave like a real libm, not a re-verification of openlibm: values at quadrant
 * boundaries and in every octant against references, tolerances near float and
 * double epsilon, and the IEEE special cases (NaN, infinities, signed zero) that
 * the hand-written approximations this library replaced got wrong.
 *
 * sqrtf keeps its convergence-across-the-exponent-range cases: accuracy there is
 * checked against the DEFINING PROPERTY, got*got == x, evaluated in double. */
#include <stddef.h>
#include <stdint.h>

#include "test_shuffle.h"

#include <math.h>

#define SQUARE_REL_TOLERANCE 2e-6

/* True when got is a square root of x: |got^2 - x| / x within tolerance. x is
 * always positive at the call sites, so the division is safe. */
static int close_enough(float got, float x) {
    double squared = (double)got * (double)got;
    double error = squared - (double)x;
    if (error < 0.0) {
        error = -error;
    }
    return (error / (double)x) <= SQUARE_REL_TOLERANCE;
}

/* Arguments near 1, where even the badly seeded version converged. These would
 * pass against the bug and are here so a future rewrite cannot regress the easy
 * range while fixing the hard one. */
static int test_sqrtf_near_one(void) {
    const float xs[] = {0.25f, 0.5f, 1.0f, 2.0f, 4.0f, 100.0f};
    for (size_t i = 0; i < sizeof(xs) / sizeof(xs[0]); ++i) {
        if (!close_enough(sqrtf(xs[i]), xs[i])) {
            return __LINE__;
        }
    }
    return 0;
}

/* The large half of the range. 1e7 is roughly where the old 12-iteration form
 * began to diverge; 3.4e38 is the top of finite float. */
static int test_sqrtf_large(void) {
    const float xs[] = {1.0e6f, 1.0e7f, 1.0e10f, 1.0e20f, 1.0e30f, 3.4e38f};
    for (size_t i = 0; i < sizeof(xs) / sizeof(xs[0]); ++i) {
        if (!close_enough(sqrtf(xs[i]), xs[i])) {
            return __LINE__;
        }
    }
    return 0;
}

/* The small half. The old form was wrong here too, which the task description
 * for this bug did not mention: it reported only the large-argument failure. */
static int test_sqrtf_small(void) {
    const float xs[] = {1.0e-6f, 1.0e-10f, 1.0e-20f, 1.0e-30f};
    for (size_t i = 0; i < sizeof(xs) / sizeof(xs[0]); ++i) {
        if (!close_enough(sqrtf(xs[i]), xs[i])) {
            return __LINE__;
        }
    }
    return 0;
}

/* Exact squares must come back exact, not merely close: a converged Newton step
 * on a representable root lands on it. */
static int test_sqrtf_exact_squares(void) {
    const float xs[] = {1.0f, 4.0f, 9.0f, 16.0f, 65536.0f, 1048576.0f};
    const float roots[] = {1.0f, 2.0f, 3.0f, 4.0f, 256.0f, 1024.0f};
    for (size_t i = 0; i < sizeof(xs) / sizeof(xs[0]); ++i) {
        if (sqrtf(xs[i]) != roots[i]) {
            return __LINE__;
        }
    }
    return 0;
}

/* Domain edges. Zero, negatives and NaN all answer 0 rather than trapping or
 * looping: this libc has no errno and its callers cannot handle a trap. */
/* Annex F: the root of a negative number or a NaN is NaN, and -0 is its own
 * root. (The hand-written sqrtf this library replaced answered 0 for all three.) */
static int test_sqrtf_domain_edges(void) {
    if (sqrtf(0.0f) != 0.0f || !signbit(sqrtf(-0.0f))) {
        return __LINE__;
    }
    if (!isnan(sqrtf(-1.0f)) || !isnan(sqrtf(-1.0e20f))) {
        return __LINE__;
    }
    volatile float zero = 0.0f;
    float nan_value = zero / zero;
    if (!isnan(sqrtf(nan_value)) || !isinf(sqrtf(INFINITY))) {
        return __LINE__;
    }
    return 0;
}

/* fabs clears the sign bit: -0.0 comes back as +0.0, not as itself. */
static int test_fabs(void) {
    if (fabs(-2.5) != 2.5 || fabs(2.5) != 2.5)
        return __LINE__;
    if (1.0 / fabs(-0.0) < 0.0)
        return __LINE__;
    return 0;
}

/* |got - want| <= tol */
static int near(double got, double want, double tol) {
    double d = got - want;
    return (d < 0 ? -d : d) <= tol;
}

/* Quadrant boundaries and between them, both signs, in both precisions. */
static int test_sin_cos_tan(void) {
    static const struct {
        double x, sin, cos;
    } k[] = {
        {0.0, 0.0, 1.0},
        {0.5235987755982988, 0.5, 0.8660254037844387},
        {1.5707963267948966, 1.0, 6.123233995736766e-17},
        {3.141592653589793, 1.2246467991473532e-16, -1.0},
        {-2.0, -0.9092974268256817, -0.4161468365471424},
        {7.0, 0.6569865987187891, 0.7539022543433046},
        {1e6, -0.34999350217129294, 0.9367521275331447},
    };
    for (size_t i = 0; i < sizeof(k) / sizeof(k[0]); ++i) {
        if (!near(sin(k[i].x), k[i].sin, 1e-15) || !near(cos(k[i].x), k[i].cos, 1e-15) ||
            !near(sinf((float)k[i].x), k[i].sin, 2e-6) ||
            !near(cosf((float)k[i].x), k[i].cos, 2e-6))
            return __LINE__;
    }
    if (!near(tan(0.7853981633974483), 1.0, 1e-15) || !near(tanf(0.7853982f), 1.0, 2e-6) ||
        tanf(0.0f) != 0.0f)
        return __LINE__;
    return 0;
}

/* Every octant and both axes. */
static int test_atan2(void) {
    static const struct {
        double y, x, want;
    } k[] = {
        {0.0, 1.0, 0.0},
        {1.0, 1.0, 0.7853981633974483},
        {1.0, 0.0, 1.5707963267948966},
        {1.0, -1.0, 2.356194490192345},
        {0.0, -1.0, 3.141592653589793},
        {-1.0, -1.0, -2.356194490192345},
        {-1.0, 1.0, -0.7853981633974483},
        {1.0, 2.0, 0.4636476090008061},
        {-3.0, 0.5, -1.4056476493802699},
    };
    for (size_t i = 0; i < sizeof(k) / sizeof(k[0]); ++i) {
        if (!near(atan2(k[i].y, k[i].x), k[i].want, 1e-15) ||
            !near(atan2f((float)k[i].y, (float)k[i].x), k[i].want, 2e-6))
            return __LINE__;
    }
    return 0;
}

/* Integer and fractional exponents in both precisions; powf goes through pow. */
static int test_pow(void) {
    if (pow(10.0, 19.0) != 1e19 || pow(10.0, -2.0) != 0.01 || pow(2.0, 0.5) != 1.4142135623730951 ||
        pow(-2.0, 3.0) != -8.0 || pow(0.0, 5.0) != 0.0 || pow(10.0, 0.0) != 1.0)
        return __LINE__;
    if (powf(2.0f, 0.5f) != 1.4142135f || powf(9.0f, 0.5f) != 3.0f ||
        powf(10.0f, 3.0f) != 1000.0f ||
        !near(powf(1.0001f, 10000.0f), 2.7185969, 1e-6)) /* 1.0001f is 1.00010001659... */
        return __LINE__;
    return 0;
}

/* The IEEE special cases Annex F fixes. */
static int test_special_values(void) {
    if (!isnan(sqrt(-1.0)) || !isnan(powf(-8.0f, 1.0f / 3.0f)) || !isnan(sinf(INFINITY)))
        return __LINE__;
    if (powf(NAN, 0.0f) != 1.0f || pow(1.0, NAN) != 1.0)
        return __LINE__;
    if (!isinf(powf(0.0f, -1.0f)) || !signbit(roundf(-0.4f)) || roundf(-0.5f) != -1.0f ||
        roundf(2.5f) != 3.0f)
        return __LINE__;
    if (floorf(-0.5f) != -1.0f || ceilf(-0.5f) != 0.0f || !signbit(ceilf(-0.5f)) ||
        fmodf(5.5f, 2.0f) != 1.5f || !isnan(fmodf(1.0f, 0.0f)))
        return __LINE__;
    return 0;
}

int main(void) {
    /* Randomized order: a case that leaks state must not be able to make its
     * neighbour pass. Replay a failure with WASMOS_TEST_SEED. */
    static const wasmos_test_case_t cases[] = {
        WASMOS_TEST_CASE(test_sqrtf_near_one),
        WASMOS_TEST_CASE(test_sqrtf_large),
        WASMOS_TEST_CASE(test_sqrtf_small),
        WASMOS_TEST_CASE(test_sqrtf_exact_squares),
        WASMOS_TEST_CASE(test_sqrtf_domain_edges),
        WASMOS_TEST_CASE(test_fabs),
        WASMOS_TEST_CASE(test_sin_cos_tan),
        WASMOS_TEST_CASE(test_atan2),
        WASMOS_TEST_CASE(test_pow),
        WASMOS_TEST_CASE(test_special_values),
    };
    if (wasmos_test_run_all(cases, (int)(sizeof(cases) / sizeof(cases[0]))) != 0) {
        return 1;
    }
    return 0;
}
