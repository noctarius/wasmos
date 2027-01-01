/* backtrace_x86_64.c - the unlinked return address of interrupted x86_64 code
 * (backtrace.h).
 *
 * A function compiled with frame pointers links its record with
 * `push %rbp; mov %rsp, %rbp`, and its first push is always that `push %rbp`.
 * Outside its linked range rbp is the caller's frame pointer and the stack
 * pointer says where the return address is:
 *
 *   before `push %rbp` (its first instruction, a shrink-wrapped early-exit
 *   path, the jump of a tail call after `pop %rbp`, the `ret`):
 *       [sp] is the return address;
 *   between `push %rbp` and `mov %rsp, %rbp`:
 *       [sp] is the saved rbp, equal to rbp, and [sp + 8] is the return address.
 *
 * Inside the linked range [sp] is one of the function's own words: a saved
 * register, a local, an outgoing argument, or (with nothing below the record)
 * the caller's frame pointer, which differs from rbp, the record's own address.
 * A return address is a kernel code address that a call instruction ends at,
 * which those words are not except by coincidence: a register or local holding
 * such an address would add one spurious frame, never drop one. Code without
 * frame records (assembly entry paths) is read by the same rule: wherever it
 * has pushed nothing, [sp] is its return address. */
#include "backtrace.h"

/* Length of the call instruction starting at `p`, or 0 when it is none: e8
 * rel32, or ff /2 (call r/m64) with an optional REX prefix and any ModRM
 * operand (Intel SDM Vol. 2A, 2.1 and 2.2.1, CALL). */
static uint32_t call_length(const uint8_t* p) {
    uint32_t n = 0;
    if ((p[0] & 0xf0u) == 0x40u) {
        n = 1; /* REX */
    }
    if (n == 0u && p[0] == 0xe8u) {
        return 5u;
    }
    if (p[n] != 0xffu) {
        return 0;
    }
    uint8_t modrm = p[n + 1u];
    if (((modrm >> 3) & 7u) != 2u) {
        return 0;
    }
    uint8_t mod = (uint8_t)(modrm >> 6);
    uint8_t rm = (uint8_t)(modrm & 7u);
    n += 2u;
    if (mod == 3u) {
        return n;
    }
    if (rm == 4u) {
        uint8_t sib = p[n++];
        if (mod == 0u && (sib & 7u) == 5u) {
            n += 4u; /* no base: disp32 */
        }
    } else if (mod == 0u && rm == 5u) {
        n += 4u; /* rip-relative disp32 */
    }
    if (mod == 1u) {
        n += 1u;
    } else if (mod == 2u) {
        n += 4u;
    }
    return n;
}

/* The shortest call is 2 bytes (ff d0), the longest 8 (REX, ff, ModRM, SIB,
 * disp32). */
#define CALL_LENGTH_MIN 2u
#define CALL_LENGTH_MAX 8u

/* Whether `addr` is a kernel code address that a call instruction ends at. */
static int is_return_address(uint64_t addr) {
    if (!backtrace_code_ok(addr - CALL_LENGTH_MAX) || !backtrace_code_ok(addr - 1u)) {
        return 0;
    }
    for (uint32_t len = CALL_LENGTH_MIN; len <= CALL_LENGTH_MAX; ++len) {
        if (call_length(ptr_cast(const uint8_t, addr - len)) == len) {
            return 1;
        }
    }
    return 0;
}

int arch_backtrace_unlinked_return(const backtrace_regs_t* regs, uint64_t* ret) {
    uint64_t sp = regs->sp;
    uint64_t fp = regs->fp;
    if (!backtrace_stack_ok(sp)) {
        return 0;
    }
    const uint64_t* stack = ptr_cast(uint64_t, sp);
    if (stack[0] == fp) {
        if (backtrace_stack_ok(sp + sizeof(uint64_t)) && is_return_address(stack[1])) {
            *ret = stack[1];
            return 1;
        }
        return 0;
    }
    if (is_return_address(stack[0])) {
        *ret = stack[0];
        return 1;
    }
    return 0;
}
