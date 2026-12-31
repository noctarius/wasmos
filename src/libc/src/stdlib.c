/* stdlib.c - WASM malloc/free: a bump allocator with an address-ordered block
 * list and a free list for reuse, growing WASM memory pages on demand via
 * __builtin_wasm_memory_grow.
 *
 * Every operation is O(1) in the number of blocks except malloc's first-fit
 * walk, which visits free blocks only: free coalesces with the two address
 * neighbours alone, and a new block is appended at the list's tail. A block
 * header is the only per-block state, so walking it touches one cache line
 * per block.
 *
 * Every payload is aligned to HEAP_ALIGN, the max_align_t alignment C11
 * 7.22.3 requires of malloc, calloc and realloc: a block starts on a HEAP_ALIGN
 * boundary, its header is a multiple of HEAP_ALIGN long, and its payload size
 * is one too, so the next block in memory starts on a boundary again. */
#include "stdlib.h"

#include <stddef.h>
#include <stdint.h>
#include "string.h"

#ifdef WASMOS_LIBC_HEAP_TEST_SEAMS
/* The host unit test (tests/unit/test_libc_heap.c) supplies the heap's range
 * and the memory.size/memory.grow pair over an arena of its own. */
extern uintptr_t wasmos_heap_test_base(void);
extern uintptr_t wasmos_heap_test_end(void);
extern size_t wasmos_heap_test_memory_size(void);
extern size_t wasmos_heap_test_memory_grow(size_t pages);
#define HEAP_BASE_ADDR() wasmos_heap_test_base()
#define HEAP_END_ADDR() wasmos_heap_test_end()
#define HEAP_MEMORY_SIZE() wasmos_heap_test_memory_size()
#define HEAP_MEMORY_GROW(pages) wasmos_heap_test_memory_grow(pages)
#else
extern uint8_t __heap_base;
extern uint8_t __heap_end;
#define HEAP_BASE_ADDR() addr_cast(uintptr_t, &__heap_base)
#define HEAP_END_ADDR() addr_cast(uintptr_t, &__heap_end)
#define HEAP_MEMORY_SIZE() __builtin_wasm_memory_size(0)
#define HEAP_MEMORY_GROW(pages) __builtin_wasm_memory_grow(0, (pages))
#endif

/* The alignment of every payload: alignof(max_align_t), 16 for clang's wasm32
 * target. Also used where max_align_t is smaller (the host build of the unit
 * tests), so every build hands out the same layout. A power of two. */
#define HEAP_ALIGN 16u
_Static_assert(HEAP_ALIGN >= _Alignof(max_align_t), "malloc must align to max_align_t");
_Static_assert((HEAP_ALIGN & (HEAP_ALIGN - 1u)) == 0, "HEAP_ALIGN is a power of two");

/* One block of the heap, followed by its payload. `size` is the payload's
 * length, a multiple of HEAP_ALIGN. The header itself is aligned to, and so
 * padded to a multiple of, HEAP_ALIGN (32 bytes on wasm32, 48 on a 64-bit
 * host), which puts the payload on a HEAP_ALIGN boundary. `next`/`prev` link every block in
 * address order (two neighbours in the list are adjacent in memory unless
 * memory grown for someone else lies between them, heap_extend);
 * `free_next`/`free_prev` link the free blocks and are meaningful only while
 * `free` is set. */
typedef struct heap_block {
    _Alignas(HEAP_ALIGN) size_t size;
    int free;
    struct heap_block* next;
    struct heap_block* prev;
    struct heap_block* free_next;
    struct heap_block* free_prev;
} heap_block_t;
_Static_assert(sizeof(heap_block_t) % HEAP_ALIGN == 0, "a header keeps its payload aligned");

#if defined(__wasm__) && defined(__PIC__)
/* libc.wlp only (docs/architecture/41-dynamic-libraries.md, "Consumers in
 * Other Languages"): a main module whose language runtime owns the memory
 * above its __heap_base (TinyGo, AssemblyScript) exports that runtime's
 * allocator under these names, and every allocation in the link set is then
 * the runtime's, this library's own included, so two allocators never grow the
 * same memory. A link set whose main module exports none binds them to 0
 * (weak), and libc's own heap serves. They are only ever called through their
 * addresses (GOT.func entries): a direct call would make each a weak function
 * import, which leaves the library's AOT binary unusable in every link set
 * without them. */
extern void* __wasmos_app_malloc(size_t size) __attribute__((weak));
extern void __wasmos_app_free(void* ptr) __attribute__((weak));
extern void* __wasmos_app_realloc(void* ptr, size_t size) __attribute__((weak));

