/* qsort.c - ISO C qsort, in an object of its own: it references nothing else in
 * libc, so a module that links only qsort from libc.a (a Zig module through -lc)
 * pulls neither the allocator nor stdio. */
#include <stddef.h>
#include <stdlib.h>

static void swap_bytes(unsigned char* a, unsigned char* b, size_t size) {
    while (size--) {
        unsigned char t = *a;
        *a++ = *b;
        *b++ = t;
    }
}

/* Moves element `root` down the max-heap of `count` elements until neither child
 * is larger. */
static void sift_down(unsigned char* base, size_t root, size_t count, size_t size,
                      int (*compare)(const void*, const void*)) {
    for (;;) {
        size_t child = 2u * root + 1u;
        if (child >= count) {
            return;
        }
        if (child + 1u < count && compare(base + child * size, base + (child + 1u) * size) < 0) {
            child++;
        }
        if (compare(base + root * size, base + child * size) >= 0) {
            return;
        }
        swap_bytes(base + root * size, base + child * size, size);
        root = child;
    }
}

void qsort(void* base, size_t count, size_t size, int (*compare)(const void*, const void*)) {
    unsigned char* b = (unsigned char*)base;
    if (!b || !compare || count < 2u || size == 0u) {
        return;
    }
    for (size_t i = count / 2u; i-- > 0u;) {
        sift_down(b, i, count, size, compare);
    }
    for (size_t end = count - 1u; end > 0u; --end) {
        swap_bytes(b, b + end * size, size);
        sift_down(b, 0u, end, size, compare);
    }
}
