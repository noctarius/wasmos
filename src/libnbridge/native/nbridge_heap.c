/* nbridge_heap.c - the library heap of a native payload (wasmos/nbridge.h):
 * blocks of the facade's linear memory, carved from arenas the facade's
 * allocator provides (WASMOS_NLIB_CB_ARENA).
 *
 * Layout. A block starts with a 16-byte header: its size in bytes, header
 * included and a multiple of HEAP_ALIGN, with flags in the low bits, then the
 * size of the block before it, valid while that block is free (a boundary
 * tag). A free block holds its free-list links in the first 16 bytes after the
 * header, so a block is at least HEAP_MIN_BLOCK long. Each arena ends in an end
 * marker, a header whose size is 0. Two free blocks are never neighbours: a
 * freed block merges with a free block before and after it.
 *
 * Size classes. Free blocks lie in doubly linked lists, one per size class,
 * whose heads and a bitmap of the non-empty ones are native state (two-level
 * segregated fit). Below HEAP_SMALL_LIMIT a class is one size, a multiple of
 * HEAP_ALIGN; above it, each power of two splits into HEAP_SL_COUNT classes of
 * equal width. An allocation takes the head of its own size's class when that
 * block is large enough, else the head of the first non-empty class at or
 * above its size rounded up to a class boundary, every block of which fits.
 * Free unlinks at most two neighbours and pushes one head; neither walks a
 * list.
 *
 * Trust. Headers and links lie in the facade's linear memory, which every
 * wasm module of the process can write, so the heap trusts none of them. Every
 * header it reads, links, frees or hands out passes heap_checked: it lies
 * whole inside the linear memory native code may address
 * (WASMOS_NLIB_LINMEM_LIMIT), past offset 0, HEAP_ALIGN-aligned, with a size
 * of at least HEAP_MIN_BLOCK that ends inside that window too. A list link
 * must name a free block whose back link names the block it came from, a list
 * head a block with no back link, a boundary tag a free block of the tagged
 * size, and a freed block must be in use with a neighbour that agrees. Any
 * other header ends the process. Lists are never walked, so a rewritten link
 * cannot loop. Every native write the heap makes, and every block it hands
 * out, therefore lies inside the linear memory: rewritten headers can only
 * misplace blocks there, which wasm code can write anyway, and never steer a
 * native write outside it. */
#include "nbridge_internal.h"
#include "wasmos/nbridge.h"

#define HEAP_ALIGN 16ull
#define HEAP_HEADER 16ull
#define HEAP_MIN_BLOCK 32ull
/* The arena a heap that has no fitting block asks for, at least. */
#define HEAP_ARENA_BYTES 0x10000ull

/* Flags in the low bits of a header's size word: the block is free; the block
 * before it is free and prev_size is its size. */
#define HEAP_FREE 1ull
#define HEAP_PREV_FREE 2ull
#define HEAP_FLAGS (HEAP_ALIGN - 1u)

/* Classes: HEAP_SMALL_LIMIT / HEAP_ALIGN exact sizes (the first two, below
 * HEAP_MIN_BLOCK, stay empty), then HEAP_SL_COUNT per power of two from
 * HEAP_SMALL_LIMIT up to the window's 2^31 bytes. */
#define HEAP_SMALL_SHIFT 10u
#define HEAP_SMALL_LIMIT (1ull << HEAP_SMALL_SHIFT)
#define HEAP_SMALL_CLASSES 64u
#define HEAP_SL_SHIFT 3u
#define HEAP_SL_COUNT (1u << HEAP_SL_SHIFT)
#define HEAP_TOP_SHIFT 31u
#define HEAP_CLASSES (HEAP_SMALL_CLASSES + (HEAP_TOP_SHIFT + 1u - HEAP_SMALL_SHIFT) * HEAP_SL_COUNT)
#define HEAP_MAP_WORDS ((HEAP_CLASSES + 63u) / 64u)

