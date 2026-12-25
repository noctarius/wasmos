/* Host unit test for the library heap of a native payload
 * (src/libnbridge/native/nbridge_heap.c; wasmos/nbridge.h): allocation and
 * free across the size classes, reuse, the merging of freed neighbours, growth
 * through the WASMOS_NLIB_CB_ARENA callback, and its trust model -- a header
 * rewritten in linear memory ends the process or misplaces blocks inside the
 * linear memory, and never steers a write outside it.
 *
 * The linear memory is an anonymous mapping of the whole window native code may
 * address (WASMOS_NLIB_LINMEM_LIMIT), between a canary page below it and an
 * inaccessible page above it. The bridge runtime's side of the heap
 * (nbridge_internal.h, wasmos_nbridge_callback, wasmos_nbridge_range_ok) is
 * stubbed here: the arena callback hands out ranges of the window that start
 * 8 bytes off HEAP_ALIGN, as a wasm allocator may. A corrupted-header case runs
 * in a child process and passes when the child ends in the heap's trap. Each
 * case returns 0 to pass or __LINE__ to fail (test_shuffle.h). */
#include <signal.h>
#include <stddef.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <sys/wait.h>
#include <unistd.h>

#include "nbridge_internal.h"
#include "test_shuffle.h"
#include "wasmos/nbridge.h"

#ifndef MAP_NORESERVE
#define MAP_NORESERVE 0
#endif

#define LIMIT WASMOS_NLIB_LINMEM_LIMIT
/* The block layout the heap documents: a 16-byte header (size word with
 * flags, then the size of a free block before it), and a free block's links
 * (next, prev) in the first 16 bytes after it. */
#define HDR 16u
#define FLAG_FREE 1ull
#define FLAG_PREV_FREE 2ull
/* The first arena the heap asks for. */
#define ARENA 0x10000ull

void wasmos_nbridge_heap_reset(void);

/* The host's page size: the canary below the window and the inaccessible
 * page above it are one host page each. */
static uint64_t g_page;
static uint8_t* g_map;
static uint8_t* g_linmem;
static int g_on_fiber;
static uint32_t g_arena_calls;
static uint64_t g_arena_want;
static uint64_t g_arena_cursor;
/* A forced answer of the arena callback; 0 lets it allocate. */
static uint64_t g_arena_answer;
static int g_arena_forced;

uint8_t* wasmos_nbridge_linmem(void) {
    return g_linmem;
}

int wasmos_nbridge_on_fiber(void) {
    return g_on_fiber;
}

int wasmos_nbridge_range_ok(uint32_t offset, uint64_t len) {
    return len <= LIMIT && offset <= LIMIT - len;
}

/* The facade's arena callback: `args[0]` bytes from a bump allocator over the
 * window, as ((uint64_t)size << 32) | offset. */
uint64_t wasmos_nbridge_callback(uint32_t callback, const uint64_t* args, uint32_t nargs) {
    if (callback != WASMOS_NLIB_CB_ARENA || nargs != 1u) {
        abort();
    }
    ++g_arena_calls;
    g_arena_want = args[0];
    if (g_arena_forced) {
        return g_arena_answer;
    }
    uint64_t offset = g_arena_cursor;
    g_arena_cursor += (args[0] + 0x1000u) & ~0xFFFull;
    return (args[0] << 32) | offset;
}

static void reset(void) {
    wasmos_nbridge_heap_reset();
    g_on_fiber = 1;
    g_arena_calls = 0;
    g_arena_want = 0;
    g_arena_cursor = 0x10008u;
    g_arena_forced = 0;
    g_arena_answer = 0;
}

static uint64_t* word(void* p, int64_t byte_offset) {
    return (uint64_t*)(void*)((uint8_t*)p + byte_offset);
}

static int in_window(const void* p, uint64_t len) {
    uintptr_t at = (uintptr_t)p - (uintptr_t)g_linmem;
    return (uintptr_t)p >= (uintptr_t)g_linmem && at <= LIMIT && len <= LIMIT - at;
}

