/* rust_wlp_probe - a C main module that loads librustwlp.wlp, a library
 * written in Rust (src/lib.rs; docs/architecture/41-dynamic-libraries.md).
 * Built twice from this file: rust_wlp_probe, a fixed-layout main module
 * whose manifest names the library, and rust_wlp_pie, a position-independent
 * main module linked against it (wasmos-clang -pie). Both take the C library
 * from libc.wlp, whose allocator the Rust library's global allocator calls.
 *
 * Prints, with <name> the module's name:
 *   "<name>: compute 82 82 calls 2": the library's constructor called
 *     rust_wlp_scale(20) = 40 before this entry, each rustwlp_compute(1)
 *     returns rust_wlp_scale(40 + 1), and its call counter persists;
 *   "<name>: pointers 7 10 52 54": the library calling this module's add3(4)
 *     and rust_wlp_scale(5) through pointers, its own function (6 + 6 + 40)
 *     through the pointer it hands back, and this module calling that
 *     function (7 + 7 + 40) through the pointer itself;
 *   "<name>: vec 100385": a Vec<u64> of the squares 1..=10, grown by
 *     reallocation and sorted descending (385 + 1000 * 100);
 *   "<name>: fmt 12345 0x3039 [  345] 1763.571 len 29": core::fmt into a
 *     String, copied into this module's buffer;
 *   "<name>: aligned 3": boxes aligned to 16 and to 64 bytes land on their
 *     alignment through the library's allocator over libc.wlp's malloc. */
#include <stdio.h>

#ifndef RUST_WLP_NAME
#define RUST_WLP_NAME "rust_wlp_probe"
#endif

/* Defined by librustwlp.wlp. */
extern int rustwlp_compute(int delta);
extern int rustwlp_calls(void);
extern int rustwlp_apply(int (*f)(int), int x);
extern int (*rustwlp_local(void))(int);
extern unsigned long long rustwlp_squares(unsigned int n);
extern unsigned long rustwlp_format(char* buf, unsigned long cap, int value);
extern unsigned int rustwlp_aligned(void);

/* Called by librustwlp.wlp. */
__attribute__((visibility("default"))) int rust_wlp_scale(int value) {
    return value * 2;
}

static int add3(int value) {
    return value + 3;
}

int main(void) {
    int first = rustwlp_compute(1);
    int second = rustwlp_compute(1);
    printf(RUST_WLP_NAME ": compute %d %d calls %d\n", first, second, rustwlp_calls());
    int local = rustwlp_apply(add3, 4);
    int got = rustwlp_apply(rust_wlp_scale, 5);
    int (*lib_fn)(int) = rustwlp_local();
    int lib = rustwlp_apply(lib_fn, 6);
    int direct = lib_fn(7);
    printf(RUST_WLP_NAME ": pointers %d %d %d %d\n", local, got, lib, direct);
    printf(RUST_WLP_NAME ": vec %llu\n", rustwlp_squares(10));
    char buf[64];
    unsigned long len = rustwlp_format(buf, sizeof(buf), 12345);
    printf(RUST_WLP_NAME ": fmt %s len %lu\n", buf, len);
    printf(RUST_WLP_NAME ": aligned %u\n", rustwlp_aligned());
    return 0;
}