static void* (*volatile const g_app_malloc)(size_t) = __wasmos_app_malloc;
static void (*volatile const g_app_free)(void*) = __wasmos_app_free;
static void* (*volatile const g_app_realloc)(void*, size_t) = __wasmos_app_realloc;
#else
/* libc.a, and the host build of the unit tests: the program's allocator is
 * this one. */
static void* (*const g_app_malloc)(size_t) = NULL;
static void (*const g_app_free)(void*) = NULL;
static void* (*const g_app_realloc)(void*, size_t) = NULL;
#endif

static int app_heap(void) {
    return g_app_malloc != NULL && g_app_free != NULL && g_app_realloc != NULL;
}

static heap_block_t* g_heap_tail = NULL;
static heap_block_t* g_free_head = NULL;
static uintptr_t g_heap_cursor = 0;
static uintptr_t g_heap_limit = 0;
static int g_heap_ready = 0;

#ifdef WASMOS_LIBC_HEAP_TEST_SEAMS
/* Forget every block: the next malloc starts the heap afresh at the range the
 * seams report. */
void wasmos_heap_test_reset(void);
void wasmos_heap_test_reset(void) {
    g_heap_ready = 0;
}
#endif

/* Rounds `v` up to a multiple of HEAP_ALIGN. The caller keeps `v` at most
 * SIZE_MAX - (HEAP_ALIGN - 1). */
static size_t heap_align(size_t v) {
    return (v + (HEAP_ALIGN - 1u)) & ~(size_t)(HEAP_ALIGN - 1u);
}

/* The heap owns linear memory from __heap_base to g_heap_limit, and nothing
 * above it it did not grow itself. Linear memory is not the heap's alone: the
 * kernel commits pages of its own when it places a transfer-buffer mapping
 * (xfer_buffer_map), at the end of what is committed, and those pages are the
 * mapping's. So the heap starts from the module's INITIAL memory (wasm-ld's
 * __heap_end), never from memory.size, which may already cover a mapping made
 * before the first malloc. */
static void heap_init(void) {
    if (g_heap_ready)
        return;
    g_heap_cursor = HEAP_BASE_ADDR();
    g_heap_limit = HEAP_END_ADDR();
    if (g_heap_limit < g_heap_cursor)
        g_heap_limit = g_heap_cursor;
    g_heap_tail = NULL;
    g_free_head = NULL;
    g_heap_ready = 1;
}

/* Make [*start, *start + total) heap memory, moving *start up when it has to.
 * memory.grow appends pages at the CURRENT end of linear memory, which is past
 * g_heap_limit whenever the kernel committed a mapping above the heap; the
 * range in between belongs to the mapping, so the heap resumes at the end and
 * never hands that range out. g_heap_limit moves only on success, together
 * with the caller's cursor moving to *start + total, so the heap never owns a
 * range below its limit that lies above the cursor and is not its own.
 * Returns 0, or -1 when memory cannot grow, with g_heap_limit and *start as
 * they were. */
static int heap_extend(uintptr_t* start, uintptr_t total) {
    uint64_t end = (uint64_t)*start + total;
    if (end <= g_heap_limit)
        return 0;
    uint64_t at = *start;
    uint64_t limit = g_heap_limit;
    for (;;) {
        uint64_t mem_end = (uint64_t)HEAP_MEMORY_SIZE() * 65536u;
        if (mem_end > limit) {
            uint64_t resume = (mem_end + (HEAP_ALIGN - 1u)) & ~(uint64_t)(HEAP_ALIGN - 1u);
            if (resume > UINTPTR_MAX)
                return -1;
            at = resume;
            end = resume + total;
            limit = mem_end;
        }
        if (end - 1u > UINTPTR_MAX)
            return -1;
        size_t pages = (size_t)((end - limit + 65535u) / 65536u);
        size_t old = HEAP_MEMORY_GROW(pages);
        if (old == (size_t)-1)
            return -1;
        /* The pages land at the end that was current at the call; if that was
         * not the heap's limit, someone committed memory in between, and the
         * loop resumes above it instead. */
        if ((uint64_t)old * 65536u == limit) {
            g_heap_limit = (uintptr_t)(limit + (uint64_t)pages * 65536u);
            *start = (uintptr_t)at;
            return 0;
        }
    }
}

static uint8_t* heap_payload_end(heap_block_t* blk) {
    return (uint8_t*)(void*)blk + sizeof(heap_block_t) + blk->size;
}

