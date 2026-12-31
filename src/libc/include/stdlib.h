/* stdlib.h - Minimal stdlib declarations for WASM libc: the malloc family,
 * abs/labs/llabs, the string-to-number conversions, and process exit/environment. */
#ifndef WASMOS_LIBC_STDLIB_H
#define WASMOS_LIBC_STDLIB_H

#include <stddef.h>

#ifdef __cplusplus
extern "C" {
#endif

/* The heap is a per-instance first-fit free list over a bump allocator that
 * starts at __heap_base and grows WASM linear memory as it needs to. Pages the
 * kernel committed for a transfer-buffer mapping (xfer_buffer_map) are never
 * part of it: the heap resumes above them. Blocks
 * carry an inline header, so a pointer handed to free/realloc must be one this
 * allocator returned; adjacent free blocks are coalesced on free. Every block
 * is aligned to alignof(max_align_t), 16 bytes (C11 7.22.3), and the heap is
 * not thread-safe. */

/* Returns a block of at least `size` bytes, or NULL when linear memory cannot
 * grow. size == 0 allocates one byte rather than returning NULL, so the result
 * is always a distinct freeable pointer. Contents are uninitialized. */
void* malloc(size_t size);
/* Marks the block back as free and coalesces it with its free address
 * neighbours. NULL is a no-op, and so is freeing a block again while its header
 * is intact. Freeing memory not obtained from this allocator corrupts the
 * heap. */
void free(void* ptr);
/* Zero-filled malloc(nmemb * size). Returns NULL if the product overflows
 * size_t; a zero `nmemb` or `size` yields a one-byte allocation whose single
 * byte is NOT zeroed. */
void* calloc(size_t nmemb, size_t size);
/* Resizes `ptr`. realloc(NULL, size) is malloc(size); realloc(ptr, 0) frees and
 * returns NULL (so a NULL return does not always mean failure). A block already
 * large enough is kept in place and may be split; a block followed by a free
 * block it touches grows into it in place when the two together are large
 * enough; otherwise the payload is copied into a new block and the old one is
 * freed. Returns NULL and leaves `ptr` valid when a needed allocation fails. */
void* realloc(void* ptr, size_t size);

/* Absolute value. abs(INT_MIN) / labs(LONG_MIN) / llabs(LLONG_MIN) are not
 * representable and overflow, as in ISO C. */
int abs(int value);
long labs(long value);
long long llabs(long long value);
/* strtol(s, NULL, 10), so a non-numeric string yields 0 and overflow saturates;
 * neither reports an error. atoi truncates the long result to int. */
int atoi(const char* s);
long atol(const char* s);
/* Parse a signed integer: optional whitespace, optional sign, then digits in
 * `base` (2..36, case-insensitive above 9). base 0 auto-detects 0x/0X as 16, a
 * leading 0 as 8, otherwise 10; base 16 also accepts an optional 0x prefix.
 * When `endptr` is non-NULL it receives the first unconsumed character, or `s`
 * itself when no digit was consumed (and NULL when `s` is NULL). Overflow
 * saturates at LONG_MAX / LONG_MIN and is not otherwise reported — there is no
 * errno. An out-of-range `base` returns 0 with *endptr = s. */
long strtol(const char* s, char** endptr, int base);
/* strtol for long long: the same grammar, saturating at LLONG_MAX / LLONG_MIN. */
long long strtoll(const char* s, char** endptr, int base);
/* Sort `count` elements of `size` bytes at `base` into the order `compare`
 * defines (negative, zero, positive as for ISO C). An in-place heapsort:
 * O(n log n) comparisons in every case, no recursion and no allocation, and --
 * as ISO C permits -- not stable. Its own object (qsort.c), so linking it pulls
 * nothing else from libc.a. */
void qsort(void* base, size_t count, size_t size, int (*compare)(const void*, const void*));
/* Parse a decimal floating-point number: optional whitespace and sign, digits
 * with an optional '.', and an optional e/E exponent. *endptr (optional)
 * receives the first unconsumed character, or `s` when no digit was consumed.
 * The value is the first 19 significant digits scaled by repeated *10 or /10,
 * so it can differ from the correctly rounded double in the last bits. There
 * is no hex-float, "inf" or "nan" input, and overflow is not reported. */
double strtod(const char* s, char** endptr);
/* strtod(s, NULL). */
double atof(const char* s);

/* Terminate the process with `status` (wasmos proc_exit). There are no atexit
 * handlers and no stream buffers to flush. Does not return. */
void exit(int status) __attribute__((noreturn));
/* exit(134), the status a POSIX shell reports for an abort. */
void abort(void) __attribute__((noreturn));
#define EXIT_SUCCESS 0
#define EXIT_FAILURE 1
/* The value of process-environment variable `name`, or NULL when it is unset.
 * The result points at a static buffer that the next getenv() overwrites, and
 * a value longer than 255 bytes is truncated. */
char* getenv(const char* name);
/* There is no command processor: system(NULL) returns 0 to say so, and any
 * command returns -1. */
int system(const char* command);

#ifdef __cplusplus
}
#endif

#endif
