/* test_libc_heap.c - unit tests for the wasm libc allocator
 * (src/libc/src/stdlib.c: malloc, free, calloc, realloc).
 *
 * stdlib.c is compiled with WASMOS_LIBC_HEAP_TEST_SEAMS, which takes the heap's
 * range and the memory.size/memory.grow pair from this file, and with malloc,
 * free, calloc and realloc renamed to heap_malloc and friends, so the host's own
 * allocator stays the one the C runtime uses; wasmos_heap_test_reset empties
 * the heap before each test. The arena below stands in for
 * linear memory: an address A is "page" A / 65536 of it, so memory.size and
 * memory.grow count absolute 64 KiB pages exactly as wasm32's do from 0.
 *
 * The tests check the allocator's contract through addresses and contents: a
 * freed block is reused, neighbours merge, a block is split, realloc grows in
 * place when it can and keeps contents when it moves, and the heap never hands
 * out or merges across memory someone else grew. */
#include <stdint.h>
#include <stddef.h>
#include <stdlib.h>
#include <string.h>

#include "test_shuffle.h"

void* heap_malloc(size_t size);
void heap_free(void* ptr);
void* heap_calloc(size_t nmemb, size_t size);
void* heap_realloc(void* ptr, size_t size);

#define ARENA_PAGES 256u /* 16 MiB of "linear memory" */
#define WASM_PAGE 65536u

static uint8_t* g_arena;    /* 64 KiB aligned */
static uintptr_t g_mem_end; /* current end of "linear memory" */
static uintptr_t g_arena_end;
static int g_refuse_grow;  /* memory.grow fails while set */
static size_t g_base_skew; /* bytes the heap base lies past the arena's start */

uintptr_t wasmos_heap_test_base(void) {
    return (uintptr_t)g_arena + g_base_skew;
}

/* The module's initial memory: one page past the heap base. */
uintptr_t wasmos_heap_test_end(void) {
    return (uintptr_t)g_arena + WASM_PAGE;
}

size_t wasmos_heap_test_memory_size(void) {
    return (size_t)(g_mem_end / WASM_PAGE);
}

size_t wasmos_heap_test_memory_grow(size_t pages) {
    uintptr_t old = g_mem_end;
    if (g_refuse_grow || pages > (g_arena_end - g_mem_end) / WASM_PAGE) {
        return (size_t)-1;
    }
    g_mem_end += (uintptr_t)pages * WASM_PAGE;
    return (size_t)(old / WASM_PAGE);
}

void wasmos_heap_test_reset(void);

/* Every test starts from an empty heap over one page of initial memory. */
static void arena_init(void) {
    size_t bytes = (size_t)ARENA_PAGES * WASM_PAGE;
    if (!g_arena) {
        g_arena = (uint8_t*)aligned_alloc(WASM_PAGE, bytes);
    }
    g_mem_end = (uintptr_t)g_arena + WASM_PAGE;
    g_arena_end = (uintptr_t)g_arena + bytes;
    g_refuse_grow = 0;
    g_base_skew = 0;
    wasmos_heap_test_reset();
}

static void fill(uint8_t* p, size_t n, uint8_t seed) {
    for (size_t i = 0; i < n; ++i) {
        p[i] = (uint8_t)(seed + i * 7u);
    }
}

static int check(const uint8_t* p, size_t n, uint8_t seed) {
    for (size_t i = 0; i < n; ++i) {
        if (p[i] != (uint8_t)(seed + i * 7u)) {
            return 0;
        }
    }
    return 1;
}

static int test_a_freed_block_is_reused(void) {
    arena_init();
    uint8_t* a = heap_malloc(100);
    uint8_t* guard = heap_malloc(16);
    if (!a || !guard)
        return __LINE__;
    heap_free(a);
    uint8_t* b = heap_malloc(100);
    if (b != a)
        return __LINE__;
    heap_free(b);
    heap_free(guard);
    return 0;
}

static int test_freed_neighbours_merge_whichever_order(void) {
    arena_init();
    uint8_t* a = heap_malloc(64);
    uint8_t* b = heap_malloc(64);
    uint8_t* c = heap_malloc(64);
    uint8_t* guard = heap_malloc(16);
    if (!a || !b || !c || !guard)
        return __LINE__;
    size_t span = (size_t)(c + 64 - a);
    heap_free(a);
    heap_free(c);
    heap_free(b); /* merges with both */
    uintptr_t before = g_mem_end;
    uint8_t* all = heap_malloc(span);
    if (all != a)
        return __LINE__;
    if (g_mem_end != before)
        return __LINE__;
    heap_free(all);
    heap_free(guard);
    return 0;
}