/* Whether `blk` and the block after it in the list touch in memory. */
static int heap_adjacent(heap_block_t* blk) {
    return blk->next && heap_payload_end(blk) == (uint8_t*)(void*)blk->next;
}

static void free_list_push(heap_block_t* blk) {
    blk->free = 1;
    blk->free_prev = NULL;
    blk->free_next = g_free_head;
    if (g_free_head)
        g_free_head->free_prev = blk;
    g_free_head = blk;
}

static void free_list_remove(heap_block_t* blk) {
    if (blk->free_prev)
        blk->free_prev->free_next = blk->free_next;
    else
        g_free_head = blk->free_next;
    if (blk->free_next)
        blk->free_next->free_prev = blk->free_prev;
    blk->free = 0;
    blk->free_next = NULL;
    blk->free_prev = NULL;
}

/* Put `nb` into the address list right after `blk`. */
static void heap_link_after(heap_block_t* blk, heap_block_t* nb) {
    nb->prev = blk;
    nb->next = blk->next;
    if (blk->next)
        blk->next->prev = nb;
    else
        g_heap_tail = nb;
    blk->next = nb;
}

/* Absorb the block after `blk` into `blk` when that block is free and touches
 * it; the absorbed block leaves the free list. `blk` keeps its own free-list
 * membership. The absorbed header keeps `free` set, so a repeated free of its
 * payload is ignored (free) until the memory is handed out and overwritten. */
static void heap_absorb_next(heap_block_t* blk) {
    heap_block_t* nb = blk->next;
    if (!nb || !nb->free || !heap_adjacent(blk))
        return;
    free_list_remove(nb);
    nb->free = 1;
    blk->size += sizeof(heap_block_t) + nb->size;
    blk->next = nb->next;
    if (nb->next)
        nb->next->prev = blk;
    else
        g_heap_tail = blk;
}

/* Bump-allocate a new block for payload_size bytes, a multiple of HEAP_ALIGN,
 * from the heap and append it to the address list. The block starts at the
 * cursor rounded up to HEAP_ALIGN (the heap base need not be aligned). */
static heap_block_t* heap_request_block(size_t payload_size) {
    if (payload_size > (size_t)(-1) - sizeof(heap_block_t))
        return NULL;
    const size_t total = sizeof(heap_block_t) + payload_size;
    uintptr_t start =
        (g_heap_cursor + (uintptr_t)(HEAP_ALIGN - 1u)) & ~(uintptr_t)(HEAP_ALIGN - 1u);
    if (start < g_heap_cursor)
        return NULL;
    if ((uint64_t)start + total - 1u > UINTPTR_MAX)
        return NULL;
    if (heap_extend(&start, (uintptr_t)total) != 0)
        return NULL;
    heap_block_t* blk = ptr_cast(heap_block_t, start);
    blk->size = payload_size;
    blk->free = 0;
    blk->next = NULL;
    blk->prev = g_heap_tail;
    blk->free_next = NULL;
    blk->free_prev = NULL;
    if (g_heap_tail)
        g_heap_tail->next = blk;
    g_heap_tail = blk;
    g_heap_cursor = start + (uintptr_t)total;
    return blk;
}

/* Shrink the in-use `blk` to `want` payload bytes (a multiple of HEAP_ALIGN)
 * when the rest can hold a block of its own with a payload of at least
 * HEAP_ALIGN; the rest becomes a free block, merged with a free block after
 * it. Both sizes stay multiples of HEAP_ALIGN, so the rest starts aligned. */
static void heap_split_block(heap_block_t* blk, size_t want) {
    const size_t aligned_want = heap_align(want);
    if (blk->size < aligned_want + sizeof(heap_block_t) + HEAP_ALIGN)
        return;
    uint8_t* base = (uint8_t*)(void*)blk;
    heap_block_t* rest = (heap_block_t*)(void*)(base + sizeof(heap_block_t) + aligned_want);
    rest->size = blk->size - aligned_want - sizeof(heap_block_t);
    blk->size = aligned_want;
    heap_link_after(blk, rest);
    free_list_push(rest);
    heap_absorb_next(rest);
}

void* malloc(size_t size) {
    if (size == 0)
        size = 1;
    if (app_heap())
        return g_app_malloc(size);
    heap_init();
    if (size > (size_t)(-1) - (HEAP_ALIGN - 1u))
        return NULL;
    size = heap_align(size);

    for (heap_block_t* cur = g_free_head; cur; cur = cur->free_next) {
        if (cur->size >= size) {
            free_list_remove(cur);
            heap_split_block(cur, size);
            return (void*)((uint8_t*)(void*)cur + sizeof(heap_block_t));
        }
    }

    heap_block_t* blk = heap_request_block(size);
    if (!blk)
        return NULL;
    return (void*)((uint8_t*)(void*)blk + sizeof(heap_block_t));
}