/* Whether the canary page below the window holds its pattern. */
static int canary_intact(void) {
    for (uint64_t i = 0; i < g_page; ++i) {
        if (g_map[i] != 0xC3u) {
            return 0;
        }
    }
    return 1;
}

static void fill(uint8_t* p, size_t n, uint32_t tag) {
    for (size_t i = 0; i < n; ++i) {
        p[i] = (uint8_t)((size_t)tag * 31u + i);
    }
}

static int filled(const uint8_t* p, size_t n, uint32_t tag) {
    for (size_t i = 0; i < n; ++i) {
        if (p[i] != (uint8_t)((size_t)tag * 31u + i)) {
            return 0;
        }
    }
    return 1;
}

static void on_trap(int sig) {
    _exit(100 + sig);
}

/* Runs `body` in a child process and reports whether it ended in the heap's
 * trap (__builtin_trap: SIGILL on x86_64, SIGTRAP on aarch64). Returning, any
 * other signal -- a fault on the page above the window included -- or a
 * corrupted canary below it fails. */
static int traps(void (*body)(void)) {
    fflush(stdout);
    fflush(stderr);
    pid_t pid = fork();
    if (pid == 0) {
        signal(SIGILL, on_trap);
        signal(SIGTRAP, on_trap);
        reset();
        body();
        _exit(canary_intact() ? 0 : 2);
    }
    int status = 0;
    if (pid < 0 || waitpid(pid, &status, 0) != pid || !WIFEXITED(status)) {
        return 0;
    }
    return WEXITSTATUS(status) == 100 + SIGILL || WEXITSTATUS(status) == 100 + SIGTRAP;
}

static int test_blocks_are_aligned_disjoint_and_hold_their_bytes(void) {
    enum { COUNT = 600 };
    static uint8_t* blocks[COUNT];
    static size_t sizes[COUNT];
    reset();
    for (uint32_t i = 0; i < COUNT; ++i) {
        sizes[i] = (i * 37u) % 1500u + (i % 50u == 0 ? 20000u : 0u);
        blocks[i] = wasmos_nbridge_malloc(sizes[i]);
        if (!blocks[i] || ((uintptr_t)blocks[i] & 15u) != 0u || !in_window(blocks[i], sizes[i])) {
            return __LINE__;
        }
        fill(blocks[i], sizes[i], i);
    }
    for (uint32_t i = 0; i < COUNT; i += 2u) {
        wasmos_nbridge_free(blocks[i]);
        blocks[i] = 0;
    }
    for (uint32_t i = 0; i < COUNT; i += 2u) {
        sizes[i] = (i * 53u) % 900u;
        blocks[i] = wasmos_nbridge_malloc(sizes[i]);
        if (!blocks[i] || ((uintptr_t)blocks[i] & 15u) != 0u) {
            return __LINE__;
        }
        fill(blocks[i], sizes[i], i);
    }
    for (uint32_t i = 0; i < COUNT; ++i) {
        if (!filled(blocks[i], sizes[i], i)) {
            return __LINE__;
        }
        wasmos_nbridge_free(blocks[i]);
    }
    return canary_intact() ? 0 : __LINE__;
}

/* A size of each class kind -- exact small classes, their edge, the split
 * classes above HEAP_SMALL_LIMIT, sizes beyond the first arena -- comes back
 * at the address it was freed from. */
static int test_every_class_reuses_a_freed_block(void) {
    static const size_t sizes[] = {0,
                                   1,
                                   15,
                                   16,
                                   17,
                                   100,
                                   1000,
                                   1008,
                                   1009,
                                   1024,
                                   4095,
                                   4096,
                                   12345,
                                   65000,
                                   70000,
                                   300000,
                                   2u << 20};
    for (size_t i = 0; i < sizeof(sizes) / sizeof(sizes[0]); ++i) {
        reset();
        uint8_t* guard = wasmos_nbridge_malloc(8);
        uint8_t* p = wasmos_nbridge_malloc(sizes[i]);
        uint8_t* after = wasmos_nbridge_malloc(8);
        if (!guard || !p || !after) {
            return __LINE__;
        }
        fill(p, sizes[i], 7u);
        wasmos_nbridge_free(p);
        uint32_t calls = g_arena_calls;
        if (wasmos_nbridge_malloc(sizes[i]) != p || g_arena_calls != calls) {
            return __LINE__;
        }
    }
    return 0;
}

