/* wasm_fp.c - the math functions WebAssembly computes in one instruction.
 *
 * f32/f64 sqrt, floor, ceil, trunc, nearest, abs and copysign are IEEE-exact by
 * the WebAssembly core spec (round-to-nearest-even for nearest, which is rint
 * in the default rounding mode), so libc.a takes these from the instructions
 * rather than from openlibm's portable C (scripts/buildgen/openlibm_sources.py,
 * WASM_INSTRUCTIONS). The elementwise builtins lower to the instruction under
 * every flag set; the plain builtins may lower to a call to the function being
 * defined. wasm32 only: the native font service builds openlibm's. */
#include <math.h>

double sqrt(double x) {
    return __builtin_elementwise_sqrt(x);
}
float sqrtf(float x) {
    return __builtin_elementwise_sqrt(x);
}
double floor(double x) {
    return __builtin_elementwise_floor(x);
}
float floorf(float x) {
    return __builtin_elementwise_floor(x);
}
double ceil(double x) {
    return __builtin_elementwise_ceil(x);
}
float ceilf(float x) {
    return __builtin_elementwise_ceil(x);
}
double trunc(double x) {
    return __builtin_elementwise_trunc(x);
}
float truncf(float x) {
    return __builtin_elementwise_trunc(x);
}
double rint(double x) {
    return __builtin_elementwise_rint(x);
}
float rintf(float x) {
    return __builtin_elementwise_rint(x);
}
double fabs(double x) {
    return __builtin_elementwise_abs(x);
}
float fabsf(float x) {
    return __builtin_elementwise_abs(x);
}
double copysign(double x, double y) {
    return __builtin_elementwise_copysign(x, y);
}
float copysignf(float x, float y) {
    return __builtin_elementwise_copysign(x, y);
}