void free(void* ptr) {
    if (!ptr)
        return;
    if (app_heap()) {
        g_app_free(ptr);
        return;
    }
    uint8_t* p = (uint8_t*)ptr;
    heap_block_t* blk = (heap_block_t*)(void*)(p - sizeof(heap_block_t));
    /* A repeated free: linking the block a second time would corrupt the free
     * list and hand it out twice. */
    if (blk->free)
        return;
    free_list_push(blk);
    heap_absorb_next(blk);
    heap_block_t* prev = blk->prev;
    if (prev && prev->free && heap_adjacent(prev))
        heap_absorb_next(prev);
}

void* calloc(size_t nmemb, size_t size) {
    if (nmemb == 0 || size == 0)
        return malloc(1);
    if (nmemb > ((size_t)-1) / size)
        return NULL;
    size_t total = nmemb * size;
    void* ptr = malloc(total);
    if (!ptr)
        return NULL;
    memset(ptr, 0, total);
    return ptr;
}

/* Grows in place into a free block that follows and touches it when the two
 * together are large enough; otherwise moves. */
void* realloc(void* ptr, size_t size) {
    if (!ptr)
        return malloc(size);
    if (size == 0) {
        free(ptr);
        return NULL;
    }
    if (app_heap())
        return g_app_realloc(ptr, size);
    if (size > (size_t)(-1) - (HEAP_ALIGN - 1u))
        return NULL;
    heap_block_t* blk = (heap_block_t*)(void*)((uint8_t*)ptr - sizeof(heap_block_t));
    size = heap_align(size);
    if (blk->size >= size) {
        heap_split_block(blk, size);
        return ptr;
    }
    heap_block_t* nb = blk->next;
    if (nb && nb->free && heap_adjacent(blk) &&
        blk->size + sizeof(heap_block_t) + nb->size >= size) {
        heap_absorb_next(blk);
        heap_split_block(blk, size);
        return ptr;
    }
    void* n = malloc(size);
    if (!n)
        return NULL;
    memcpy(n, ptr, blk->size);
    free(ptr);
    return n;
}

static int is_space(char ch) {
    switch (ch) {
    case ' ':
    case '\t':
    case '\n':
    case '\r':
    case '\f':
    case '\v':
        return 1;
    default:
        return 0;
    }
}

static int digit_value(char ch) {
    if (ch >= '0' && ch <= '9') {
        return ch - '0';
    }
    if (ch >= 'a' && ch <= 'z') {
        return 10 + (ch - 'a');
    }
    if (ch >= 'A' && ch <= 'Z') {
        return 10 + (ch - 'A');
    }
    return -1;
}

int abs(int value) {
    if (value < 0) {
        return -value;
    }
    return value;
}

long labs(long value) {
    if (value < 0) {
        return -value;
    }
    return value;
}

long long llabs(long long value) {
    if (value < 0) {
        return -value;
    }
    return value;
}

/* The body of strtol and strtoll: parses as their contract states into a
 * magnitude no larger than `pos_limit` (or pos_limit + 1 for a negative value),
 * saturating beyond it. Returns the magnitude; *negative and *overflow report
 * the sign and the saturation. */
static unsigned long long parse_signed(const char* s, char** endptr, int base,
                                       unsigned long long pos_limit, int* negative, int* overflow) {
    const char* p = s;
    int consumed = 0;
    *negative = 0;
    *overflow = 0;

    if (!p) {
        if (endptr) {
            *endptr = NULL;
        }
        return 0;
    }

    while (is_space(*p)) {
        p++;
    }

    if (*p == '+' || *p == '-') {
        *negative = (*p == '-');
        p++;
    }

    if (base == 0) {
        if (p[0] == '0' && (p[1] == 'x' || p[1] == 'X')) {
            base = 16;
            p += 2;
        } else if (p[0] == '0') {
            base = 8;
            p++;
        } else {
            base = 10;
        }
    } else if (base == 16 && p[0] == '0' && (p[1] == 'x' || p[1] == 'X')) {
        p += 2;
    }

    if (base < 2 || base > 36) {
        if (endptr) {
            *endptr = (char*)s;
        }
        return 0;
    }

    unsigned long long uvalue = 0;
    const unsigned long long limit = *negative ? pos_limit + 1u : pos_limit;
    while (*p) {
        int digit = digit_value(*p);
        if (digit < 0 || digit >= base) {
            break;
        }
        consumed = 1;
        if (!*overflow) {
            unsigned long long ubase = (unsigned long long)base;
            if (uvalue > (limit - (unsigned long long)digit) / ubase) {
                *overflow = 1;
            } else {
                uvalue = uvalue * ubase + (unsigned long long)digit;
            }
        }
        p++;
    }

    if (endptr) {
        *endptr = (char*)(consumed ? p : s);
    }
    return uvalue;
}