static int test_a_large_free_block_is_split(void) {
    arena_init();
    uint8_t* big = heap_malloc(4000);
    uint8_t* guard = heap_malloc(16);
    if (!big || !guard)
        return __LINE__;
    heap_free(big);
    uint8_t* x = heap_malloc(100);
    uint8_t* y = heap_malloc(100);
    if (x != big)
        return __LINE__;
    if (!(y > x && y < big + 4000))
        return __LINE__;
    heap_free(x);
    heap_free(y);
    heap_free(guard);
    return 0;
}

static int test_realloc_grows_in_place_into_a_free_neighbour(void) {
    arena_init();
    uint8_t* a = heap_malloc(100);
    uint8_t* b = heap_malloc(100);
    uint8_t* guard = heap_malloc(16);
    if (!a || !b || !guard)
        return __LINE__;
    fill(a, 100, 3);
    heap_free(b);
    uint8_t* r = heap_realloc(a, 180);
    if (r != a)
        return __LINE__;
    if (!check(r, 100, 3))
        return __LINE__;
    heap_free(r);
    heap_free(guard);
    return 0;
}

static int test_realloc_moves_and_keeps_contents(void) {
    arena_init();
    uint8_t* a = heap_malloc(100);
    uint8_t* b = heap_malloc(100);
    if (!a || !b)
        return __LINE__;
    fill(a, 100, 9);
    uint8_t* r = heap_realloc(a, 5000);
    if (!r || r == a)
        return __LINE__;
    if (!check(r, 100, 9))
        return __LINE__;
    /* The old block is free again. */
    uint8_t* again = heap_malloc(100);
    if (again != a)
        return __LINE__;
    heap_free(again);
    heap_free(r);
    heap_free(b);
    return 0;
}

static int test_realloc_shrink_keeps_the_block(void) {
    arena_init();
    uint8_t* a = heap_malloc(1000);
    uint8_t* guard = heap_malloc(16);
    if (!a || !guard)
        return __LINE__;
    fill(a, 1000, 5);
    uint8_t* r = heap_realloc(a, 200);
    if (r != a || !check(r, 200, 5))
        return __LINE__;
    /* The tail is a free block of its own. */
    uint8_t* t = heap_malloc(500);
    if (!(t > a && t < a + 1000))
        return __LINE__;
    heap_free(t);
    heap_free(r);
    heap_free(guard);
    return 0;
}

static int test_calloc_zeroes_a_reused_block(void) {
    arena_init();
    uint8_t* a = heap_malloc(256);
    uint8_t* guard = heap_malloc(16);
    if (!a || !guard)
        return __LINE__;
    memset(a, 0xAB, 256);
    heap_free(a);
    uint8_t* z = heap_calloc(64, 4);
    if (z != a)
        return __LINE__;
    for (size_t i = 0; i < 256; ++i) {
        if (z[i] != 0)
            return __LINE__;
    }
    heap_free(z);
    heap_free(guard);
    return 0;
}

/* Memory grown by someone else between two of the heap's growths (the kernel
 * placing a transfer-buffer window, stdlib.c heap_init) is never handed out,
 * and two blocks on either side of it never merge across it. */
static int test_foreign_memory_is_skipped_and_never_merged(void) {
    arena_init();
    /* "The kernel" grows a page between the heap's two growths. */
    uint8_t* low = heap_malloc(3u * WASM_PAGE);
    if (!low)
        return __LINE__;
    uintptr_t foreign = g_mem_end;
    if (wasmos_heap_test_memory_grow(1) == (size_t)-1)
        return __LINE__;
    uint8_t* high = heap_malloc(2u * WASM_PAGE);
    if (!high)
        return __LINE__;
    if ((uintptr_t)high < foreign + WASM_PAGE)
        return __LINE__;
    heap_free(low);
    heap_free(high);
    /* A block as large as both together cannot come from the two merged. */
    uint8_t* both = heap_malloc(5u * WASM_PAGE);
    if (!both)
        return __LINE__;
    if ((uintptr_t)both < foreign + WASM_PAGE && (uintptr_t)both + 5u * WASM_PAGE > foreign)
        return __LINE__;
    heap_free(both);
    return 0;
}

/* Regression: #1203 -- with memory committed above the heap by someone else
 * (a transfer-buffer window) and memory.grow refused, a failed malloc moved
 * the heap's limit over the window while its cursor stayed below it, and the
 * next smaller malloc was placed on the window. A refused grow leaves the
 * window outside the heap, and a later grow still resumes above it. */
static int test_a_refused_grow_never_hands_out_a_window(void) {
    arena_init();
    uint8_t* low = heap_malloc(60000u);
    if (!low)
        return __LINE__;
    uintptr_t window = g_mem_end;
    if (wasmos_heap_test_memory_grow(1) == (size_t)-1)
        return __LINE__;
    g_refuse_grow = 1;
    if (heap_malloc(200000u) != NULL)
        return __LINE__;
    uint8_t* small = heap_malloc(8000u);
    if (small && (uintptr_t)small < window + WASM_PAGE && (uintptr_t)small + 8000u > window)
        return __LINE__;
    g_refuse_grow = 0;
    uint8_t* later = heap_malloc(8000u);
    if (!later)
        return __LINE__;
    if ((uintptr_t)later < window + WASM_PAGE && (uintptr_t)later + 8000u > window)
        return __LINE__;
    heap_free(later);
    heap_free(small);
    heap_free(low);
    return 0;
}