/* Freed neighbours merge whichever is freed last, so their combined size
 * comes back as one block without a new arena. */
static int test_freed_neighbours_merge(void) {
    static const int orders[][3] = {{0, 1, 2}, {2, 1, 0}, {0, 2, 1}, {1, 0, 2}, {2, 0, 1}};
    for (size_t o = 0; o < sizeof(orders) / sizeof(orders[0]); ++o) {
        reset();
        uint8_t* run[3];
        for (int i = 0; i < 3; ++i) {
            run[i] = wasmos_nbridge_malloc(100);
        }
        uint8_t* fence = wasmos_nbridge_malloc(100);
        if (!fence || run[1] != run[0] + 128 || run[2] != run[1] + 128) {
            return __LINE__;
        }
        for (int i = 0; i < 3; ++i) {
            wasmos_nbridge_free(run[orders[o][i]]);
        }
        uint32_t calls = g_arena_calls;
        if (wasmos_nbridge_malloc(3u * 128u - HDR) != run[0] || g_arena_calls != calls) {
            return __LINE__;
        }
    }
    return 0;
}

/* Everything freed, the first arena is one block again. */
static int test_an_emptied_arena_is_one_block(void) {
    reset();
    uint8_t* blocks[200];
    for (int i = 0; i < 200; ++i) {
        blocks[i] = wasmos_nbridge_malloc((size_t)(i % 7) * 40u + 1u);
    }
    uint8_t* first = blocks[0];
    for (int i = 0; i < 200; ++i) {
        wasmos_nbridge_free(blocks[(i * 77) % 200]);
    }
    if (g_arena_calls != 1u) {
        return __LINE__;
    }
    if (wasmos_nbridge_malloc(60000) != first || g_arena_calls != 1u) {
        return __LINE__;
    }
    return 0;
}

static int test_the_heap_grows_through_the_arena_callback(void) {
    reset();
    uint8_t* small = wasmos_nbridge_malloc(64);
    if (!small || g_arena_calls != 1u || g_arena_want != ARENA) {
        return __LINE__;
    }
    /* The block lies HEAP_ALIGN-aligned past the arena's skewed start. */
    if ((uintptr_t)(small - HDR) != (uintptr_t)(g_linmem + 0x10010u)) {
        return __LINE__;
    }
    /* A block larger than an arena takes an arena of its own, sized so the
     * block lands in a class the allocation looks in. */
    uint64_t cursor = g_arena_cursor;
    uint8_t* big = wasmos_nbridge_malloc(200000);
    if (!big || g_arena_calls != 2u || g_arena_want < 200000u + 2u * HDR ||
        big < g_linmem + cursor || big + 200000 > g_linmem + cursor + g_arena_want) {
        return __LINE__;
    }
    fill(big, 200000, 3u);
    /* The free rests of both arenas serve small blocks without a third. */
    for (int i = 0; i < 400; ++i) {
        uint8_t* next = wasmos_nbridge_malloc(64);
        if (!next || (next + 64 > big && next < big + 200000)) {
            return __LINE__;
        }
        fill(next, 64, 9u);
    }
    if (g_arena_calls != 2u || !filled(big, 200000, 3u)) {
        return __LINE__;
    }
    return 0;
}

/* Off a fiber the heap cannot suspend for an arena; a refused or out-of-window
 * arena answers NULL. */
