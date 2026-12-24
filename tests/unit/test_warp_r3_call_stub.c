/* test_warp_r3_call_stub.c - the cross-instance call stub of a dylink.0 link
 * set (arch_warp_r3_write_call_stub, src/kernel/arch/<arch>/warp_ring3_<arch>.c;
 * docs/architecture/41-dynamic-libraries.md, "WARP: One Instance per Module"),
 * executed on the build host for the host's own architecture.
 *
 * The stub is written into a page that is then made executable and called the
 * way WARP calls a V2 import, f(params, results, ctx). The export wrapper it
 * calls is a C function with the wrapper's signature, (serArgs, linMem,
 * trapCode*, results*), and the return trampoline it jumps to on a trap is a C
 * function that longjmps back into the case. Each case returns 0 to pass or
 * __LINE__ to fail (test_shuffle.h). */
#include <setjmp.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>
#include <sys/mman.h>
#include <unistd.h>

#include "arch/warp_ring3_arch.h"

#include "test_shuffle.h"

/* arch_user_enter_regs (linked in, never reached here) installs the entry
 * stack through this. */
void cpu_set_kernel_stack(uint64_t rsp0);
void cpu_set_kernel_stack(uint64_t rsp0) {
    (void)rsp0;
}

typedef void (*v2_import_t)(const uint64_t* params, uint64_t* results, void* ctx);

/* What the wrapper saw, and the trap code it reports. */
static const uint64_t* g_seen_args;
static uint8_t* g_seen_linmem;
static uint64_t* g_seen_trap;
static uint64_t* g_seen_results;
static uint64_t g_trap_code;

static void wrapper(const uint64_t* ser_args, uint8_t* linmem, uint64_t* trap_code,
                    uint64_t* results) {
    g_seen_args = ser_args;
    g_seen_linmem = linmem;
    g_seen_trap = trap_code;
    g_seen_results = results;
    results[0] = ser_args[0] + ser_args[1];
    *trap_code = g_trap_code;
}

static jmp_buf g_trapped;
static uint64_t g_trap_slot;

static void return_trampoline(void) {
    longjmp(g_trapped, 1);
}

static uint8_t g_linmem[16];

/* A stub for `wrapper`, executable; NULL when the host refuses the mapping. */
static v2_import_t make_stub(void) {
    size_t page = (size_t)getpagesize();
    uint8_t* code = mmap(NULL, page, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANON, -1, 0);
    if (code == MAP_FAILED) {
        return NULL;
    }
    memset(code, 0, page);
    arch_warp_r3_write_call_stub(code,
                                 (uint64_t)(uintptr_t)wrapper,
                                 (uint64_t)(uintptr_t)g_linmem,
                                 (uint64_t)(uintptr_t)&g_trap_slot,
                                 (uint64_t)(uintptr_t)return_trampoline);
    if (mprotect(code, page, PROT_READ | PROT_EXEC) != 0) {
        return NULL;
    }
    __builtin___clear_cache((char*)code, (char*)code + WARP_R3_CALL_STUB_BYTES);
    return (v2_import_t)(uintptr_t)code;
}

/* The stub passes the caller's argument slots, the target's linear memory, a
 * zeroed trap slot and the caller's result slots to the wrapper, and returns
 * when the wrapper reports no trap. */
static int test_the_stub_calls_the_wrapper_with_the_target_instance(void) {
    v2_import_t stub = make_stub();
    if (!stub) {
        return __LINE__;
    }
    uint64_t params[2] = {40, 2};
    uint64_t results[1] = {0};
    g_trap_code = 0;
    g_trap_slot = 0;
    stub(params, results, (void*)0x1234);
    if (g_seen_args != params || g_seen_linmem != g_linmem || g_seen_results != results) {
        return __LINE__;
    }
    if (g_seen_trap == NULL || results[0] != 42 || g_trap_slot != 0) {
        return __LINE__;
    }
    /* Twice: the stub leaves the stack as it found it. */
    params[0] = 1;
    stub(params, results, NULL);
    return results[0] == 3 ? 0 : __LINE__;
}

/* A trap in the target ends the call: the code lands in the outermost frame's
 * trap slot and the stub leaves through the return trampoline. */
static int test_a_trap_in_the_target_leaves_through_the_return_trampoline(void) {
    v2_import_t stub = make_stub();
    if (!stub) {
        return __LINE__;
    }
    uint64_t params[2] = {1, 2};
    uint64_t results[1] = {0};
    g_trap_code = 7;
    g_trap_slot = 0;
    if (setjmp(g_trapped) == 0) {
        stub(params, results, NULL);
        return __LINE__; /* returned instead of leaving */
    }
    return g_trap_slot == 7 ? 0 : __LINE__;
}

int main(void) {
    static const wasmos_test_case_t cases[] = {
        WASMOS_TEST_CASE(test_the_stub_calls_the_wrapper_with_the_target_instance),
        WASMOS_TEST_CASE(test_a_trap_in_the_target_leaves_through_the_return_trampoline),
    };
    return wasmos_test_run_all(cases, (int)(sizeof(cases) / sizeof(cases[0])));
}
