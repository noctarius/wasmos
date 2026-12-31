/* mem.c - memcpy, memmove, memset and memcmp (string.h): the memory functions
 * of libc, and of every native payload, which links no C library and compiles
 * this file into its bridge runtime (native_payload in
 * scripts/buildgen/wasmos_rules.py; docs/architecture/41-dynamic-libraries.md).
 *
 * A wasm build with the bulk-memory feature (__wasm_bulk_memory__) implements
 * memcpy, memmove and memset as one memory.copy or memory.fill instruction
 * each (WebAssembly 2.0, 4.4.7 "Memory Instructions"), which the runtime
 * compiles to its own copy loop; memory.copy is defined for overlapping ranges,
 * so it serves memmove as well. A variable-length __builtin_memcpy,
 * __builtin_memmove or __builtin_memset lowers to that instruction there and
 * never to a call.
 *
 * Every other build -- a native payload's -mgeneral-regs-only, or wasm without
 * bulk memory -- uses the loops below, which move eight bytes at a time through
 * a uint64_t in the general-purpose registers. There a variable-length builtin
 * would become a call to memcpy itself, so the file is built with
 * -fno-builtin, which also keeps the compiler from turning the loops back into
 * such calls; the eight-byte __builtin_memcpy is a single load or store.
 * Nothing here calls a function outside this file.
 *
 * A null destination or source returns without touching memory on both paths.
 * Address 0 is ordinary linear memory in wasm, so a memory.copy or
 * memory.fill at 0 would write there without trapping. */
#include "string.h"

#include <stdint.h>

#if defined(__wasm__) && WASMOS_TRACE_MEM
/* With the copy trace (WASMOS_TRACE_MEM), this file defines the untraced
 * functions under these names and mem_trace.c the public ones, which time each
 * call around them. A call from one function here to another (memmove's
 * forward case) reaches the untraced function, so trace spans never nest. */
#define memcpy wasmos_untraced_memcpy
#define memmove wasmos_untraced_memmove
#define memset wasmos_untraced_memset
void* memcpy(void* dest, const void* src, size_t count);
void* memmove(void* dest, const void* src, size_t count);
void* memset(void* dest, int value, size_t count);
#endif

#if defined(__wasm_bulk_memory__)

void* memcpy(void* dest, const void* src, size_t count) {
    if (!dest || !src) {
        return dest;
    }
    return __builtin_memcpy(dest, src, count);
}

void* memmove(void* dest, const void* src, size_t count) {
    if (!dest || !src) {
        return dest;
    }
    return __builtin_memmove(dest, src, count);
}

void* memset(void* dest, int value, size_t count) {
    if (!dest) {
        return dest;
    }
    return __builtin_memset(dest, value, count);
}

#else

/* Copies 8 bytes, at any alignment, through one 64-bit load and store. */
static inline void copy8(unsigned char* out, const unsigned char* in) {
    uint64_t v;
    __builtin_memcpy(&v, in, sizeof(v));
    __builtin_memcpy(out, &v, sizeof(v));
}

void* memcpy(void* dest, const void* src, size_t count) {
    unsigned char* out = (unsigned char*)dest;
    const unsigned char* in = (const unsigned char*)src;

    if (!dest || !src) {
        return dest;
    }
    while (count >= 32) {
        copy8(out, in);
        copy8(out + 8, in + 8);
        copy8(out + 16, in + 16);
        copy8(out + 24, in + 24);
        out += 32;
        in += 32;
        count -= 32;
    }
    while (count >= 8) {
        copy8(out, in);
        out += 8;
        in += 8;
        count -= 8;
    }
    while (count > 0) {
        *out++ = *in++;
        count--;
    }
    return dest;
}

void* memmove(void* dest, const void* src, size_t count) {
    unsigned char* out = (unsigned char*)dest;
    const unsigned char* in = (const unsigned char*)src;

    if (!dest || !src || dest == src || count == 0) {
        return dest;
    }
    if (out < in || (size_t)(out - in) >= count) {
        return memcpy(dest, src, count);
    }
    /* The destination overlaps the source from above: copy from the end, each
     * 8-byte step loading before it stores. */
    out += count;
    in += count;
    while (count >= 32) {
        out -= 32;
        in -= 32;
        copy8(out + 24, in + 24);
        copy8(out + 16, in + 16);
        copy8(out + 8, in + 8);
        copy8(out, in);
        count -= 32;
    }
    while (count >= 8) {
        out -= 8;
        in -= 8;
        copy8(out, in);
        count -= 8;
    }
    while (count > 0) {
        out--;
        in--;
        *out = *in;
        count--;
    }
    return dest;
}

void* memset(void* dest, int value, size_t count) {
    if (!dest) {
        return dest;
    }
    uint8_t* d = (uint8_t*)dest;
    uint8_t v8 = (uint8_t)value;
    uint64_t v64 = v8;
    v64 |= v64 << 8;
    v64 |= v64 << 16;
    v64 |= v64 << 32;

    /* Byte stores up to an 8-byte boundary, then aligned 64-bit stores. */
    while (count && ((uintptr_t)d & 7u)) {
        *d++ = v8;
        count--;
    }
    uint64_t* q = (uint64_t*)(void*)d;
    while (count >= 32) {
        q[0] = v64;
        q[1] = v64;
        q[2] = v64;
        q[3] = v64;
        q += 4;
        count -= 32;
    }
    while (count >= 8) {
        *q++ = v64;
        count -= 8;
    }
    d = (uint8_t*)q;
    while (count--) {
        *d++ = v8;
    }
    return dest;
}

#endif /* __wasm_bulk_memory__ */

int memcmp(const void* lhs, const void* rhs, size_t count) {
    const unsigned char* a = (const unsigned char*)lhs;
    const unsigned char* b = (const unsigned char*)rhs;

    if (lhs == rhs || count == 0) {
        return 0;
    }
    if (!lhs || !rhs) {
        return lhs ? 1 : -1;
    }
    /* Equal 8-byte words are skipped whole; the bytes from the first unequal
     * word on are compared one at a time, so the result is the difference of
     * the first differing bytes whatever the byte order. */
    while (count >= 8) {
        uint64_t x;
        uint64_t y;
        __builtin_memcpy(&x, a, sizeof(x));
        __builtin_memcpy(&y, b, sizeof(y));
        if (x != y) {
            break;
        }
        a += 8;
        b += 8;
        count -= 8;
    }
    for (size_t i = 0; i < count; ++i) {
        if (a[i] != b[i]) {
            return (int)a[i] - (int)b[i];
        }
    }
    return 0;
}
