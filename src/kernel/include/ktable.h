/* ktable.h - A kernel table of fixed-size elements that grows by chunks and
 * never moves an element (docs/architecture/35-kernel-object-tables.md,
 * "Tables read without a lock").
 *
 * The process and thread tables need what idtable does not give: a reader that
 * takes no lock (process_find_by_pid in the dispatch path), and element
 * pointers that stay valid for the life of the kernel (cpu_local caches a
 * process_t* and a thread_t*). An element is addressed by its index, which is
 * stable too; the table's own owner decides what a free element is.
 *
 * STORAGE. Elements live in chunks of `chunk_elems`, each one kmem_alloc that
 * is never freed. A directory of chunk pointers maps index / chunk_elems to its
 * chunk. When the directory is full, ktable_grow publishes a larger copy and
 * keeps the old one: a reader may still be walking it, and nothing tells the
 * table when it has finished. The directories kept add up to less than the
 * live one, so the cost is bounded by twice the final directory.
 *
 * CONCURRENCY. ktable_at and ktable_capacity take no lock and may run on any
 * CPU at any time, including during a ktable_grow. ktable_grow is serialised
 * by its caller's lock: two concurrent grows corrupt the directory. A chunk's
 * elements are initialised (init_elem) before the chunk is published, so a
 * reader never sees an uninitialised element. */
#ifndef WASMOS_KTABLE_H
#define WASMOS_KTABLE_H

#include <stdint.h>

typedef struct ktable_dir {
    uint32_t room;    /* slots in chunk[] */
    uint32_t chunks;  /* chunk[] entries published; read with acquire */
    uint8_t* chunk[]; /* chunk[i] holds elements i*chunk_elems .. +chunk_elems-1 */
} ktable_dir_t;

typedef struct {
    uint32_t elem_size;   /* bytes per element, rounded up to KTABLE_ELEM_ALIGN */
    uint32_t chunk_elems; /* elements per chunk */
    void (*init_elem)(void* elem);
    ktable_dir_t* dir; /* the live directory; read with acquire */
} ktable_t;

/* Element and chunk alignment: a cache line, so no element shares one with its
 * neighbour's chunk header and any field alignment a context type needs fits. */
#define KTABLE_ELEM_ALIGN 64u

/* Prepares `table` and allocates its first chunk, so a table that initialised
 * holds at least `chunk_elems` elements. `init_elem` (may be NULL: elements
 * then start zeroed) runs once on every element before it is published.
 * Returns 0, or -1 for a zero size or a failed allocation, leaving the table
 * empty (capacity 0) but safe to read. */
int ktable_init(ktable_t* table, uint32_t elem_size, uint32_t chunk_elems,
                void (*init_elem)(void* elem));

/* Elements published so far: indices below it are valid for ktable_at. Never
 * decreases. Lock-free. */
uint32_t ktable_capacity(const ktable_t* table);

/* The element at `index`, or NULL at or past ktable_capacity. Lock-free; the
 * pointer is valid for the life of the kernel. */
void* ktable_at(const ktable_t* table, uint32_t index);

/* Adds one chunk. The caller holds the lock that serialises growth. Returns 0,
 * or -1 when no memory is left for the chunk or a larger directory (the table
 * is unchanged). */
int ktable_grow(ktable_t* table);

#endif
