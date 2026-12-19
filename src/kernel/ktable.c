/* ktable.c - Chunked kernel table with stable elements and lock-free readers
 * (ktable.h). */
#include "ktable.h"

#include <stddef.h>

#include "kmem.h"
#include "string.h"

#define KTABLE_DIR_FIRST_ROOM 4u

#ifdef WASMOS_KTABLE_TEST_SEAMS
/* Test seam, compiled only under WASMOS_KTABLE_TEST_SEAMS: while
 * g_ktable_test_fail_alloc is non-zero, every allocation of a chunk or a
 * directory fails, after the next g_ktable_test_allocs_before_fail of them
 * (counted down) succeed. A host test reaches the out-of-memory arms that
 * kmem's early arena otherwise hides; letting one allocation through reaches
 * the arm where the chunk was allocated and the bigger directory was not. */
uint32_t g_ktable_test_fail_alloc;
uint32_t g_ktable_test_allocs_before_fail;
#endif

static void* ktable_kmem_alloc(size_t bytes) {
#ifdef WASMOS_KTABLE_TEST_SEAMS
    if (g_ktable_test_fail_alloc) {
        if (g_ktable_test_allocs_before_fail == 0) {
            return 0;
        }
        g_ktable_test_allocs_before_fail--;
    }
#endif
    return kmem_alloc(bytes);
}

/* kmem_alloc aligns to 8 bytes; a chunk is over-allocated and aligned up to
 * KTABLE_ELEM_ALIGN. Chunks are never freed once published, so the raw block
 * need not be remembered. */
static uint8_t* ktable_alloc_chunk(const ktable_t* table, uint8_t** raw_out) {
    size_t bytes = (size_t)table->elem_size * table->chunk_elems + KTABLE_ELEM_ALIGN;
    uint8_t* raw = (uint8_t*)ktable_kmem_alloc(bytes);
    if (!raw) {
        return 0;
    }
    memset(raw, 0, bytes);
    *raw_out = raw;
    uintptr_t aligned =
        ((uintptr_t)raw + KTABLE_ELEM_ALIGN - 1u) & ~(uintptr_t)(KTABLE_ELEM_ALIGN - 1u);
    return (uint8_t*)aligned;
}

static ktable_dir_t* ktable_alloc_dir(uint32_t room) {
    ktable_dir_t* dir =
        (ktable_dir_t*)ktable_kmem_alloc(sizeof(ktable_dir_t) + (size_t)room * sizeof(uint8_t*));
    if (!dir) {
        return 0;
    }
    dir->room = room;
    dir->chunks = 0;
    for (uint32_t i = 0; i < room; ++i) {
        dir->chunk[i] = 0;
    }
    return dir;
}

int ktable_init(ktable_t* table, uint32_t elem_size, uint32_t chunk_elems,
                void (*init_elem)(void* elem)) {
    if (!table) {
        return -1;
    }
    table->dir = 0;
    table->init_elem = init_elem;
    table->chunk_elems = chunk_elems;
    table->elem_size = (elem_size + KTABLE_ELEM_ALIGN - 1u) & ~(uint32_t)(KTABLE_ELEM_ALIGN - 1u);
    if (elem_size == 0 || chunk_elems == 0) {
        return -1;
    }
    return ktable_grow(table);
}

uint32_t ktable_capacity(const ktable_t* table) {
    const ktable_dir_t* dir = __atomic_load_n(&table->dir, __ATOMIC_ACQUIRE);
    if (!dir) {
        return 0;
    }
    return __atomic_load_n(&dir->chunks, __ATOMIC_ACQUIRE) * table->chunk_elems;
}

void* ktable_at(const ktable_t* table, uint32_t index) {
    const ktable_dir_t* dir = __atomic_load_n(&table->dir, __ATOMIC_ACQUIRE);
    if (!dir) {
        return 0;
    }
    uint32_t chunk = index / table->chunk_elems;
    if (chunk >= __atomic_load_n(&dir->chunks, __ATOMIC_ACQUIRE)) {
        return 0;
    }
    return dir->chunk[chunk] + (size_t)(index % table->chunk_elems) * table->elem_size;
}

int ktable_grow(ktable_t* table) {
    uint8_t* raw = 0;
    uint8_t* chunk = 0;
    ktable_dir_t* dir = table->dir;
    ktable_dir_t* bigger = 0;

    if (table->elem_size == 0 || table->chunk_elems == 0) {
        return -1;
    }
    chunk = ktable_alloc_chunk(table, &raw);
    if (!chunk) {
        return -1;
    }
    if (table->init_elem) {
        for (uint32_t i = 0; i < table->chunk_elems; ++i) {
            table->init_elem(chunk + (size_t)i * table->elem_size);
        }
    }
    if (!dir || dir->chunks == dir->room) {
        bigger = ktable_alloc_dir(dir ? dir->room * 2u : KTABLE_DIR_FIRST_ROOM);
        if (!bigger) {
            kmem_free(raw);
            return -1;
        }
        if (dir) {
            for (uint32_t i = 0; i < dir->chunks; ++i) {
                bigger->chunk[i] = dir->chunk[i];
            }
            bigger->chunks = dir->chunks;
        }
        /* The chunk goes in before the directory is published, so the new
         * directory is complete when a reader first sees it. The old one is
         * kept (ktable.h, STORAGE). */
        bigger->chunk[bigger->chunks] = chunk;
        bigger->chunks++;
        __atomic_store_n(&table->dir, bigger, __ATOMIC_RELEASE);
        return 0;
    }
    /* Room in the live directory: the pointer first, then the count that makes
     * it visible. */
    dir->chunk[dir->chunks] = chunk;
    __atomic_store_n(&dir->chunks, dir->chunks + 1u, __ATOMIC_RELEASE);
    return 0;
}
