/* math.h - Minimal floating-point math declarations for kernel/wasm3 builds. */
#ifndef WASMOS_MATH_H
#define WASMOS_MATH_H

#include <stdint.h>

/* Quiet NaN, produced by evaluating 0.0/0.0 rather than by naming a bit pattern. */
#ifndef NAN
#define NAN (0.0 / 0.0)
#endif

/* Non-zero when x is any NaN, relying on NaN comparing unequal to itself.  This is the
 * whole test: it does not distinguish quiet from signalling NaNs, and it requires that
 * the build has not enabled fast-math, which licenses the compiler to fold `x != x` to
 * false. */
static inline int isnan(double x) {
    return x != x;
}

static inline int isnanf(float x) {
    return x != x;
}

/* Sign bit of x as 0 or 1, read straight out of the IEEE-754 encoding, so it reports 1 for
 * -0.0 and for a negative NaN — which is exactly what distinguishes it from `x < 0`. */
static inline int signbit(double x) {
    union {
        double d;
        uint64_t u;
    } v;
    v.d = x;
    return (int)((v.u >> 63) & 1u);
}

static inline int signbitf(float x) {
    union {
        float f;
        uint32_t u;
    } v;
    v.f = x;
    return (int)((v.u >> 31) & 1u);
}

/* Float math functions required by wasm3 with d_m3HasFloat enabled (its
 * f32/f64 sqrt, floor, ceil, trunc and nearest operators). IEEE-754 semantics
 * throughout, including NaN and infinity propagation and the sign of zero.
 *
 * None of them may call a libm function: in the kernel the libm function of
 * that name is this one, so such a call recurses until the kernel stack runs
 * out. A plain clang builtin is not enough: the kernel builds unoptimized with
 * C's errno semantics, and there __builtin_sqrtf lowers to a call to sqrtf,
 * and on x86_64 (no SSE4.1 at the baseline CPU) __builtin_floorf and its kin
 * lower to calls as well. sqrt goes through __builtin_elementwise_sqrt, which
 * has no errno semantics and is always the instruction (fsqrt, sqrtss/sqrtsd);
 * the rounding functions are exact integer operations on the encoding.
 * tests/unit/test_kernel_math.c checks them under the kernel's flags.
 *
 * A NaN comes back quiet, as WebAssembly's operators require and the hardware
 * rounding instructions do: the paths that return their argument set the quiet
 * bit of a NaN in the encoding (wasmos_math_quiet), which no optimizer folds
 * away as it may an arithmetic quieting such as x + 0.0.
 *
 * rint and nearbyint round to nearest, ties to even, the default rounding mode
 * nothing here changes. These use SSE registers on x86_64, so kernel SIMD must
 * already be enabled. */

static inline double fabs(double x) {
    return __builtin_fabs(x);
}
static inline float fabsf(float x) {
    return __builtin_fabsf(x);
}

/* x, with the quiet bit set if it is a NaN. */
static inline double wasmos_math_quiet(double x) {
    union {
        double d;
        uint64_t u;
    } v;
    v.d = x;
    if (isnan(x)) {
        v.u |= (uint64_t)1 << 51;
    }
    return v.d;
}
static inline float wasmos_math_quietf(float x) {
    union {
        float f;
        uint32_t u;
    } v;
    v.f = x;
    if (isnanf(x)) {
        v.u |= (uint32_t)1 << 22;
    }
    return v.f;
}

static inline double sqrt(double x) {
    return __builtin_elementwise_sqrt(x);
}
static inline float sqrtf(float x) {
    return __builtin_elementwise_sqrt(x);
}

/* Toward zero: clear the fraction bits of the encoding. A value whose exponent
 * leaves no fraction bits (|x| >= 2^52, infinity, NaN) is returned as it is,
 * NaN quieted; |x| < 1 keeps only its sign. */
static inline double trunc(double x) {
    union {
        double d;
        uint64_t u;
    } v;
    v.d = x;
    int e = (int)((v.u >> 52) & 0x7ffu) - 0x3ff;
    if (e >= 52) {
        return wasmos_math_quiet(x);
    }
    uint64_t fraction = e < 0 ? ~(uint64_t)0 >> 1 : (~(uint64_t)0 >> 12) >> e;
    v.u &= ~fraction;
    return v.d;
}
static inline float truncf(float x) {
    union {
        float f;
        uint32_t u;
    } v;
    v.f = x;
    int e = (int)((v.u >> 23) & 0xffu) - 0x7f;
    if (e >= 23) {
        return wasmos_math_quietf(x);
    }
    uint32_t fraction = e < 0 ? ~(uint32_t)0 >> 1 : (~(uint32_t)0 >> 9) >> e;
    v.u &= ~fraction;
    return v.f;
}

/* floor and ceil step trunc's result by one where it moved the value the wrong
 * way; trunc keeps the sign, so ceil(-0.5) is -0.0. */
static inline double floor(double x) {
    double t = trunc(x);
    return t > x ? t - 1.0 : t;
}
static inline float floorf(float x) {
    float t = truncf(x);
    return t > x ? t - 1.0f : t;
}

static inline double ceil(double x) {
    double t = trunc(x);
    return t < x ? t + 1.0 : t;
}
static inline float ceilf(float x) {
    float t = truncf(x);
    return t < x ? t + 1.0f : t;
}

/* Round to nearest, ties to even: adding and taking away 2^52 (2^23 for float)
 * leaves no fraction bits, and the addition rounds as the current mode does.
 * The sign of zero is kept: rint(-0.4) is -0.0. */
static inline double rint(double x) {
    const double shift = 4503599627370496.0;
    if (!(fabs(x) < shift)) {
        return wasmos_math_quiet(x);
    }
    double y = x < 0 ? (x - shift) + shift : (x + shift) - shift;
    return y == 0 ? (signbit(x) ? -0.0 : 0.0) : y;
}
static inline float rintf(float x) {
    const float shift = 8388608.0f;
    if (!(fabsf(x) < shift)) {
        return wasmos_math_quietf(x);
    }
    float y = x < 0 ? (x - shift) + shift : (x + shift) - shift;
    return y == 0 ? (signbitf(x) ? -0.0f : 0.0f) : y;
}

/* rint without the inexact exception, which nothing here observes. */
static inline double nearbyint(double x) {
    return rint(x);
}
static inline float nearbyintf(float x) {
    return rintf(x);
}

static inline double copysign(double x, double y) {
    return __builtin_copysign(x, y);
}
static inline float copysignf(float x, float y) {
    return __builtin_copysignf(x, y);
}

#endif
