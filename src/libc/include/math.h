/* math.h - the C99 math functions guests use, from openlibm.
 *
 * libc.a carries openlibm (libs/openlibm, FreeBSD msun lineage), one object per
 * function: a module links exactly the functions it calls. Accuracy is
 * openlibm's -- within an ulp or so across the whole domain, with NaN,
 * infinities and signed zeros as C99 Annex F describes -- but the floating-point
 * environment is not: nothing sets errno, and the exception flags are whatever
 * the wasm instructions leave (wasm has none).
 *
 * This header declares exactly the functions src/libc/BUILD.py builds
 * (scripts/buildgen/openlibm_sources.py, plus src/libc/src/wasm_fp.c and powf.c);
 * a function missing here is missing from libc.a. */
#ifndef WASMOS_LIBC_MATH_H
#define WASMOS_LIBC_MATH_H

#define HUGE_VAL __builtin_huge_val()
#define HUGE_VALF __builtin_huge_valf()
#define INFINITY __builtin_inff()
#define NAN __builtin_nanf("")

/* C99 7.12.3: classification, for an argument of any floating type. */
#define isnan(x) __builtin_isnan(x)
#define isinf(x) __builtin_isinf(x)
#define isfinite(x) __builtin_isfinite(x)
#define signbit(x) __builtin_signbit(x)

#define M_PI 3.14159265358979323846
#define M_PI_2 1.57079632679489661923
#define M_E 2.7182818284590452354
#define M_LN2 0.69314718055994530942
#define M_SQRT2 1.41421356237309504880

#ifdef __cplusplus
extern "C" {
#endif

double sin(double x);
double cos(double x);
double tan(double x);
double asin(double x);
double acos(double x);
double atan(double x);
double atan2(double y, double x);
double exp(double x);
double log(double x);
double log10(double x);
double log2(double x);
double pow(double x, double y);
double sqrt(double x);
double hypot(double x, double y);
double floor(double x);
double ceil(double x);
double round(double x);
double trunc(double x);
double rint(double x);
double fmod(double x, double y);
double fabs(double x);
double scalbn(double x, int n);
double ldexp(double x, int n);
double copysign(double x, double y);
double frexp(double x, int* exp);

float sinf(float x);
float cosf(float x);
float tanf(float x);
float asinf(float x);
float acosf(float x);
float atanf(float x);
float atan2f(float y, float x);
float expf(float x);
float logf(float x);
float log10f(float x);
float log2f(float x);
float powf(float x, float y);
float sqrtf(float x);
float hypotf(float x, float y);
float floorf(float x);
float ceilf(float x);
float roundf(float x);
float truncf(float x);
float rintf(float x);
float fmodf(float x, float y);
float fabsf(float x);
float scalbnf(float x, int n);
float ldexpf(float x, int n);
float copysignf(float x, float y);
float frexpf(float x, int* exp);

#ifdef __cplusplus
}
#endif

#endif
