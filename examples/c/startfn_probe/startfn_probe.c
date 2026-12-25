/* startfn_probe - the module behind tests/test_start_function.py: each
 * function below becomes the wasm start function of one package
 * (scripts/wasm_set_start.py names it in a start section after the link), so
 * the guest's own code runs before its entry, as the start function of an
 * untrusted module does.
 *
 * startfn_unreachable executes `unreachable`, startfn_divide an i32.div_s by
 * zero, and startfn_recurse recurses until the stack runs out; each must end
 * the process and nothing else. startfn_ok stores a value the entry prints, so
 * a start function that runs is seen to have run, before the entry and in the
 * module's own memory. The operands are volatile, so none of it is folded at
 * compile time. */
#include <stdint.h>

#include "stdio.h"

static volatile int32_t g_divisor;
static volatile int32_t g_started;
static volatile int32_t g_depth;

/* Calls itself until the native stack runs out: a direct call, which needs no
 * table entry or relocation, so it runs the same before a link set's
 * relocations as after. Nothing lives on the shadow stack in linear memory,
 * so it is the native stack the recursion exhausts; the volatile read after
 * the call keeps the call out of tail position, so the compiler cannot turn
 * it into a loop. */
static int32_t recurse(int32_t n) {
    g_depth = n;
    if (n < 0) {
        return 0;
    }
    return recurse(n + 1) + g_depth;
}

__attribute__((export_name("startfn_unreachable"))) void startfn_unreachable(void) {
    __builtin_trap();
}

__attribute__((export_name("startfn_divide"))) void startfn_divide(void) {
    g_started = 100 / g_divisor;
}

__attribute__((export_name("startfn_recurse"))) void startfn_recurse(void) {
    g_started = recurse(0);
}

__attribute__((export_name("startfn_ok"))) void startfn_ok(void) {
    g_started = 841;
}

int main(void) {
    printf("[startfn] entry ran, start stored %d\n", (int)g_started);
    return 0;
}