/* A block freed twice is freed once: the second free is ignored, so two
 * allocations never share it. */
static int test_a_repeated_free_is_ignored(void) {
    arena_init();
    uint8_t* a = heap_malloc(256u);
    uint8_t* guard = heap_malloc(64u);
    if (!a || !guard)
        return __LINE__;
    heap_free(a);
    heap_free(a);
    uint8_t* x = heap_malloc(256u);
    uint8_t* y = heap_malloc(256u);
    if (!x || !y || x == y)
        return __LINE__;
    fill(x, 256u, 1u);
    fill(y, 256u, 2u);
    if (!check(x, 256u, 1u) || !check(y, 256u, 2u))
        return __LINE__;
    heap_free(x);
    heap_free(y);
    heap_free(guard);
    return 0;
}

/* A block freed again after it merged into its free neighbour is ignored as
 * well, as long as its old header has not been overwritten. */
static int test_a_repeated_free_of_a_merged_block_is_ignored(void) {
    arena_init();
    uint8_t* a = heap_malloc(256u);
    uint8_t* b = heap_malloc(256u);
    uint8_t* guard = heap_malloc(64u);
    if (!a || !b || !guard)
        return __LINE__;
    heap_free(a);
    heap_free(b); /* merges into a */
    heap_free(b);
    uint8_t* x = heap_malloc(256u);
    uint8_t* y = heap_malloc(256u);
    uint8_t* z = heap_malloc(256u);
    if (!x || !y || !z)
        return __LINE__;
    fill(x, 256u, 1u);
    fill(y, 256u, 2u);
    fill(z, 256u, 3u);
    if (!check(x, 256u, 1u) || !check(y, 256u, 2u) || !check(z, 256u, 3u))
        return __LINE__;
    heap_free(x);
    heap_free(y);
    heap_free(z);
    heap_free(guard);
    return 0;
}

/* Many blocks of mixed sizes, freed and reallocated out of order: contents
 * stay intact and the heap stays usable (each block is filled with its own
 * pattern and checked before it is freed). */
static int test_mixed_churn_keeps_every_block_intact(void) {
    arena_init();
    enum { N = 600 };
    static uint8_t* blocks[N];
    static size_t sizes[N];
    uint32_t rng = 12345u;
    for (int round = 0; round < 6; ++round) {
        for (int i = 0; i < N; ++i) {
            rng = rng * 1103515245u + 12345u;
            int op = (int)((rng >> 16) % 3u);
            size_t want = 8u + ((rng >> 8) % 4000u);
            if (!blocks[i]) {
                blocks[i] = heap_malloc(want);
                if (!blocks[i])
                    return __LINE__;
                sizes[i] = want;
                fill(blocks[i], want, (uint8_t)i);
            } else if (op == 0) {
                if (!check(blocks[i], sizes[i], (uint8_t)i))
                    return __LINE__;
                heap_free(blocks[i]);
                blocks[i] = NULL;
            } else if (op == 1) {
                if (!check(blocks[i], sizes[i], (uint8_t)i))
                    return __LINE__;
                uint8_t* r = heap_realloc(blocks[i], want);
                if (!r)
                    return __LINE__;
                size_t keep = want < sizes[i] ? want : sizes[i];
                if (!check(r, keep, (uint8_t)i))
                    return __LINE__;
                blocks[i] = r;
                sizes[i] = want;
                fill(r, want, (uint8_t)i);
            }
        }
    }
    for (int i = 0; i < N; ++i) {
        if (blocks[i]) {
            if (!check(blocks[i], sizes[i], (uint8_t)i))
                return __LINE__;
            heap_free(blocks[i]);
            blocks[i] = NULL;
        }
    }
    return 0;
}

/* A steady state of many live blocks with one block freed and allocated again
 * per step -- a terminal screen scrolling -- reuses memory instead of growing
 * it. */
static int test_steady_free_and_allocate_does_not_grow(void) {
    arena_init();
    enum { LIVE = 400 };
    static uint8_t* live[LIVE];
    for (int i = 0; i < LIVE; ++i) {
        live[i] = heap_malloc(3840);
        if (!live[i])
            return __LINE__;
    }
    uintptr_t before = g_mem_end;
    for (int step = 0; step < 20000; ++step) {
        int i = step % LIVE;
        heap_free(live[i]);
        live[i] = heap_malloc(3840);
        if (!live[i])
            return __LINE__;
    }
    if (g_mem_end != before)
        return __LINE__;
    for (int i = 0; i < LIVE; ++i) {
        heap_free(live[i]);
    }
    return 0;
}

