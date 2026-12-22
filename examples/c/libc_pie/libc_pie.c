/* libc_pie - a position-independent main module that takes the C library
 * from libc.wlp (docs/architecture/41-dynamic-libraries.md). It reaches
 * libc's data (stdout), hands libc a callback into itself (qsort), makes
 * libc's allocator grow the link set's memory, and reads a pointer in its own
 * data, which is valid only once the loader has run its
 * __wasm_apply_data_relocs (doc 41, "Initialisation"), and has libc write
 * into a transfer buffer's window (doc 41, "WARP: One Instance per Module").
 *
 * Regression: #697 */
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "wasmos/api.h"

/* Pointers in data: each element is __memory_base plus the string's offset. */
static const char* const k_words[] = {"zero", "one", "two"};

static int ascending(const void* a, const void* b) {
    return *(const int*)a - *(const int*)b;
}

/* Maps transfer buffer `bid` into linear memory, has libc.wlp write "window
 * <n>" into it (snprintf runs in the library's instance, through its own
 * linear-memory window), reads the digit back through this module's window and
 * unmaps the buffer. Returns the digit, or -1 when the buffer cannot be mapped.
 * Regression: #694 */
static int libc_writes_window(int32_t bid, int n) {
    int32_t off = wasmos_xfer_buffer_map(bid);
    if (off < 0) {
        return -1;
    }
    char* window = (char*)(uintptr_t)off;
    snprintf(window, 32, "window %d", n);
    volatile const char* seen = window;
    int digit = seen[7] - '0';
    (void)wasmos_xfer_buffer_unmap(bid);
    return digit;
}

int main(void) {
    int v[4] = {3, 1, 4, 2};
    qsort(v, 4, sizeof(v[0]), ascending);
    fprintf(stdout, "libc_pie: %d %d %d %d\n", v[0], v[1], v[2], v[3]);

    /* Larger than the initial memory: libc.wlp's allocator grows it. */
    size_t big = 512u * 1024u;
    unsigned char* p = malloc(big);
    if (p == NULL) {
        printf("libc_pie: malloc failed\n");
        return 1;
    }
    memset(p, 0x5a, big);
    unsigned sum = (unsigned)p[0] + (unsigned)p[big - 1u];
    free(p);
    printf("libc_pie: grown %u\n", sum);

    /* The index is opaque to the compiler, so the pointer is read from data. */
    volatile int which = 2;
    printf("libc_pie: data %s\n", k_words[which]);

    /* The second buffer's window takes the first one's offset (the window
     * arena), and the first buffer is still owned, so the two have different
     * frames: the second digit is 2 only when the library's window follows the
     * main window to the second buffer instead of keeping the first one's
     * frames, which are freed once that buffer is released. */
    int32_t first_bid = wasmos_xfer_buffer_acquire(4096);
    int32_t second_bid = wasmos_xfer_buffer_acquire(4096);
    int first = first_bid < 0 ? -1 : libc_writes_window(first_bid, 1);
    int second = second_bid < 0 ? -1 : libc_writes_window(second_bid, 2);
    (void)wasmos_xfer_buffer_release(second_bid);
    (void)wasmos_xfer_buffer_release(first_bid);
    printf("libc_pie: windows %d %d\n", first, second);
    return 0;
}