static int test_growth_that_cannot_happen_answers_null(void) {
    reset();
    g_on_fiber = 0;
    if (wasmos_nbridge_malloc(16) != NULL || g_arena_calls != 0u) {
        return __LINE__;
    }
    reset();
    g_arena_forced = 1;
    g_arena_answer = 0;
    if (wasmos_nbridge_malloc(16) != NULL || g_arena_calls != 1u) {
        return __LINE__;
    }
    g_arena_answer = (ARENA << 32) | (LIMIT - 0x100u);
    if (wasmos_nbridge_malloc(16) != NULL) {
        return __LINE__;
    }
    /* An arena too small for the block. */
    g_arena_answer = (64ull << 32) | 0x20000u;
    if (wasmos_nbridge_malloc(100) != NULL) {
        return __LINE__;
    }
    if (wasmos_nbridge_malloc(LIMIT + 1u) != NULL) {
        return __LINE__;
    }
    return canary_intact() ? 0 : __LINE__;
}

static int test_calloc_zeroes_and_refuses_overflow(void) {
    reset();
    uint8_t* fence = wasmos_nbridge_malloc(16);
    uint8_t* p = wasmos_nbridge_malloc(256);
    memset(p, 0xFF, 256);
    wasmos_nbridge_free(p);
    uint8_t* z = wasmos_nbridge_calloc(16, 16);
    if (!fence || z != p) {
        return __LINE__;
    }
    for (int i = 0; i < 256; ++i) {
        if (z[i] != 0u) {
            return __LINE__;
        }
    }
    if (wasmos_nbridge_calloc(SIZE_MAX / 2u, 4) != NULL ||
        wasmos_nbridge_calloc(LIMIT, 2) != NULL) {
        return __LINE__;
    }
    return 0;
}

/* Random allocations and frees against a shadow of the live blocks: no two
 * live blocks overlap (each keeps its fill), and once everything is freed
 * every arena is one block again, so a large block needs no new arena. */
static int test_random_traffic_keeps_blocks_intact(void) {
    enum { SLOTS = 512, STEPS = 40000 };
    static uint8_t* live[SLOTS];
    static size_t size[SLOTS];
    uint64_t rng = 0x9E3779B97F4A7C15ull;
    reset();
    memset(live, 0, sizeof(live));
    for (uint32_t step = 0; step < STEPS; ++step) {
        rng ^= rng << 13;
        rng ^= rng >> 7;
        rng ^= rng << 17;
        uint32_t slot = (uint32_t)(rng % SLOTS);
        if (live[slot]) {
            if (!filled(live[slot], size[slot], slot)) {
                return __LINE__;
            }
            wasmos_nbridge_free(live[slot]);
            live[slot] = 0;
            continue;
        }
        uint32_t r = (uint32_t)(rng >> 32);
        size[slot] = (r % 16u == 0u) ? r % 40000u : r % 700u;
        live[slot] = wasmos_nbridge_malloc(size[slot]);
        if (!live[slot] || !in_window(live[slot], size[slot])) {
            return __LINE__;
        }
        fill(live[slot], size[slot], slot);
    }
    for (uint32_t slot = 0; slot < SLOTS; ++slot) {
        if (live[slot]) {
            if (!filled(live[slot], size[slot], slot)) {
                return __LINE__;
            }
            wasmos_nbridge_free(live[slot]);
        }
    }
    uint32_t calls = g_arena_calls;
    if (!wasmos_nbridge_malloc(60000) || g_arena_calls != calls) {
        return __LINE__;
    }
    return canary_intact() ? 0 : __LINE__;
}

/* --- Corrupted headers ---------------------------------------------------- */

static void free_a_pointer_below_the_window(void) {
    wasmos_nbridge_free((void*)(uintptr_t)8u);
}

static void free_twice(void) {
    void* a = wasmos_nbridge_malloc(64);
    (void)wasmos_nbridge_malloc(64);
    wasmos_nbridge_free(a);
    wasmos_nbridge_free(a);
}

static void free_a_misaligned_block(void) {
    uint8_t* a = wasmos_nbridge_malloc(64);
    wasmos_nbridge_free(a + 8);
}

static void free_a_block_reaching_past_the_window(void) {
    uint8_t* a = wasmos_nbridge_malloc(64);
    *word(a, -16) = LIMIT;
    wasmos_nbridge_free(a);
}

static void free_a_block_ending_at_the_window(void) {
    uint8_t* a = wasmos_nbridge_malloc(64);
    *word(a, -16) = LIMIT - (uint64_t)(a - HDR - g_linmem);
    wasmos_nbridge_free(a);
}