_Static_assert(HEAP_SMALL_CLASSES == HEAP_SMALL_LIMIT / HEAP_ALIGN,
               "one small class per HEAP_ALIGN step below HEAP_SMALL_LIMIT");
_Static_assert(WASMOS_NLIB_LINMEM_LIMIT <= (1ull << (HEAP_TOP_SHIFT + 1u)),
               "the size classes cover every block the window holds");

typedef struct heap_block {
    uint64_t size;
    uint64_t prev_size;
    /* A free block's list links. */
    struct heap_block* next;
    struct heap_block* prev;
} heap_block_t;

static heap_block_t* g_heap_class[HEAP_CLASSES];
static uint64_t g_heap_map[HEAP_MAP_WORDS];
/* The linear-memory base of the operation in progress. */
static uint8_t* g_heap_linmem;

static uint64_t heap_offset(const void* p) {
    return (uint64_t)((uintptr_t)p - (uintptr_t)g_heap_linmem);
}

static heap_block_t* heap_at(uint64_t offset) {
    return (heap_block_t*)(void*)(g_heap_linmem + offset);
}

/* The size of block `b`, after ending the process unless `b` is a block
 * wholly inside the linear memory native code may address: past offset 0,
 * HEAP_ALIGN-aligned, at least HEAP_MIN_BLOCK long. */
static uint64_t heap_checked(const heap_block_t* b) {
    uint64_t at = heap_offset(b);
    if (at < HEAP_ALIGN || (at & (HEAP_ALIGN - 1u)) != 0u ||
        at > WASMOS_NLIB_LINMEM_LIMIT - HEAP_MIN_BLOCK) {
        __builtin_trap();
    }
    uint64_t size = b->size & ~HEAP_FLAGS;
    if (size < HEAP_MIN_BLOCK || size > WASMOS_NLIB_LINMEM_LIMIT - at) {
        __builtin_trap();
    }
    return size;
}

/* heap_checked for a block that must be free. */
static uint64_t heap_free_checked(const heap_block_t* b) {
    uint64_t size = heap_checked(b);
    if ((b->size & HEAP_FREE) == 0u) {
        __builtin_trap();
    }
    return size;
}

/* The header after block `b` of `size` bytes, checked: a block's or the arena's
 * end marker's, whose 16 bytes lie inside the window. */
static heap_block_t* heap_after(const heap_block_t* b, uint64_t size) {
    uint64_t at = heap_offset(b) + size;
    if (at > WASMOS_NLIB_LINMEM_LIMIT - HEAP_HEADER) {
        __builtin_trap();
    }
    return heap_at(at);
}

static uint32_t heap_floor_log2(uint64_t v) {
    return 63u - (uint32_t)__builtin_clzll(v);
}

/* The class whose sizes include `size`, a checked block size. */
static uint32_t heap_class(uint64_t size) {
    if (size < HEAP_SMALL_LIMIT) {
        return (uint32_t)(size / HEAP_ALIGN);
    }
    uint32_t fl = heap_floor_log2(size);
    uint32_t sl = (uint32_t)(size >> (fl - HEAP_SL_SHIFT)) & (HEAP_SL_COUNT - 1u);
    return HEAP_SMALL_CLASSES + (fl - HEAP_SMALL_SHIFT) * HEAP_SL_COUNT + sl;
}

/* `need` rounded up to the lowest size of a class, so that every block of that
 * class and the ones above it holds `need` bytes. */
static uint64_t heap_fit_size(uint64_t need) {
    if (need < HEAP_SMALL_LIMIT) {
        return need;
    }
    uint64_t step = (1ull << (heap_floor_log2(need) - HEAP_SL_SHIFT)) - 1u;
    return (need + step) & ~step;
}

