/* arch/aarch64/arch_string.h - the kernel's memset, memcpy and memmove loops
 * for aarch64 (src/kernel/libc.c).
 *
 * Each is the loop WARP emits for the matching bulk-memory instruction on
 * aarch64 (libs/warp, aarch64_backend.cpp: executeLinearMemoryFill for
 * memory.fill, emitMemcpyNoBoundsCheck for memory.copy), without the linear
 * memory bounds check: 16 bytes per iteration with one LDP/STP pair, then
 * single bytes for the remainder. WARP moves the 16 bytes through two FP/SIMD
 * D registers; the kernel is built -mgeneral-regs-only and keeps no FP/SIMD
 * state, so these move them through two X registers instead.
 *
 * The pair accesses are unaligned whenever the pointers are, which Normal
 * memory permits with SCTLR_EL1.A clear. Device memory faults on an unaligned
 * access, so none of these may be pointed at a Device-nGnRE mapping (the
 * kernel device span, EFI runtime MMIO, ECAM, MMIO windows): device registers
 * go through arch_mmio.h.
 *
 * Kept in a header of its own, free of kernel dependencies, so a host unit
 * test on an arm64 host runs the same instructions (test_arch_string_aarch64). */
#pragma once

#include <stddef.h>
#include <stdint.h>

/* Fills n bytes at dst with (uint8_t)c and returns dst. */
static inline void* arch_memset(void* dst, int c, size_t n) {
    uint8_t* d = (uint8_t*)dst;
    uint64_t v = (uint8_t)c;
    uint64_t ones;
    /* n is reduced by 16 ahead of the loop so the SUBS inside it sets N exactly
     * when fewer than 16 bytes remain; the ADD after the loop restores the
     * remainder (0..15). The byte pattern is replicated into all eight lanes
     * only when the 16-byte loop runs; STRB stores the low byte either way. */
    __asm__ volatile("subs %[n], %[n], #16\n"
                     "b.mi 2f\n"
                     "mov %[ones], #0x0101010101010101\n"
                     "mul %[v], %[v], %[ones]\n"
                     "1:\n"
                     "subs %[n], %[n], #16\n"
                     "stp %[v], %[v], [%[d]], #16\n"
                     "b.pl 1b\n"
                     "2:\n"
                     "add %[n], %[n], #16\n"
                     "cbz %[n], 4f\n"
                     "3:\n"
                     "sub %[n], %[n], #1\n"
                     "strb %w[v], [%[d]], #1\n"
                     "cbnz %[n], 3b\n"
                     "4:\n"
                     : [d] "+r"(d), [n] "+r"(n), [v] "+r"(v), [ones] "=&r"(ones)
                     :
                     : "memory", "cc");
    return dst;
}

/* Copies n bytes from src to dst, strictly forward, and returns dst. Not
 * overlap-safe: a dst inside (src, src+n) reads bytes this call already
 * wrote. */
static inline void* arch_memcpy(void* dst, const void* src, size_t n) {
    uint8_t* d = (uint8_t*)dst;
    const uint8_t* s = (const uint8_t*)src;
    uint64_t lo;
    uint64_t hi;
    __asm__ volatile("subs %[n], %[n], #16\n"
                     "b.mi 2f\n"
                     "1:\n"
                     "ldp %[lo], %[hi], [%[s]], #16\n"
                     "subs %[n], %[n], #16\n"
                     "stp %[lo], %[hi], [%[d]], #16\n"
                     "b.pl 1b\n"
                     "2:\n"
                     "add %[n], %[n], #16\n"
                     "cbz %[n], 4f\n"
                     "3:\n"
                     "ldrb %w[lo], [%[s]], #1\n"
                     "sub %[n], %[n], #1\n"
                     "strb %w[lo], [%[d]], #1\n"
                     "cbnz %[n], 3b\n"
                     "4:\n"
                     : [d] "+r"(d), [s] "+r"(s), [n] "+r"(n), [lo] "=&r"(lo), [hi] "=&r"(hi)
                     :
                     : "memory", "cc");
    return dst;
}

/* Copies n bytes from src to dst for any overlap and returns dst: forward when
 * src >= dst, backward from the ends when src < dst, so every byte is read
 * before the copy overwrites it. */
static inline void* arch_memmove(void* dst, const void* src, size_t n) {
    uint8_t* d = (uint8_t*)dst;
    const uint8_t* s = (const uint8_t*)src;
    uint64_t lo;
    uint64_t hi;
    __asm__ volatile("cmp %[s], %[d]\n"
                     "b.lo 5f\n"
                     /* Forward, as arch_memcpy. */
                     "subs %[n], %[n], #16\n"
                     "b.mi 2f\n"
                     "1:\n"
                     "ldp %[lo], %[hi], [%[s]], #16\n"
                     "subs %[n], %[n], #16\n"
                     "stp %[lo], %[hi], [%[d]], #16\n"
                     "b.pl 1b\n"
                     "2:\n"
                     "add %[n], %[n], #16\n"
                     "cbz %[n], 9f\n"
                     "3:\n"
                     "ldrb %w[lo], [%[s]], #1\n"
                     "sub %[n], %[n], #1\n"
                     "strb %w[lo], [%[d]], #1\n"
                     "cbnz %[n], 3b\n"
                     "b 9f\n"
                     /* Backward: pre-indexed from one past the last byte. */
                     "5:\n"
                     "add %[s], %[s], %[n]\n"
                     "add %[d], %[d], %[n]\n"
                     "subs %[n], %[n], #16\n"
                     "b.mi 7f\n"
                     "6:\n"
                     "ldp %[lo], %[hi], [%[s], #-16]!\n"
                     "subs %[n], %[n], #16\n"
                     "stp %[lo], %[hi], [%[d], #-16]!\n"
                     "b.pl 6b\n"
                     "7:\n"
                     "add %[n], %[n], #16\n"
                     "cbz %[n], 9f\n"
                     "8:\n"
                     "ldrb %w[lo], [%[s], #-1]!\n"
                     "sub %[n], %[n], #1\n"
                     "strb %w[lo], [%[d], #-1]!\n"
                     "cbnz %[n], 8b\n"
                     "9:\n"
                     : [d] "+r"(d), [s] "+r"(s), [n] "+r"(n), [lo] "=&r"(lo), [hi] "=&r"(hi)
                     :
                     : "memory", "cc");
    return dst;
}
