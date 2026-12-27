/* stdlib.c - WASM malloc/free: bump allocator with a free-list for reuse,
 * growing WASM memory pages on demand via __builtin_wasm_memory_grow */
#include "stdlib.h"

#include <stddef.h>
#include <stdint.h>
#include "string.h"

extern uint8_t __heap_base;
extern uint8_t __heap_end;

typedef struct heap_block {
    size_t size;
    int free;
    struct heap_block* next;
} heap_block_t;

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

static heap_block_t* g_heap_head = NULL;
static uint32_t g_heap_cursor = 0;
static uint32_t g_heap_limit = 0;
static int g_heap_ready = 0;

static size_t heap_align(size_t v) {
    const size_t a = sizeof(void*);
    return (v + (a - 1u)) & ~(a - 1u);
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
    g_heap_cursor = addr_cast(uint32_t, &__heap_base);
    g_heap_limit = addr_cast(uint32_t, &__heap_end);
    if (g_heap_limit < g_heap_cursor)
        g_heap_limit = g_heap_cursor;
    g_heap_head = NULL;
    g_heap_ready = 1;
}

/* Make [*start, *start + total) heap memory, moving *start up when it has to.
 * memory.grow appends pages at the CURRENT end of linear memory, which is past
 * g_heap_limit whenever the kernel committed a mapping above the heap; the
 * range in between belongs to the mapping, so the heap resumes at the end and
 * never hands that range out. Returns 0, or -1 when memory cannot grow. */
static int heap_extend(uint32_t* start, uint32_t total) {
    uint64_t end = (uint64_t)*start + total;
    if (end <= g_heap_limit)
        return 0;
    for (;;) {
        uint64_t mem_end = (uint64_t)__builtin_wasm_memory_size(0) * 65536u;
        if (mem_end > g_heap_limit) {
            uint64_t resume = (mem_end + (sizeof(void*) - 1u)) & ~(uint64_t)(sizeof(void*) - 1u);
            if (resume > 0xFFFFFFFFu)
                return -1;
            *start = (uint32_t)resume;
            end = resume + total;
            g_heap_limit = (uint32_t)mem_end;
            if (end <= g_heap_limit)
                return 0;
        }
        if (end > 0x100000000ull)
            return -1;
        size_t pages = (size_t)((end - g_heap_limit + 65535u) / 65536u);
        size_t old = __builtin_wasm_memory_grow(0, pages);
        if (old == (size_t)-1)
            return -1;
        /* The pages land at the end that was current at the call; if that was
         * not the heap's limit, someone committed memory in between, and the
         * loop resumes above it instead. */
        if ((uint64_t)old * 65536u == g_heap_limit) {
            g_heap_limit += (uint32_t)(pages * 65536u);
            return 0;
        }
    }
}

/* Bump-allocate a new block of at least payload_size bytes from the heap. */
static heap_block_t* heap_request_block(size_t payload_size) {
    if (payload_size > (size_t)(-1) - sizeof(heap_block_t))
        return NULL;
    const size_t total = heap_align(sizeof(heap_block_t) + payload_size);
    if (total > 0xFFFFFFFFu)
        return NULL;
    uint32_t start =
        (g_heap_cursor + (uint32_t)(sizeof(void*) - 1u)) & ~(uint32_t)(sizeof(void*) - 1u);
    if ((uint64_t)start + total > 0xFFFFFFFFu)
        return NULL;
    if (heap_extend(&start, (uint32_t)total) != 0)
        return NULL;
    heap_block_t* blk = ptr_cast(heap_block_t, start);
    blk->size = payload_size;
    blk->free = 0;
    blk->next = NULL;
    g_heap_cursor = start + (uint32_t)total;
    return blk;
}

static void heap_split_block(heap_block_t* blk, size_t want) {
    if (!blk)
        return;
    const size_t aligned_want = heap_align(want);
    const size_t aligned_have = heap_align(blk->size);
    if (aligned_have <= aligned_want + sizeof(heap_block_t) + sizeof(void*))
        return;
    uint8_t* base = (uint8_t*)(void*)blk;
    heap_block_t* next = (heap_block_t*)(void*)(base + sizeof(heap_block_t) + aligned_want);
    next->size = aligned_have - aligned_want - sizeof(heap_block_t);
    next->free = 1;
    next->next = blk->next;
    blk->size = aligned_want;
    blk->next = next;
}

static void heap_coalesce(void) {
    heap_block_t* cur = g_heap_head;
    while (cur && cur->next) {
        uint8_t* cur_end = (uint8_t*)(void*)cur + sizeof(heap_block_t) + heap_align(cur->size);
        if (cur->free && cur->next->free && cur_end == (uint8_t*)(void*)cur->next) {
            cur->size = heap_align(cur->size) + sizeof(heap_block_t) + heap_align(cur->next->size);
            cur->next = cur->next->next;
            continue;
        }
        cur = cur->next;
    }
}

void* malloc(size_t size) {
    if (size == 0)
        size = 1;
    if (app_heap())
        return g_app_malloc(size);
    heap_init();
    size = heap_align(size);

    heap_block_t* cur = g_heap_head;
    heap_block_t* prev = NULL;
    while (cur) {
        if (cur->free && cur->size >= size) {
            cur->free = 0;
            heap_split_block(cur, size);
            return (void*)((uint8_t*)(void*)cur + sizeof(heap_block_t));
        }
        prev = cur;
        cur = cur->next;
    }

    heap_block_t* blk = heap_request_block(size);
    if (!blk)
        return NULL;
    if (!g_heap_head) {
        g_heap_head = blk;
    } else {
        prev->next = blk;
    }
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
    blk->free = 1;
    heap_coalesce();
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

void* realloc(void* ptr, size_t size) {
    if (!ptr)
        return malloc(size);
    if (size == 0) {
        free(ptr);
        return NULL;
    }
    if (app_heap())
        return g_app_realloc(ptr, size);
    heap_block_t* blk = (heap_block_t*)(void*)((uint8_t*)ptr - sizeof(heap_block_t));
    size = heap_align(size);
    if (blk->size >= size) {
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
