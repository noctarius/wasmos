/* Host unit test for the backtrace of interrupted kernel code
 * (src/kernel/backtrace.c with the x86_64 unlinked-return rule,
 * src/kernel/arch/x86_64/backtrace_x86_64.c).
 *
 * A fake kernel image (g_text) holds call instructions whose ends are the
 * return addresses, and a fake stack (g_stack) holds the frame records and the
 * words an interrupted function leaves at its stack pointer. The screens
 * backtrace.h asks the kernel for accept exactly those two arrays. The rule
 * under test is x86_64's whatever the host is: it reads bytes and words, never
 * registers.
 *
 * Each case returns 0 to pass or __LINE__ to fail (test_shuffle.h). */
#include "backtrace.h"

#include <stdint.h>
#include <stdio.h>
#include <string.h>

#include "test_shuffle.h"

/* The fake kernel image. 0xcc (int3) fills it, so no call instruction ends at an
 * address unless a case writes one there. */
static uint8_t g_text[256];
/* The fake stack; frame records and saved words are 8-byte aligned. */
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

static uint64_t text_at(uint32_t offset) {
    return (uint64_t)(uintptr_t)&g_text[offset];
}

static uint64_t stack_at(uint32_t index) {
    return (uint64_t)(uintptr_t)&g_stack[index];
}

/* Writes `len` bytes of one instruction at `offset`; returns the address
 * after it, the return address when it is a call. */
static uint64_t put_insn(uint32_t offset, const uint8_t* bytes, uint32_t len) {
    memcpy(&g_text[offset], bytes, len);
    return text_at(offset + len);
}

/* A direct call (e8 rel32) at `offset`; returns its return address. */
static uint64_t put_call(uint32_t offset) {
    static const uint8_t call[] = {0xe8, 0x12, 0x34, 0x56, 0x78};
    return put_insn(offset, call, sizeof(call));
}

/* The walk from stack pointer `sp` and frame pointer `fp`; x86_64 carries no
 * link register and its rule reads no pc. */
static uint32_t walk(uint64_t sp, uint64_t fp, uint64_t* ret, uint32_t max) {
    backtrace_regs_t regs = {.pc = 0, .sp = sp, .fp = fp, .lr = 0};
    return backtrace_interrupted(&regs, ret, max);
}

static uint64_t g_ret_outer;  /* into the outermost function (idle_entry) */
static uint64_t g_ret_caller; /* into the interrupted function's caller */

/* The chain the interrupted function's caller left: its record at
 * g_stack[12] returns into the outer function, whose record at g_stack[20]
 * is a thread's first (it links to 0). Returns the caller's frame pointer. */
static uint64_t reset_caller_chain(void) {
    memset(g_text, 0xcc, sizeof(g_text));
    memset(g_stack, 0, sizeof(g_stack));
    g_ret_outer = put_call(0);
    g_ret_caller = put_call(16);
    g_stack[12] = stack_at(20);
    g_stack[13] = g_ret_outer;
    return stack_at(12);
}

/* Regression: #1308 -- a diagnosis NMI on the first instruction of
 * arch_spin_masked_poll (before `push %rbp`), or on the `cmp; ja` that
 * tlb_shootdown_poll runs before linking its record, found rbp still holding
 * the caller's frame: the walk started at idle_entry and the spinning function
 * never appeared, so test_diag_dump timed out waiting for its name. The return
 * address at [sp] is the missing frame. */
static int test_before_the_prologue_the_caller_comes_from_the_stack(void) {
    uint64_t fp = reset_caller_chain();
    g_stack[8] = g_ret_caller; /* the call's return address, nothing pushed */
    uint64_t ret[8];
    uint32_t n = walk(stack_at(8), fp, ret, 8);
    if (n != 2u) {
        fprintf(stderr, "  frames=%u, expected the caller then the outer function\n", n);
        return __LINE__;
    }
    if (ret[0] != g_ret_caller || ret[1] != g_ret_outer) {
        return __LINE__;
    }
    return 0;
}

/* Regression: #1308 -- between `push %rbp` and `mov %rsp, %rbp` the word at sp
 * is the saved frame pointer, equal to rbp, and the return address is the word
 * above it. */
static int test_between_push_and_mov_the_caller_is_above_the_saved_rbp(void) {
    uint64_t fp = reset_caller_chain();
    g_stack[7] = fp;
    g_stack[8] = g_ret_caller;
    uint64_t ret[8];
    uint32_t n = walk(stack_at(7), fp, ret, 8);
    if (n != 2u || ret[0] != g_ret_caller || ret[1] != g_ret_outer) {
        fprintf(stderr, "  frames=%u ret[0]=%llx\n", n, (unsigned long long)ret[0]);
        return __LINE__;
    }
    return 0;
}

/* A function with its record linked is walked from rbp alone: saved
 * registers at sp are not taken for return addresses. */
static int test_a_linked_record_adds_nothing(void) {
    reset_caller_chain();
    g_stack[8] = stack_at(12); /* the callee's record */
    g_stack[9] = g_ret_caller;
    g_stack[6] = 0x1234u; /* saved rbx */
    g_stack[7] = 0xffffffff80001000ull;
    uint64_t ret[8];
    uint32_t n = walk(stack_at(6), stack_at(8), ret, 8);
    if (n != 2u || ret[0] != g_ret_caller || ret[1] != g_ret_outer) {
        return __LINE__;
    }
    return 0;
}

