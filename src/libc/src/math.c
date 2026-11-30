/* math.c - Minimal floating-point math stubs for WASM libc.
 * Only the subset needed by wasm3 and WASMOS services is implemented.
 * Full libm is not required — add only what callers actually link against. */
#include "math.h"

#include <stdint.h>

float fabsf(float x) {
    return (x < 0.0f) ? -x : x;
}

/* f64.abs: clears the sign bit, so fabs(-0.0) is +0.0. */
double fabs(double x) {
    return __builtin_fabs(x);
}

float floorf(float x) {
    if (x >= 2147483648.0f || x < -2147483648.0f) {
        return x;
    }
    int i = (int)x;
    if ((float)i > x) {
        i -= 1;
    }
    return (float)i;
}

float ceilf(float x) {
    if (x >= 2147483648.0f || x < -2147483648.0f) {
        return x;
    }
    int i = (int)x;
    if ((float)i < x) {
        i += 1;
    }
    return (float)i;
}

float fmodf(float x, float y) {
    if (y == 0.0f) {
        return 0.0f;
    }
    float q = x / y;
    float qi = (q >= 0.0f) ? floorf(q) : -floorf(-q);
    return x - qi * y;
}

/* Newton-Raphson from an exponent-halved seed; accurate to within one float ulp
 * across the whole finite range (worst relative error ~7e-8).
 *
 * Seeding with x itself, as this did, spends one iteration per octave just
 * bringing the guess into range, so a fixed 12 iterations only covered
 * arguments near 1: sqrtf(1e10) answered 2.4e6 against 1e5, and sqrtf(1e-20)
 * was wrong by six orders the other way. Halving the biased exponent in the bit
 * pattern lands within a few percent for every finite x, after which four
 * iterations converge. */
float sqrtf(float x) {
    union {
        float f;
        uint32_t u;
    } bits;

    /* Written as !(x > 0) rather than x <= 0 so NaN takes this branch too. */
    if (!(x > 0.0f)) {
        return 0.0f;
    }
    bits.f = x;
    /* Shifting right halves the exponent but halves the 127 bias with it, so
     * add the missing half back: 127 << 22 == 0x1FC00000. */
    bits.u = (bits.u >> 1) + 0x1FC00000u;
    for (int i = 0; i < 4; ++i) {
        bits.f = 0.5f * (bits.f + (x / bits.f));
    }
    return bits.f;
}

/* Degree-6 Taylor polynomial for cos. cosf folds its argument into [0, pi/2]
 * before calling; the truncation error grows toward ~1e-3 at the pi/2 end. */
static float cos_poly(float x) {
    const float x2 = x * x;
    const float x4 = x2 * x2;
    const float x6 = x4 * x2;
    return 1.0f - (x2 * 0.5f) + (x4 * (1.0f / 24.0f)) - (x6 * (1.0f / 720.0f));
}

float cosf(float x) {
    /* Reduce to [0, 2pi). */
    x = fmodf(x < 0.0f ? -x : x, 6.28318530f);

    /* Determine quadrant and fold into [0, pi/2]. */
    int q;
    if (x < 1.57079632f) { /* Q1: [0, pi/2) */
        q = 0;
    } else if (x < 3.14159265f) { /* Q2: [pi/2, pi) */
        q = 1;
        x = 3.14159265f - x;
    } else if (x < 4.71238898f) { /* Q3: [pi, 3pi/2) */
        q = 2;
        x = x - 3.14159265f;
    } else { /* Q4: [3pi/2, 2pi) */
        q = 3;
        x = 6.28318530f - x;
    }

    float c = cos_poly(x);
    return (q == 1 || q == 2) ? -c : c;
}

float acosf(float x) {
    if (x >= 1.0f) {
        return 0.0f;
    }
    if (x <= -1.0f) {
        return 3.14159265f;
    }

    /* acos(x) = 2*asin(sqrt((1-x)/2)); reflect for negative x. */
    int neg = (x < 0.0f);
    if (neg) {
        x = -x;
    }

    float z = sqrtf(0.5f * (1.0f - x));
    float z2 = z * z;
    /* asin(z) via series: z*(1 + z²*(1/6 + z²*(3/40 + z²*(15/336 + z²*105/3456)))) */
    float p = z * (1.0f +
                   z2 * (0.16666667f + z2 * (0.07500000f + z2 * (0.04464286f + z2 * 0.03038194f))));
    float r = 2.0f * p;
    return neg ? 3.14159265f - r : r;
}

/* Natural log for x > 0.  Extracts the IEEE 754 exponent, reduces the mantissa
   to [1, 2), evaluates the first six terms of the ln(1 + t) series with
   t = m - 1, then adds e * ln(2).  The series converges slowly near t = 1, so
   the absolute error grows to roughly 0.08 as the mantissa approaches 2 —
   powf's fractional-exponent path inherits that error. */
static float log_pos(float x) {
    unsigned int bits;
    __builtin_memcpy(&bits, &x, 4);
    int e = (int)((bits >> 23) & 0xFFu) - 127;
    bits = (bits & 0x807FFFFFu) | 0x3F800000u; /* set exponent to 0 */
    float m;
    __builtin_memcpy(&m, &bits, 4); /* m in [1, 2) */

    /* Truncated ln(1 + t) series in Horner form. */
    float t = m - 1.0f;
    float p =
        t *
        (1.0f + t * (-0.5f + t * (0.33333334f + t * (-0.25f + t * (0.2f + t * (-0.16666667f))))));
    return p + (float)e * 0.69314718f; /* add e*ln(2) */
}

/* exp(x) via range reduction to [-ln2/2, ln2/2] and a polynomial. */
static float exp_f(float x) {
    if (x < -87.0f) {
        return 0.0f;
    }
    if (x > 88.0f) {
        return 3.4028235e+38f;
    }

    /* n = round(x / ln2); r = x - n*ln2 */
    int n = (int)(x * 1.44269504f + 0.5f); /* 1/ln2 */
    float r = x - (float)n * 0.69314718f;

    /* Polynomial for exp(r) on [-ln2/2, ln2/2]. */
    float p =
        1.0f + r * (1.0f + r * (0.5f + r * (0.16666667f + r * (0.04166667f + r * 0.00833333f))));

    /* Scale by 2^n via exponent field manipulation. */
    unsigned int bits;
    __builtin_memcpy(&bits, &p, 4);
    bits += (unsigned int)n << 23;
    __builtin_memcpy(&p, &bits, 4);
    return p;
}

float powf(float x, float y) {
    if (y == 0.0f) {
        return 1.0f;
    }
    if (x == 0.0f) {
        return 0.0f;
    }

    /* Fast path: integer exponent. */
    int yi = (int)y;
    if ((float)yi == y) {
        float base = x;
        int n = yi < 0 ? -yi : yi;
        float out = 1.0f;
        for (int i = 0; i < n; ++i) {
            out *= base;
        }
        return yi < 0 ? (out == 0.0f ? 0.0f : 1.0f / out) : out;
    }

    /* Fractional exponent: x^y = exp(y * ln(x)). */
    if (x <= 0.0f) {
        return 0.0f;
    }
    return exp_f(y * log_pos(x));
}