static void free_a_block_shorter_than_a_header_and_links(void) {
    uint8_t* a = wasmos_nbridge_malloc(64);
    *word(a, -16) = 16u;
    wasmos_nbridge_free(a);
}

static void follow_a_link_out_of_the_window(void) {
    uint8_t* a = wasmos_nbridge_malloc(64);
    (void)wasmos_nbridge_malloc(64);
    wasmos_nbridge_free(a);
    *word(a, 0) = (uint64_t)(uintptr_t)(g_linmem + LIMIT + 0x1000u);
    (void)wasmos_nbridge_malloc(64);
}

static uint8_t g_native_object[256] __attribute__((aligned(16)));

static void follow_a_link_to_native_memory(void) {
    uint8_t* a = wasmos_nbridge_malloc(64);
    (void)wasmos_nbridge_malloc(64);
    wasmos_nbridge_free(a);
    *word(g_native_object, 0) = 80u | FLAG_FREE;
    *word(a, 0) = (uint64_t)(uintptr_t)g_native_object;
    (void)wasmos_nbridge_malloc(64);
}

/* A link to a free block in the window whose back link names another block. */
static void follow_a_link_that_does_not_link_back(void) {
    uint8_t* a = wasmos_nbridge_malloc(64);
    (void)wasmos_nbridge_malloc(64);
    uint8_t* b = wasmos_nbridge_malloc(64);
    (void)wasmos_nbridge_malloc(64);
    wasmos_nbridge_free(a);
    wasmos_nbridge_free(b); /* b heads the class, a after it */
    *word(a, 8) = 0x40u;    /* a's back link */
    (void)wasmos_nbridge_malloc(64);
}

/* A list head with a back link: the next free of its class refuses it. */
static void push_onto_a_head_with_a_back_link(void) {
    uint8_t* a = wasmos_nbridge_malloc(64);
    (void)wasmos_nbridge_malloc(64);
    uint8_t* b = wasmos_nbridge_malloc(64);
    (void)wasmos_nbridge_malloc(64);
    wasmos_nbridge_free(a);
    *word(a, 8) = (uint64_t)(uintptr_t)(b - HDR);
    wasmos_nbridge_free(b);
}

/* A free block whose size was rewritten into another class. */
static void take_a_head_of_the_wrong_class(void) {
    uint8_t* a = wasmos_nbridge_malloc(64);
    (void)wasmos_nbridge_malloc(64);
    wasmos_nbridge_free(a);
    *word(a, -16) = 4096u | FLAG_FREE;
    (void)wasmos_nbridge_malloc(64);
}

/* A boundary tag naming a "free block before" that starts below the window. */
static void merge_with_a_block_below_the_window(void) {
    uint8_t* a = wasmos_nbridge_malloc(64);
    *word(a, -16) |= FLAG_PREV_FREE;
    *word(a, -8) = (uint64_t)(a - g_linmem);
    wasmos_nbridge_free(a);
}

/* A boundary tag naming a block before that is in use. */
static void merge_with_a_block_in_use(void) {
    uint8_t* a = wasmos_nbridge_malloc(64);
    uint8_t* b = wasmos_nbridge_malloc(64);
    *word(b, -16) |= FLAG_PREV_FREE;
    *word(b, -8) = (uint64_t)(b - a);
    wasmos_nbridge_free(b);
}

/* The block after a block in use claims it is free. */
static void free_a_block_its_neighbour_holds_free(void) {
    uint8_t* a = wasmos_nbridge_malloc(64);
    uint8_t* b = wasmos_nbridge_malloc(64);
    *word(b, -16) |= FLAG_PREV_FREE;
    wasmos_nbridge_free(a);
}