long strtol(const char* s, char** endptr, int base) {
    const unsigned long long pos_limit = (unsigned long)(-1L) >> 1; /* LONG_MAX */
    int negative;
    int overflow;
    unsigned long long v = parse_signed(s, endptr, base, pos_limit, &negative, &overflow);
    if (overflow) {
        return negative ? (long)(~(unsigned long)pos_limit) : (long)pos_limit;
    }
    return negative ? (long)(0u - (unsigned long)v) : (long)v;
}

long long strtoll(const char* s, char** endptr, int base) {
    const unsigned long long pos_limit = (unsigned long long)(-1LL) >> 1; /* LLONG_MAX */
    int negative;
    int overflow;
    unsigned long long v = parse_signed(s, endptr, base, pos_limit, &negative, &overflow);
    if (overflow) {
        return negative ? (long long)~pos_limit : (long long)pos_limit;
    }
    return negative ? (long long)(0u - v) : (long long)v;
}

int atoi(const char* s) {
    return (int)strtol(s, NULL, 10);
}

long atol(const char* s) {
    return strtol(s, NULL, 10);
}

double strtod(const char* s, char** endptr) {
    const char* p = s;
    unsigned long long mantissa = 0;
    int mantissa_digits = 0;
    int exp10 = 0;
    int digits = 0;
    int negative = 0;
    double value;

    if (!s) {
        if (endptr) {
            *endptr = NULL;
        }
        return 0.0;
    }
    while (is_space(*p)) {
        p++;
    }
    if (*p == '-' || *p == '+') {
        negative = *p == '-';
        p++;
    }
    /* Digits past the 19th no longer fit the mantissa; they only scale it. */
    while (*p >= '0' && *p <= '9') {
        if (mantissa_digits < 19) {
            mantissa = mantissa * 10u + (unsigned long long)(*p - '0');
            if (mantissa != 0) {
                mantissa_digits++;
            }
        } else {
            exp10++;
        }
        digits++;
        p++;
    }
    if (*p == '.') {
        p++;
        while (*p >= '0' && *p <= '9') {
            if (mantissa_digits < 19) {
                mantissa = mantissa * 10u + (unsigned long long)(*p - '0');
                if (mantissa != 0) {
                    mantissa_digits++;
                }
                exp10--;
            }
            digits++;
            p++;
        }
    }
    if (digits == 0) {
        if (endptr) {
            *endptr = (char*)s;
        }
        return 0.0;
    }
    if (*p == 'e' || *p == 'E') {
        const char* e = p + 1;
        int exp_negative = 0;
        int exp_value = 0;
        if (*e == '-' || *e == '+') {
            exp_negative = *e == '-';
            e++;
        }
        if (*e >= '0' && *e <= '9') {
            while (*e >= '0' && *e <= '9') {
                if (exp_value < 10000) {
                    exp_value = exp_value * 10 + (*e - '0');
                }
                e++;
            }
            exp10 += exp_negative ? -exp_value : exp_value;
            p = e;
        }
    }
    value = (double)mantissa;
    while (exp10 > 0 && value != 0.0) {
        value *= 10.0;
        exp10--;
        if (value > 1.7976931348623157e308) {
            break;
        }
    }
    while (exp10 < 0 && value != 0.0) {
        value /= 10.0;
        exp10++;
    }
    if (endptr) {
        *endptr = (char*)p;
    }
    return negative ? -value : value;
}

double atof(const char* s) {
    return strtod(s, NULL);
}

/* Declared in string.h; defined here because it allocates, and string.c is
 * also linked into native services that have no guest heap. */
char* strdup(const char* s) {
    size_t len;
    char* copy;

    if (!s) {
        return NULL;
    }
    len = strlen(s) + 1u;
    copy = (char*)malloc(len);
    if (copy) {
        memcpy(copy, s, len);
    }
    return copy;
}
