/* libc_pie - a position-independent main module that takes the C library
 * from libc.wlp (docs/architecture/41-dynamic-libraries.md). It reaches
 * libc's data (stdout), hands libc a callback into itself (qsort), makes
 * libc's allocator grow the link set's memory, and reads a pointer in its own
 * data, which is valid only once the loader has run its
 * __wasm_apply_data_relocs (doc 41, "Initialisation").
 *
 * Regression: 2026-12-22-pie-main-data-relocs */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

/* Pointers in data: each element is __memory_base plus the string's offset. */
static const char* const k_words[] = {"zero", "one", "two"};

static int ascending(const void* a, const void* b) {
    return *(const int*)a - *(const int*)b;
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
    return 0;
}