/* With nothing below its record, sp is rbp: the word at sp is the caller's
 * frame pointer (not rbp) and the return address above it is the record's own,
 * which the walk reports once, not twice. */
static int test_a_record_at_sp_is_not_reported_twice(void) {
    reset_caller_chain();
    g_stack[8] = stack_at(12);
    g_stack[9] = g_ret_caller;
    uint64_t ret[8];
    uint32_t n = walk(stack_at(8), stack_at(8), ret, 8);
    if (n != 2u || ret[0] != g_ret_caller || ret[1] != g_ret_outer) {
        return __LINE__;
    }
    return 0;
}

/* A kernel code address that no call instruction precedes (a function pointer
 * a linked function keeps in a saved register) is not a return address. */
static int test_a_code_address_no_call_precedes_is_not_a_return(void) {
    reset_caller_chain();
    static const uint8_t prologue[] = {0x55, 0x48, 0x89, 0xe5};
    put_insn(64, prologue, sizeof(prologue));
    g_stack[8] = stack_at(12);
    g_stack[9] = g_ret_caller;
    g_stack[7] = text_at(64); /* the function's entry */
    uint64_t ret[8];
    uint32_t n = walk(stack_at(7), stack_at(8), ret, 8);
    if (n != 2u || ret[0] != g_ret_caller) {
        return __LINE__;
    }
    return 0;
}

/* Every encoding of `call` the x86_64 kernel image contains (llvm-objdump of
 * kernel.elf: e8 rel32 and ff /2 with a register, a base plus disp8 or disp32,
 * a SIB byte, or rip-relative disp32, with or without REX.B) marks the address
 * after it as a return address. */
static int test_every_call_encoding_is_recognized(void) {
    static const uint8_t forms[][8] = {
        {2, 0xff, 0xd0},                               /* call *%rax         */
        {2, 0xff, 0x13},                               /* call *(%rbx)       */
        {3, 0x41, 0xff, 0xd7},                         /* call *%r15         */
        {3, 0xff, 0x50, 0x18},                         /* call *0x18(%rax)   */
        {4, 0x41, 0xff, 0x56, 0x08},                   /* call *0x8(%r14)    */
        {4, 0xff, 0x54, 0x24, 0x08},                   /* call *0x8(%rsp)    */
        {6, 0xff, 0x15, 0x10, 0x20, 0x30, 0x40},       /* call *x(%rip)      */
        {6, 0xff, 0x90, 0x00, 0x01, 0x00, 0x00},       /* call *0x100(%rax)  */
        {7, 0xff, 0x14, 0xc5, 0x00, 0x10, 0x00, 0x80}, /* call *x(,%rax,8)   */
    };
    for (uint32_t i = 0; i < sizeof(forms) / sizeof(forms[0]); ++i) {
        uint64_t fp = reset_caller_chain();
        uint64_t ra = put_insn(96, &forms[i][1], forms[i][0]);
        g_stack[8] = ra;
        uint64_t ret[8];
        uint32_t n = walk(stack_at(8), fp, ret, 8);
        if (n != 2u || ret[0] != ra) {
            fprintf(stderr, "  form %u (%u bytes): frames=%u\n", i, forms[i][0], n);
            return __LINE__;
        }
    }
    return 0;
}

/* A stack pointer outside readable memory is not dereferenced, and the walk
 * from rbp still runs. */
static int test_an_unreadable_stack_pointer_is_not_read(void) {
    uint64_t fp = reset_caller_chain();
    uint64_t ret[8];
    uint32_t n = walk(stack_at(8) + 4u, fp, ret, 8);
    if (n != 1u || ret[0] != g_ret_outer) {
        return __LINE__;
    }
    n = walk(0x1000u, fp, ret, 8);
    if (n != 1u || ret[0] != g_ret_outer) {
        return __LINE__;
    }
    return 0;
}

/* The bound holds with the stack's return address counted in it. */
static int test_the_bound_counts_the_unlinked_return(void) {
    uint64_t fp = reset_caller_chain();
    g_stack[8] = g_ret_caller;
    uint64_t ret[1];
    if (walk(stack_at(8), fp, ret, 1) != 1u || ret[0] != g_ret_caller) {
        return __LINE__;
    }
    if (walk(stack_at(8), fp, ret, 0) != 0u) {
        return __LINE__;
    }
    return 0;
}

int main(void) {
    static const wasmos_test_case_t cases[] = {
        WASMOS_TEST_CASE(test_before_the_prologue_the_caller_comes_from_the_stack),
        WASMOS_TEST_CASE(test_between_push_and_mov_the_caller_is_above_the_saved_rbp),
        WASMOS_TEST_CASE(test_a_linked_record_adds_nothing),
        WASMOS_TEST_CASE(test_a_record_at_sp_is_not_reported_twice),
        WASMOS_TEST_CASE(test_a_code_address_no_call_precedes_is_not_a_return),
        WASMOS_TEST_CASE(test_every_call_encoding_is_recognized),
        WASMOS_TEST_CASE(test_an_unreadable_stack_pointer_is_not_read),
        WASMOS_TEST_CASE(test_the_bound_counts_the_unlinked_return),
    };
    if (wasmos_test_run_all(cases, (int)(sizeof(cases) / sizeof(cases[0]))) != 0) {
        return 1;
    }
    printf("test_backtrace: ok\n");
    return 0;
}