/* The first non-empty class at or above `from`; HEAP_CLASSES when none is. */
static uint32_t heap_first_class(uint32_t from) {
    for (uint32_t w = from / 64u; w < HEAP_MAP_WORDS; ++w) {
        uint64_t bits = g_heap_map[w];
        if (w == from / 64u) {
            bits &= ~0ull << (from % 64u);
        }
        if (bits != 0u) {
            return w * 64u + (uint32_t)__builtin_ctzll(bits);
        }
    }
    return HEAP_CLASSES;
}

/* Pushes free block `b` of `size` bytes onto its class's list. */
static void heap_push(heap_block_t* b, uint64_t size) {
    uint32_t c = heap_class(size);
    heap_block_t* head = g_heap_class[c];
    if (head) {
        heap_free_checked(head);
        if (head->prev) {
            __builtin_trap();
        }
        head->prev = b;
    }
    b->next = head;
    b->prev = 0;
    g_heap_class[c] = b;
    g_heap_map[c / 64u] |= 1ull << (c % 64u);
}

/* Takes free block `b` of `size` bytes off its class's list. */
static void heap_unlink(heap_block_t* b, uint64_t size) {
    uint32_t c = heap_class(size);
    heap_block_t* next = b->next;
    heap_block_t* prev = b->prev;
    if (prev) {
        heap_free_checked(prev);
        if (prev->next != b || g_heap_class[c] == b) {
            __builtin_trap();
        }
    } else if (g_heap_class[c] != b) {
        __builtin_trap();
    }
    if (next) {
        heap_free_checked(next);
        if (next->prev != b) {
            __builtin_trap();
        }
        next->prev = prev;
    }
    if (prev) {
        prev->next = next;
    } else {
        g_heap_class[c] = next;
        if (!next) {
            g_heap_map[c / 64u] &= ~(1ull << (c % 64u));
        }
    }
}

/* A block of at least `need` bytes off the lists, the rest of a larger one
 * left free when it can hold a block; NULL when no class has one. */
static void* heap_take(uint64_t need) {
    uint32_t c = heap_class(need);
    if (c >= HEAP_CLASSES || !g_heap_class[c] || heap_free_checked(g_heap_class[c]) < need) {
        c = heap_first_class(heap_class(heap_fit_size(need)));
    }
    if (c >= HEAP_CLASSES) {
        return 0;
    }
    heap_block_t* b = g_heap_class[c];
    uint64_t size = heap_free_checked(b);
    if (size < need || heap_class(size) != c) {
        __builtin_trap();
    }
    heap_unlink(b, size);
    heap_block_t* after = heap_after(b, size);
    uint64_t prev_free = b->size & HEAP_PREV_FREE;
    if (size - need >= HEAP_MIN_BLOCK) {
        heap_block_t* rest = heap_at(heap_offset(b) + need);
        rest->size = (size - need) | HEAP_FREE;
        after->prev_size = size - need;
        heap_push(rest, size - need);
        size = need;
    } else {
        after->size &= ~HEAP_PREV_FREE;
    }
    b->size = size | prev_free;
    return (uint8_t*)b + HEAP_HEADER;
}

/* Adds the arena [offset, offset + bytes) of the linear memory to the heap,
 * one free block and its end marker; 0 when it cannot hold `need` bytes. */
static int heap_add_arena(uint32_t offset, uint64_t bytes, uint64_t need) {
    if (offset == 0u || !wasmos_nbridge_range_ok(offset, bytes)) {
        return 0;
    }
    /* The facade's allocator aligns a block for wasm; blocks need HEAP_ALIGN. */
    uint64_t skew = (HEAP_ALIGN - (offset & (HEAP_ALIGN - 1u))) & (HEAP_ALIGN - 1u);
    if (bytes < skew + need + HEAP_HEADER) {
        return 0;
    }
    uint64_t size = (bytes - skew - HEAP_HEADER) & ~(HEAP_ALIGN - 1u);
    heap_block_t* b = heap_at(offset + skew);
    heap_block_t* end = heap_at(offset + skew + size);
    end->size = HEAP_PREV_FREE;
    end->prev_size = size;
    b->size = size | HEAP_FREE;
    heap_push(b, size);
    return 1;
}

