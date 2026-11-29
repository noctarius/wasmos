/* kernel_mbedtls.c - the platform functions kernel_mbedtls_config.h binds
 * mbedTLS to.
 *
 * Allocation: blocks of up to KMBED_SLAB_MAX bytes come from the kernel heap's
 * slab (kmem); larger ones -- RSA bignums and their exponentiation tables, 128
 * to about 3 KiB for keys up to 4096 bits -- from a pool of fixed blocks
 * reserved once, on first use, so a verification on the spawn path does not
 * cost a frame-allocator round trip per bignum. The pool is shared by every
 * caller; its lock is held only to take or return a block, never across a
 * verification. When no block fits or none is free, the allocation falls back
 * to kmem (counted, kernel_mbedtls_pool_stats). calloc's zeroing is done here.
 *
 * snprintf is reached only from string helpers the kernel never calls, and
 * writes nothing. Zeroizing writes through a volatile pointer, so the clearing
 * of key material is not optimized away. */
#include <stdint.h>

#include "kmem.h"
#include "string.h"
#include "sync/spinlock.h"

#include "kernel_mbedtls.h"
#include "kernel_mbedtls_config.h"

/* The largest allocation kmem's slab serves; above it kmem takes whole pages. */
#define KMBED_SLAB_MAX 128u
/* The pool: small blocks for most bignums, large ones for the widest
 * intermediates of a 4096-bit operation. One verification of a 2048-bit
 * signature holds about 20 blocks above the slab size at its peak. */
#define KMBED_SMALL_BYTES 768u
#define KMBED_SMALL_COUNT 48u
#define KMBED_LARGE_BYTES 3072u
#define KMBED_LARGE_COUNT 8u
#define KMBED_POOL_BYTES                                                                           \
    (KMBED_SMALL_BYTES * KMBED_SMALL_COUNT + KMBED_LARGE_BYTES * KMBED_LARGE_COUNT)

static uint8_t* g_pool;       /* KMBED_POOL_BYTES, small blocks first; NULL until first use */
static uint64_t g_small_used; /* bit i: small block i is handed out */
static uint8_t g_large_used;  /* bit i: large block i is handed out */
static uint32_t g_fallbacks;
static ksync_spinlock_t g_pool_lock; /* zero storage is unlocked; no init */

_Static_assert(KMBED_SMALL_COUNT <= 64u && KMBED_LARGE_COUNT <= 8u,
               "the pool's bitmaps hold its block counts");

static uint32_t kmbed_popcount(uint64_t v) {
    uint32_t n = 0;
    while (v) {
        v &= v - 1u;
        ++n;
    }
    return n;
}

void kernel_mbedtls_pool_stats(uint32_t* in_use, uint32_t* fallbacks) {
    ksync_spinlock_lock(&g_pool_lock);
    if (in_use) {
        *in_use = kmbed_popcount(g_small_used) + kmbed_popcount(g_large_used);
    }
    if (fallbacks) {
        *fallbacks = g_fallbacks;
    }
    ksync_spinlock_unlock(&g_pool_lock);
}

/* Reserve the pool once. The reservation runs outside the lock; a caller that
 * loses the race returns its reservation. Returns 1 when the pool exists. */
static int kmbed_pool_ready(void) {
    ksync_spinlock_lock(&g_pool_lock);
    int ready = g_pool != NULL;
    ksync_spinlock_unlock(&g_pool_lock);
    if (ready) {
        return 1;
    }
    uint8_t* pool = (uint8_t*)kmem_alloc(KMBED_POOL_BYTES);
    if (!pool) {
        return 0;
    }
    ksync_spinlock_lock(&g_pool_lock);
    if (!g_pool) {
        g_pool = pool;
        pool = NULL;
    }
    ksync_spinlock_unlock(&g_pool_lock);
    if (pool) {
        kmem_free(pool);
    }
    return 1;
}

/* A free pool block of at least `bytes`, taken; NULL when none. */
static void* kmbed_pool_take(size_t bytes) {
    void* p = NULL;
    ksync_spinlock_lock(&g_pool_lock);
    if (bytes <= KMBED_SMALL_BYTES) {
        for (uint32_t i = 0; i < KMBED_SMALL_COUNT && !p; ++i) {
            if ((g_small_used & (1ull << i)) == 0u) {
                g_small_used |= 1ull << i;
                p = g_pool + (size_t)i * KMBED_SMALL_BYTES;
            }
        }
    }
    if (!p && bytes <= KMBED_LARGE_BYTES) {
        uint8_t* large = g_pool + (size_t)KMBED_SMALL_BYTES * KMBED_SMALL_COUNT;
        for (uint32_t i = 0; i < KMBED_LARGE_COUNT && !p; ++i) {
            if ((g_large_used & (1u << i)) == 0u) {
                g_large_used = (uint8_t)(g_large_used | (1u << i));
                p = large + (size_t)i * KMBED_LARGE_BYTES;
            }
        }
    }
    if (!p) {
        g_fallbacks++;
    }
    ksync_spinlock_unlock(&g_pool_lock);
    return p;
}

/* Return `ptr` to the pool: 1 when it was a pool block, 0 when it is not. */
static int kmbed_pool_give(void* ptr) {
    uint8_t* p = (uint8_t*)ptr;
    int mine = 0;
    ksync_spinlock_lock(&g_pool_lock);
    if (g_pool && p >= g_pool && p < g_pool + KMBED_POOL_BYTES) {
        size_t off = (size_t)(p - g_pool);
        size_t small_end = (size_t)KMBED_SMALL_BYTES * KMBED_SMALL_COUNT;
        if (off < small_end) {
            g_small_used &= ~(1ull << (off / KMBED_SMALL_BYTES));
        } else {
            g_large_used =
                (uint8_t)(g_large_used & ~(1u << ((off - small_end) / KMBED_LARGE_BYTES)));
        }
        mine = 1;
    }
    ksync_spinlock_unlock(&g_pool_lock);
    return mine;
}

void* kernel_mbedtls_calloc(size_t nmemb, size_t size) {
    if (nmemb != 0u && size > SIZE_MAX / nmemb) {
        return NULL;
    }
    size_t bytes = nmemb * size;
    void* p = NULL;
    if (bytes > KMBED_SLAB_MAX) {
        if (kmbed_pool_ready()) {
            p = kmbed_pool_take(bytes);
        } else {
            ksync_spinlock_lock(&g_pool_lock);
            g_fallbacks++;
            ksync_spinlock_unlock(&g_pool_lock);
        }
    }
    if (!p) {
        p = kmem_alloc(bytes ? bytes : 1u);
    }
    if (p) {
        memset(p, 0, bytes);
    }
    return p;
}

void kernel_mbedtls_free(void* ptr) {
    if (ptr && !kmbed_pool_give(ptr)) {
        kmem_free(ptr);
    }
}

void mbedtls_platform_zeroize(void* buf, size_t len) {
    volatile uint8_t* p = (volatile uint8_t*)buf;
    for (size_t i = 0; i < len; ++i) {
        p[i] = 0u;
    }
}

int kernel_mbedtls_snprintf(char* buf, size_t size, const char* fmt, ...) {
    (void)fmt;
    if (buf && size) {
        buf[0] = '\0';
    }
    return 0;
}
