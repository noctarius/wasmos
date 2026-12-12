/* powf.c - powf through openlibm's double pow.
 *
 * openlibm's e_powf mixes NaN payloads in long double (math_private.h nan_mix),
 * which wasm32 makes binary128: every powf would then need compiler-rt's
 * soft-float add and conversions, which no wasm32 guest links. The double pow is
 * correctly rounded to within an ulp of double, so rounding its result to float
 * once is at least as accurate as e_powf, and NaNs, infinities and signed zeros
 * pass through pow as Annex F requires. */
#include <math.h>

float powf(float x, float y) {
    return (float)pow((double)x, (double)y);
}
