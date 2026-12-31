/* malloc_probe - libc's malloc, calloc and realloc return blocks aligned to
 * alignof(max_align_t), 16 on wasm32 (C11 7.22.3), and an 8-byte atomic
 * read-modify-write works in each.
 *
 * Built twice from this file: malloc_probe takes the C library from libc.a,
 * malloc_probe_pie from libc.wlp (docs/architecture/41-dynamic-libraries.md),
 * so both copies of the allocator are checked. The alignment of a block is
 * checked before the atomic touches it: WARP traps a misaligned atomic access
 * (libs/SANCTIONED_PATCHES.md), and the verdict line names the block instead.
 * Prints "malloc_probe: ok <blocks>" or the first failure. */
#include <stdalign.h>
#include <stddef.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>

#define MAX_ALIGN 16u

_Static_assert(alignof(max_align_t) == MAX_ALIGN, "wasm32 max_align_t is 16-aligned");

static const size_t k_sizes[] = {
    1, 3, 5, 7, 9, 12, 13, 17, 23, 31, 33, 47, 63, 65, 100, 127, 255, 1000, 4099};
#define N (sizeof k_sizes / sizeof k_sizes[0])

static unsigned g_blocks;

/* Checks one block: its alignment, then an 8-byte atomic add on its first
 * word. Returns 0, or 1 after printing the failure. */
static int check_block(const char* what, void* p, size_t size) {
    if (!p) {
        printf("malloc_probe: FAIL %s(%zu) returned NULL\n", what, size);
        return 1;
    }
    if ((uintptr_t)p % MAX_ALIGN != 0) {
        printf("malloc_probe: FAIL %s(%zu) = 0x%lx, not %u-aligned\n",
               what,
               size,
               (unsigned long)(uintptr_t)p,
               MAX_ALIGN);
        return 1;
    }
    uint64_t* word = (uint64_t*)p;
    *word = 41u;
    if (__atomic_fetch_add(word, 1u, __ATOMIC_SEQ_CST) != 41u || *word != 42u) {
        printf("malloc_probe: FAIL %s(%zu) atomic add\n", what, size);
        return 1;
    }
    ++g_blocks;
    return 0;
}

int main(void) {
    void* blocks[N];
    for (size_t i = 0; i < N; ++i) {
        const int zeroed = i % 3 == 2;
        blocks[i] = zeroed ? calloc(k_sizes[i], 1) : malloc(k_sizes[i]);
        if (check_block(zeroed ? "calloc" : "malloc", blocks[i], k_sizes[i]))
            return 1;
    }
    /* Every other block freed and allocated again at another size, so the
     * allocator reuses and splits free blocks. */
    for (size_t i = 0; i < N; i += 2) {
        free(blocks[i]);
        blocks[i] = malloc(k_sizes[N - 1 - i] / 2 + 1);
        if (check_block("malloc", blocks[i], k_sizes[N - 1 - i] / 2 + 1))
            return 1;
    }
    /* realloc shrinking in place, growing in place or moving. */
    for (size_t i = 0; i < N; ++i) {
        const size_t size = (i % 2) ? k_sizes[i] * 3 + 1 : k_sizes[i] / 3 + 1;
        void* r = realloc(blocks[i], size);
        if (check_block("realloc", r, size))
            return 1;
        blocks[i] = r;
    }
    for (size_t i = 0; i < N; ++i)
        free(blocks[i]);
    printf("malloc_probe: ok %u\n", g_blocks);
    return 0;
}
