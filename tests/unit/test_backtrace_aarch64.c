/* Host unit test for the backtrace of interrupted kernel code with the aarch64
 * unlinked-return rule (src/kernel/backtrace.c,
 * src/kernel/arch/aarch64/backtrace_aarch64.c).
 *
 * A fake kernel image (g_text) of 4-byte instructions holds three functions of
 * FUNCTION_WORDS words each: the outermost function, the interrupted function's
 * caller, and the interrupted function. Calls (BL, BLR) in them end
 * at the return addresses. A fake stack (g_stack) holds the frame records. The
 * screens backtrace.h asks the kernel for accept exactly those arrays, and
 * backtrace_function_start names the function of a g_text word by its block.
 * The rule under test is aarch64's whatever the host is: it reads words and the
 * values handed in, never registers.
 *
 * Each case returns 0 to pass or __LINE__ to fail (test_shuffle.h). */
#include "backtrace.h"

#include <stdint.h>
#include <stdio.h>
#include <string.h>

#include "test_shuffle.h"

#define FUNCTION_WORDS 16u
#define FN_OUTER 0u
#define FN_CALLER 1u
#define FN_INTERRUPTED 2u

#define INSN_BRK 0xd4200000u     /* BRK #0: no call */
#define INSN_BL 0x94000010u      /* BL .+0x40 */
#define INSN_BL_BACK 0x97fffff0u /* BL .-0x40 */
#define INSN_BLR_X8 0xd63f0100u  /* BLR x8 */

static uint32_t g_text[3u * FUNCTION_WORDS];
static uint64_t g_stack[32];

int backtrace_stack_ok(uint64_t addr) {
    uint64_t lo = (uint64_t)(uintptr_t)&g_stack[0];
    uint64_t hi = (uint64_t)(uintptr_t)&g_stack[32];
    return (addr & 7u) == 0u && addr >= lo && addr + sizeof(uint64_t) <= hi;
}

int backtrace_code_ok(uint64_t addr) {
    uint64_t lo = (uint64_t)(uintptr_t)&g_text[0];
    return addr >= lo && addr < lo + sizeof(g_text);
}

int backtrace_function_start(uint64_t addr, uint64_t* start) {
    if (!backtrace_code_ok(addr)) {
        return 0;
    }
    uint64_t lo = (uint64_t)(uintptr_t)&g_text[0];
    uint64_t block = FUNCTION_WORDS * sizeof(uint32_t);
    *start = lo + ((addr - lo) / block) * block;
    return 1;
}

/* The address of word `index` of function `fn`. */
static uint64_t text_at(uint32_t fn, uint32_t index) {
    return (uint64_t)(uintptr_t)&g_text[fn * FUNCTION_WORDS + index];
}

static uint64_t stack_at(uint32_t index) {
    return (uint64_t)(uintptr_t)&g_stack[index];
}

/* Writes `insn` at word `index` of function `fn`; returns the address after
 * it, the return address when it is a call. */
static uint64_t put_insn(uint32_t fn, uint32_t index, uint32_t insn) {
    g_text[fn * FUNCTION_WORDS + index] = insn;
    return text_at(fn, index + 1u);
}

static uint64_t g_ret_outer;  /* into the outermost function (idle_entry) */
static uint64_t g_ret_caller; /* into the interrupted function's caller */
static uint64_t g_ret_own;    /* into the interrupted function, after its own call */

/* The chain the interrupted function's caller left: its record at
 * g_stack[12] returns into the outer function, whose record at g_stack[20]
 * is a thread's first (it links to 0). Returns the caller's frame pointer. */
static uint64_t reset_caller_chain(void) {
    for (uint32_t i = 0; i < sizeof(g_text) / sizeof(g_text[0]); ++i) {
        g_text[i] = INSN_BRK;
    }
    memset(g_stack, 0, sizeof(g_stack));
    g_ret_outer = put_insn(FN_OUTER, 4, INSN_BL);
    g_ret_caller = put_insn(FN_CALLER, 4, INSN_BL);
    g_ret_own = put_insn(FN_INTERRUPTED, 6, INSN_BL_BACK);
    g_stack[12] = stack_at(20);
    g_stack[13] = g_ret_outer;
    return stack_at(12);
}