void* wasmos_nbridge_malloc(size_t size) {
    if (size > WASMOS_NLIB_LINMEM_LIMIT) {
        return 0;
    }
    g_heap_linmem = wasmos_nbridge_linmem();
    uint64_t need = (((uint64_t)size + HEAP_ALIGN - 1u) & ~(HEAP_ALIGN - 1u)) + HEAP_HEADER;
    if (need < HEAP_MIN_BLOCK) {
        need = HEAP_MIN_BLOCK;
    }
    void* p = heap_take(need);
    if (p || !wasmos_nbridge_on_fiber()) {
        return p;
    }
    /* An arena whose block lands in the class heap_take looks in first: room
     * for the rounded size, the alignment skew and the end marker. */
    uint64_t want = heap_fit_size(need) + HEAP_ALIGN + HEAP_HEADER;
    if (want < HEAP_ARENA_BYTES) {
        want = HEAP_ARENA_BYTES;
    }
    uint64_t arena = wasmos_nbridge_callback(WASMOS_NLIB_CB_ARENA, &want, 1u);
    /* The callback ran wasm code, which may have moved nothing but may have
     * rewritten any header; the base is the process's one linear memory. */
    g_heap_linmem = wasmos_nbridge_linmem();
    if (!heap_add_arena((uint32_t)arena, arena >> 32, need)) {
        return 0;
    }
    return heap_take(need);
}

void* wasmos_nbridge_calloc(size_t count, size_t size) {
    if (size != 0u && count > WASMOS_NLIB_LINMEM_LIMIT / size) {
        return 0;
    }
    void* p = wasmos_nbridge_malloc(count * size);
    if (p) {
        __builtin_memset(p, 0, count * size);
    }
    return p;
}

void wasmos_nbridge_free(void* ptr) {
    if (!ptr) {
        return;
    }
    g_heap_linmem = wasmos_nbridge_linmem();
    heap_block_t* b = (heap_block_t*)(void*)((uint8_t*)ptr - HEAP_HEADER);
    uint64_t size = heap_checked(b);
    uint64_t flags = b->size & HEAP_FLAGS;
    heap_block_t* after = heap_after(b, size);
    /* A block freed twice, or one whose neighbour holds it free, is forged. */
    if ((flags & HEAP_FREE) != 0u || (after->size & HEAP_PREV_FREE) != 0u) {
        __builtin_trap();
    }
    if ((flags & HEAP_PREV_FREE) != 0u) {
        uint64_t at = heap_offset(b);
        uint64_t prev_size = b->prev_size;
        if (prev_size > at) {
            __builtin_trap();
        }
        heap_block_t* prev = heap_at(at - prev_size);
        if (heap_free_checked(prev) != prev_size) {
            __builtin_trap();
        }
        heap_unlink(prev, prev_size);
        b = prev;
        size += prev_size;
    }
    if ((after->size & ~HEAP_FLAGS) != 0u) {
        uint64_t after_size = heap_checked(after);
        if ((after->size & HEAP_FREE) != 0u) {
            heap_unlink(after, after_size);
            size += after_size;
            after = heap_after(b, size);
        }
    }
    b->size = size | HEAP_FREE;
    after->prev_size = size;
    after->size |= HEAP_PREV_FREE;
    heap_push(b, size);
}

#ifdef WASMOS_NBRIDGE_HEAP_TEST_SEAMS
/* Forgets every arena: the heap of a payload that has not allocated yet. */
void wasmos_nbridge_heap_reset(void) {
    for (uint32_t i = 0; i < HEAP_CLASSES; ++i) {
        g_heap_class[i] = 0;
    }
    for (uint32_t i = 0; i < HEAP_MAP_WORDS; ++i) {
        g_heap_map[i] = 0;
    }
}
#endif