/* The alignment malloc owes: alignof(max_align_t) of clang's wasm32 target
 * (C11 7.22.3; 16, which also covers the host this test runs on). */
#define MAX_ALIGN 16u

/* An 8-byte atomic read-modify-write on `p`, which WARP traps when `p` is not
 * 8-aligned (libs/SANCTIONED_PATCHES.md, atomics). Returns whether the value
 * advanced. */
static int atomic_rmw_works(void* p) {
    uint64_t* word = (uint64_t*)p;
    *word = 41u;
    return __atomic_fetch_add(word, 1u, __ATOMIC_SEQ_CST) == 41u && *word == 42u;
}

/* Regression: #1249 -- malloc rounded block sizes and the block start only to
 * sizeof(void*), so after the first block of an odd size every payload could
 * start at any pointer-aligned address (addr % 8 == 4 on wasm32), short of the
 * max_align_t alignment C11 7.22.3 requires; an 8-byte atomic in such a block
 * traps under WARP. Every block malloc, calloc and realloc return, of odd
 * sizes, reused, split, grown in place and moved, and from a heap base that is
 * itself not 16-aligned, is checked. */
static int test_every_block_is_max_align_aligned(void) {
    static const size_t sizes[] = {
        1, 3, 5, 7, 9, 12, 13, 17, 23, 31, 33, 47, 63, 65, 100, 127, 255, 1000, 4099};
    enum { N = sizeof(sizes) / sizeof(sizes[0]) };
    for (size_t skew = 0; skew < MAX_ALIGN; skew += 4) {
        arena_init();
        g_base_skew = skew;
        void* blocks[N];
        for (size_t i = 0; i < N; ++i) {
            blocks[i] = (i % 3 == 2) ? heap_calloc(sizes[i], 1) : heap_malloc(sizes[i]);
            if (!blocks[i] || (uintptr_t)blocks[i] % MAX_ALIGN != 0)
                return __LINE__;
            if (!atomic_rmw_works(blocks[i]))
                return __LINE__;
        }
        /* Free every other block, so the next allocations reuse and split
         * them. */
        for (size_t i = 0; i < N; i += 2) {
            heap_free(blocks[i]);
            blocks[i] = NULL;
        }
        for (size_t i = 0; i < N; i += 2) {
            blocks[i] = heap_malloc(sizes[N - 1 - i] / 2 + 1);
            if (!blocks[i] || (uintptr_t)blocks[i] % MAX_ALIGN != 0)
                return __LINE__;
            if (!atomic_rmw_works(blocks[i]))
                return __LINE__;
        }
        /* realloc: shrink in place, grow in place or move, odd sizes each. */
        for (size_t i = 0; i < N; ++i) {
            void* r = heap_realloc(blocks[i], (i % 2) ? sizes[i] * 3 + 1 : sizes[i] / 3 + 1);
            if (!r || (uintptr_t)r % MAX_ALIGN != 0)
                return __LINE__;
            if (!atomic_rmw_works(r))
                return __LINE__;
            blocks[i] = r;
        }
        for (size_t i = 0; i < N; ++i)
            heap_free(blocks[i]);
    }
    return 0;
}

int main(void) {
    static const wasmos_test_case_t cases[] = {
        WASMOS_TEST_CASE(test_a_freed_block_is_reused),
        WASMOS_TEST_CASE(test_freed_neighbours_merge_whichever_order),
        WASMOS_TEST_CASE(test_a_large_free_block_is_split),
        WASMOS_TEST_CASE(test_realloc_grows_in_place_into_a_free_neighbour),
        WASMOS_TEST_CASE(test_realloc_moves_and_keeps_contents),
        WASMOS_TEST_CASE(test_realloc_shrink_keeps_the_block),
        WASMOS_TEST_CASE(test_calloc_zeroes_a_reused_block),
        WASMOS_TEST_CASE(test_foreign_memory_is_skipped_and_never_merged),
        WASMOS_TEST_CASE(test_a_refused_grow_never_hands_out_a_window),
        WASMOS_TEST_CASE(test_a_repeated_free_is_ignored),
        WASMOS_TEST_CASE(test_a_repeated_free_of_a_merged_block_is_ignored),
        WASMOS_TEST_CASE(test_mixed_churn_keeps_every_block_intact),
        WASMOS_TEST_CASE(test_steady_free_and_allocate_does_not_grow),
        WASMOS_TEST_CASE(test_every_block_is_max_align_aligned),
    };
    if (wasmos_test_run_all(cases, (int)(sizeof(cases) / sizeof(cases[0]))) != 0) {
        return 1;
    }
    return 0;
}