static uint32_t walk(uint64_t pc, uint64_t fp, uint64_t lr, uint64_t* ret, uint32_t max) {
    backtrace_regs_t regs = {.pc = pc, .sp = stack_at(4), .fp = fp, .lr = lr};
    return backtrace_interrupted(&regs, ret, max);
}

/* Passes when the walk named exactly the caller, then the outer function. */
static int named_caller_then_outer(uint32_t n, const uint64_t* ret) {
    if (n != 2u || ret[0] != g_ret_caller || ret[1] != g_ret_outer) {
        fprintf(stderr,
                "  frames=%u ret[0]=%llx, expected the caller then the outer function\n",
                n,
                n ? (unsigned long long)ret[0] : 0ull);
        return 0;
    }
    return 1;
}

/* Regression: #1310 -- a diagnosis FIQ or panic stop that lands in a leaf
 * function (diag_cpus_answered_round, which kernel_boot_diag_spin_test_idle's
 * masked spin calls in a loop, links no record), before a prologue's
 * `mov x29, sp`, after an epilogue's `ldp x29, x30`, or in a function reached
 * by a tail call (which runs with the jumping function's LR and x29), found x29
 * still holding the caller's frame: the walk started at the caller's caller and
 * the caller never appeared. Its return address is in LR. */
static int test_a_function_without_its_record_names_its_caller_from_lr(void) {
    uint64_t fp = reset_caller_chain();
    uint64_t ret[8];
    uint32_t n = walk(text_at(FN_INTERRUPTED, 2), fp, g_ret_caller, ret, 8);
    return named_caller_then_outer(n, ret) ? 0 : __LINE__;
}

/* A caller whose last instruction is a call to a noreturn function has its
 * return address at the first byte of the next function, here the interrupted
 * one itself (a halt loop placed after its caller): the call is named by its
 * own address, in the caller, so LR is still taken. */
static int test_a_return_address_past_the_callers_end_names_the_caller(void) {
    uint64_t fp = reset_caller_chain();
    g_ret_caller = put_insn(FN_CALLER, FUNCTION_WORDS - 1u, INSN_BL);
    uint64_t ret[8];
    uint32_t n = walk(text_at(FN_INTERRUPTED, 1), fp, g_ret_caller, ret, 8);
    return named_caller_then_outer(n, ret) ? 0 : __LINE__;
}

/* A leaf called from a thread's first function, whose x29 is 0: the chain is
 * unreadable, and LR alone names the caller. */
static int test_lr_is_taken_when_the_chain_is_unreadable(void) {
    reset_caller_chain();
    uint64_t ret[8];
    uint32_t n = walk(text_at(FN_INTERRUPTED, 2), 0u, g_ret_caller, ret, 8);
    if (n != 1u || ret[0] != g_ret_caller) {
        fprintf(stderr, "  frames=%u\n", n);
        return __LINE__;
    }
    return 0;
}

/* A function that has linked its record but made no call yet still holds its
 * return address in LR: the record already names the caller, once. */
static int test_a_linked_record_holding_lr_adds_nothing(void) {
    uint64_t caller_fp = reset_caller_chain();
    g_stack[8] = caller_fp;
    g_stack[9] = g_ret_caller;
    uint64_t ret[8];
    uint32_t n = walk(text_at(FN_INTERRUPTED, 3), stack_at(8), g_ret_caller, ret, 8);
    return named_caller_then_outer(n, ret) ? 0 : __LINE__;
}

/* After a call of its own returned, LR points into the interrupted function
 * itself: not a caller. */
static int test_the_functions_own_call_returning_is_not_a_caller(void) {
    uint64_t caller_fp = reset_caller_chain();
    g_stack[8] = caller_fp;
    g_stack[9] = g_ret_caller;
    uint64_t ret[8];
    uint32_t n = walk(text_at(FN_INTERRUPTED, 9), stack_at(8), g_ret_own, ret, 8);
    return named_caller_then_outer(n, ret) ? 0 : __LINE__;
}

/* The caller interrupted just after its callee returned has LR pointing into
 * itself and its own record at x29: the walk names its caller only. */