static int test_corrupted_headers_end_the_process(void) {
    static const struct {
        const char* name;
        void (*body)(void);
    } cases[] = {
        {"free below the window", free_a_pointer_below_the_window},
        {"double free", free_twice},
        {"misaligned free", free_a_misaligned_block},
        {"size past the window", free_a_block_reaching_past_the_window},
        {"size to the window's end", free_a_block_ending_at_the_window},
        {"size below the minimum", free_a_block_shorter_than_a_header_and_links},
        {"link out of the window", follow_a_link_out_of_the_window},
        {"link to native memory", follow_a_link_to_native_memory},
        {"link without back link", follow_a_link_that_does_not_link_back},
        {"head with a back link", push_onto_a_head_with_a_back_link},
        {"head of the wrong class", take_a_head_of_the_wrong_class},
        {"tag below the window", merge_with_a_block_below_the_window},
        {"tag naming a used block", merge_with_a_block_in_use},
        {"neighbour holds it free", free_a_block_its_neighbour_holds_free},
    };
    for (size_t i = 0; i < sizeof(cases) / sizeof(cases[0]); ++i) {
        if (!traps(cases[i].body)) {
            printf("test_nbridge_heap: no trap for %s\n", cases[i].name);
            return __LINE__;
        }
    }
    return 0;
}

/* A forgery consistent enough to pass every check -- a link to a well-formed
 * free block inside the window -- misplaces a block inside the window: the
 * heap hands it out, and writes nothing outside the linear memory. */
static int test_a_consistent_forgery_stays_in_linear_memory(void) {
    reset();
    uint8_t* a = wasmos_nbridge_malloc(64);
    (void)wasmos_nbridge_malloc(64);
    uint8_t* buffer = wasmos_nbridge_malloc(1024);
    wasmos_nbridge_free(a);
    uint8_t* fake = buffer + 256; /* a header inside a block in use */
    *word(fake, 0) = 80u | FLAG_FREE;
    *word(fake, 8) = 0;
    *word(fake, 16) = 0;                              /* next */
    *word(fake, 24) = (uint64_t)(uintptr_t)(a - HDR); /* prev */
    *word(a, 0) = (uint64_t)(uintptr_t)fake;
    if (wasmos_nbridge_malloc(64) != a) {
        return __LINE__;
    }
    uint8_t* misplaced = wasmos_nbridge_malloc(64);
    if (misplaced != fake + HDR || !in_window(misplaced, 64)) {
        return __LINE__;
    }
    memset(misplaced, 0x5A, 64);
    return canary_intact() ? 0 : __LINE__;
}

int main(void) {
    g_page = (uint64_t)sysconf(_SC_PAGESIZE);
    g_map = mmap(NULL,
                 LIMIT + 2u * g_page,
                 PROT_READ | PROT_WRITE,
                 MAP_PRIVATE | MAP_ANON | MAP_NORESERVE,
                 -1,
                 0);
    if (g_map == MAP_FAILED || mprotect(g_map + g_page + LIMIT, g_page, PROT_NONE) != 0) {
        printf("test_nbridge_heap: cannot map a linear memory window\n");
        return 1;
    }
    memset(g_map, 0xC3, g_page);
    g_linmem = g_map + g_page;
    static const wasmos_test_case_t cases[] = {
        WASMOS_TEST_CASE(test_blocks_are_aligned_disjoint_and_hold_their_bytes),
        WASMOS_TEST_CASE(test_every_class_reuses_a_freed_block),
        WASMOS_TEST_CASE(test_freed_neighbours_merge),
        WASMOS_TEST_CASE(test_an_emptied_arena_is_one_block),
        WASMOS_TEST_CASE(test_the_heap_grows_through_the_arena_callback),
        WASMOS_TEST_CASE(test_growth_that_cannot_happen_answers_null),
        WASMOS_TEST_CASE(test_calloc_zeroes_and_refuses_overflow),
        WASMOS_TEST_CASE(test_random_traffic_keeps_blocks_intact),
        WASMOS_TEST_CASE(test_corrupted_headers_end_the_process),
        WASMOS_TEST_CASE(test_a_consistent_forgery_stays_in_linear_memory),
    };
    const int groups = (int)(sizeof(cases) / sizeof(cases[0]));
    if (wasmos_test_run_all(cases, groups) != 0) {
        return 1;
    }
    printf("test_nbridge_heap: %d groups passed\n", groups);
    return 0;
}
