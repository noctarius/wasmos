/* trunc_sat.c - the eight saturating float-to-int conversions (WebAssembly
 * 2.0, 0xFC 0x00..0x07) over their edge values.
 *
 * Built with -mnontrapping-fptoint (examples/c/BUILD.py), so each builtin is
 * one i32/i64.trunc_sat_* opcode; the inputs are volatile, so none is folded
 * at compile time. Each line prints the operation, the input's bit pattern and
 * the result's, and tests/test_trunc_sat.py compares them with the
 * specification's values: NaN gives 0, values beyond the destination's range
 * give its nearest limit, everything else truncates toward zero. WARP and
 * wasm3 must agree. */

#include <stdint.h>

#include "stdio.h"

static volatile float g_f32[] = {
    0.0f,
    -0.0f,
    1.9f,
    -1.9f,
    -0.5f,
    2147483520.0f,
    2147483648.0f,
    -2147483648.0f,
    -2147483904.0f,
    4294967040.0f,
    4294967296.0f,
    9223371487098961920.0f,
    9223372036854775808.0f,
    18446742974197923840.0f,
    18446744073709551616.0f,
    1.0e30f,
    -1.0e30f,
};
static volatile double g_f64[] = {
    0.0,
    -0.0,
    1.9,
    -1.9,
    -0.5,
    2147483647.9,
    2147483648.0,
    -2147483648.9,
    -2147483649.0,
    4294967295.9,
    4294967296.0,
    9223372036854774784.0,
    9223372036854775808.0,
    18446744073709549568.0,
    18446744073709551616.0,
    1.0e300,
    -1.0e300,
};

static uint32_t bits32(float f) {
    union {
        float f;
        uint32_t u;
    } v = {f};
    return v.u;
}

static uint64_t bits64(double d) {
    union {
        double d;
        uint64_t u;
    } v = {d};
    return v.u;
}

static void f32_line(const char* op, float x, uint64_t result) {
    printf("[trunc-sat] %s %08x %016llx\n", op, (unsigned)bits32(x), (unsigned long long)result);
}

static void f64_line(const char* op, double x, uint64_t result) {
    printf("[trunc-sat] %s %016llx %016llx\n",
           op,
           (unsigned long long)bits64(x),
           (unsigned long long)result);
}

static void run_f32(float x) {
    f32_line("i32_s_f32", x, (uint32_t)__builtin_wasm_trunc_saturate_s_i32_f32(x));
    f32_line("i32_u_f32", x, (uint32_t)__builtin_wasm_trunc_saturate_u_i32_f32(x));
    f32_line("i64_s_f32", x, (uint64_t)__builtin_wasm_trunc_saturate_s_i64_f32(x));
    f32_line("i64_u_f32", x, (uint64_t)__builtin_wasm_trunc_saturate_u_i64_f32(x));
}

static void run_f64(double x) {
    f64_line("i32_s_f64", x, (uint32_t)__builtin_wasm_trunc_saturate_s_i32_f64(x));
    f64_line("i32_u_f64", x, (uint32_t)__builtin_wasm_trunc_saturate_u_i32_f64(x));
    f64_line("i64_s_f64", x, (uint64_t)__builtin_wasm_trunc_saturate_s_i64_f64(x));
    f64_line("i64_u_f64", x, (uint64_t)__builtin_wasm_trunc_saturate_u_i64_f64(x));
}

int main(void) {
    float inf = __builtin_inff();
    float nan = __builtin_nanf("");
    for (unsigned i = 0; i < sizeof(g_f32) / sizeof(g_f32[0]); ++i) {
        run_f32(g_f32[i]);
    }
    run_f32(inf);
    run_f32(-inf);
    run_f32(nan);
    for (unsigned i = 0; i < sizeof(g_f64) / sizeof(g_f64[0]); ++i) {
        run_f64(g_f64[i]);
    }
    run_f64((double)inf);
    run_f64(-(double)inf);
    run_f64((double)nan);
    printf("[trunc-sat] done\n");
    return 0;
}