static int test_a_caller_interrupted_after_the_return_adds_nothing(void) {
    uint64_t fp = reset_caller_chain();
    uint64_t ret[8];
    uint32_t n = walk(g_ret_caller, fp, g_ret_caller, ret, 8);
    if (n != 1u || ret[0] != g_ret_outer) {
        fprintf(stderr, "  frames=%u ret[0]=%llx\n", n, (unsigned long long)ret[0]);
        return __LINE__;
    }
    return 0;
}

/* LR that no call precedes (a value the allocator keeps in a saved x30), that
 * is misaligned, or that lies outside the image is not a return address. */
static int test_lr_that_is_no_return_address_is_not_taken(void) {
    uint64_t fp = reset_caller_chain();
    const uint64_t not_returns[] = {
        text_at(FN_CALLER, 8), /* a BRK precedes it */
        g_ret_caller + 2u,     /* misaligned */
        0xffffff8040400000ull, /* outside the image */
        0x0000000000001234ull, /* a small integer */
    };
    for (uint32_t i = 0; i < sizeof(not_returns) / sizeof(not_returns[0]); ++i) {
        uint64_t ret[8];
        uint32_t n = walk(text_at(FN_INTERRUPTED, 2), fp, not_returns[i], ret, 8);
        if (n != 1u || ret[0] != g_ret_outer) {
            fprintf(stderr, "  value %u: frames=%u\n", i, n);
            return __LINE__;
        }
    }
    return 0;
}

/* An indirect call (BLR) ends at a return address as a direct one does. */
static int test_an_indirect_call_is_recognized(void) {
    uint64_t fp = reset_caller_chain();
    g_ret_caller = put_insn(FN_CALLER, 10, INSN_BLR_X8);
    uint64_t ret[8];
    uint32_t n = walk(text_at(FN_INTERRUPTED, 2), fp, g_ret_caller, ret, 8);
    return named_caller_then_outer(n, ret) ? 0 : __LINE__;
}

/* A pc outside the kernel image has no function to compare with: LR is not
 * taken, and the walk from x29 still runs. */
static int test_a_pc_outside_the_image_takes_no_lr(void) {
    uint64_t fp = reset_caller_chain();
    uint64_t ret[8];
    uint32_t n = walk(0xffff800000001000ull, fp, g_ret_caller, ret, 8);
    if (n != 1u || ret[0] != g_ret_outer) {
        return __LINE__;
    }
    return 0;
}

/* The bound holds with LR counted in it. */
static int test_the_bound_counts_lr(void) {
    uint64_t fp = reset_caller_chain();
    uint64_t ret[1];
    if (walk(text_at(FN_INTERRUPTED, 2), fp, g_ret_caller, ret, 1) != 1u ||
        ret[0] != g_ret_caller) {
        return __LINE__;
    }
    if (walk(text_at(FN_INTERRUPTED, 2), fp, g_ret_caller, ret, 0) != 0u) {
        return __LINE__;
    }
    return 0;
}

int main(void) {
    static const wasmos_test_case_t cases[] = {
        WASMOS_TEST_CASE(test_a_function_without_its_record_names_its_caller_from_lr),
        WASMOS_TEST_CASE(test_a_return_address_past_the_callers_end_names_the_caller),
        WASMOS_TEST_CASE(test_lr_is_taken_when_the_chain_is_unreadable),
        WASMOS_TEST_CASE(test_a_linked_record_holding_lr_adds_nothing),
        WASMOS_TEST_CASE(test_the_functions_own_call_returning_is_not_a_caller),
        WASMOS_TEST_CASE(test_a_caller_interrupted_after_the_return_adds_nothing),
        WASMOS_TEST_CASE(test_lr_that_is_no_return_address_is_not_taken),
        WASMOS_TEST_CASE(test_an_indirect_call_is_recognized),
        WASMOS_TEST_CASE(test_a_pc_outside_the_image_takes_no_lr),
        WASMOS_TEST_CASE(test_the_bound_counts_lr),
    };
    if (wasmos_test_run_all(cases, (int)(sizeof(cases) / sizeof(cases[0]))) != 0) {
        return 1;
    }
    printf("test_backtrace_aarch64: ok\n");
    return 0;
}
