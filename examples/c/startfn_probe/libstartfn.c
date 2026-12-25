/* libstartfn - the library behind tests/test_start_function.py's dlopen
 * cases: each startfn_lib_* function below becomes the wasm start function of
 * one library package (scripts/wasm_set_start.py), which startfn_dlopen.c
 * loads with dlopen while it runs.
 *
 * The library has no initialised data, so the toolchain gives it no start
 * function of its own (doc 41) and the one set after the link replaces
 * nothing. startfn_lib_ok stores a value; the constructor records what the
 * start function stored by the time it runs, so the caller sees that the
 * start function ran, and ran before the constructors. */
#include <stdint.h>

static volatile int32_t g_divisor;
static volatile int32_t g_started;
static volatile int32_t g_ctor_saw;
static volatile int32_t g_depth;
static int32_t (*volatile g_next)(int32_t);

static int32_t recurse(int32_t n) {
    g_depth = n;
    return g_next(n + 1) + 1;
}

__attribute__((export_name("startfn_lib_unreachable"))) void startfn_lib_unreachable(void) {
    __builtin_trap();
}

__attribute__((export_name("startfn_lib_divide"))) void startfn_lib_divide(void) {
    g_started = 100 / g_divisor;
}

__attribute__((export_name("startfn_lib_recurse"))) void startfn_lib_recurse(void) {
    g_next = recurse;
    g_started = recurse(0);
}

__attribute__((export_name("startfn_lib_ok"))) void startfn_lib_ok(void) {
    g_started = 841;
}

__attribute__((constructor)) static void startfn_lib_ctor(void) {
    g_ctor_saw = g_started;
}

int32_t startfn_lib_started(void) {
    return g_started;
}

int32_t startfn_lib_ctor_saw(void) {
    return g_ctor_saw;
}
