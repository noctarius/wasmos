/* test_ktable.c - the chunked kernel table (ktable.h).
 *
 * ktable.c and kmem.c are compiled in for real over the host-heap slab stub;
 * WASMOS_KTABLE_TEST_SEAMS supplies the allocation-failure knob. The cases pin
 * what the process and thread tables rely on: every element is initialised
 * before it can be read, an element's address never changes as the table grows
 * (directory copies included), indices past the capacity read as NULL, a failed
 * grow leaves the table as it was, and a reader on another thread that walks
 * the table while it grows sees only published, initialised elements at
 * addresses that never move. */
#define _POSIX_C_SOURCE 200809L /* sched_yield under -std=c11 */
#include "ktable.h"

#include <pthread.h>
#include <sched.h>
#include <stdint.h>
#include <stdio.h>

#include "test_shuffle.h"

extern uint32_t g_ktable_test_fail_alloc;
extern uint32_t g_ktable_test_allocs_before_fail;

#define MAGIC 0x6b746162u

/* An element bigger than a cache line and not a multiple of one, so the
 * rounding to KTABLE_ELEM_ALIGN is exercised. */
typedef struct {
    uint32_t magic;
    uint32_t index_plus_one; /* stamped by the writer after publication, 0 before */
    uint8_t pad[90];
} elem_t;

static uint32_t g_inits;

static void init_elem(void* p) {
    elem_t* e = (elem_t*)p;
    e->magic = MAGIC;
    g_inits++;
}

static int test_init_rejects_zero_sizes(void) {
    ktable_t t;
    if (ktable_init(&t, 0, 4, init_elem) == 0)
        return __LINE__;
    if (ktable_capacity(&t) != 0 || ktable_at(&t, 0) != 0)
        return __LINE__;
    if (ktable_init(&t, sizeof(elem_t), 0, init_elem) == 0)
        return __LINE__;
    if (ktable_capacity(&t) != 0 || ktable_at(&t, 0) != 0)
        return __LINE__;
    return 0;
}

static int test_init_publishes_one_initialised_chunk(void) {
    ktable_t t;
    g_inits = 0;
    if (ktable_init(&t, sizeof(elem_t), 8, init_elem) != 0)
        return __LINE__;
    if (ktable_capacity(&t) != 8 || g_inits != 8)
        return __LINE__;
    for (uint32_t i = 0; i < 8; ++i) {
        elem_t* e = (elem_t*)ktable_at(&t, i);
        if (!e || e->magic != MAGIC || e->index_plus_one != 0)
            return __LINE__;
        if (((uintptr_t)e % KTABLE_ELEM_ALIGN) != 0)
            return __LINE__;
    }
    if (ktable_at(&t, 8) != 0)
        return __LINE__;
    return 0;
}

/* Grows well past the first directory's room, so the directory is copied
 * several times, and checks every element keeps its address and contents. */
static int test_growth_never_moves_an_element(void) {
    enum { CHUNK = 3, CHUNKS = 40 };
    elem_t* seen[CHUNK * CHUNKS];
    ktable_t t;
    if (ktable_init(&t, sizeof(elem_t), CHUNK, init_elem) != 0)
        return __LINE__;
    for (uint32_t c = 1; c < CHUNKS; ++c) {
        for (uint32_t i = 0; i < ktable_capacity(&t); ++i) {
            elem_t* e = (elem_t*)ktable_at(&t, i);
            if (e->index_plus_one == 0) {
                e->index_plus_one = i + 1u;
                seen[i] = e;
            }
        }
        if (ktable_grow(&t) != 0)
            return __LINE__;
        if (ktable_capacity(&t) != (c + 1u) * CHUNK)
            return __LINE__;
    }
    for (uint32_t i = 0; i < (CHUNKS - 1u) * CHUNK; ++i) {
        elem_t* e = (elem_t*)ktable_at(&t, i);
        if (e != seen[i] || e->magic != MAGIC || e->index_plus_one != i + 1u)
            return __LINE__;
    }
    for (uint32_t i = (CHUNKS - 1u) * CHUNK; i < CHUNKS * CHUNK; ++i) {
        elem_t* e = (elem_t*)ktable_at(&t, i);
        if (!e || e->magic != MAGIC || e->index_plus_one != 0)
            return __LINE__;
    }
    return 0;
}

/* A grow that cannot allocate the chunk, or (on a full directory) that gets
 * the chunk but not the bigger directory, changes nothing. */
static int test_failed_grow_leaves_the_table_unchanged(void) {
    ktable_t t;
    if (ktable_init(&t, sizeof(elem_t), 2, init_elem) != 0)
        return __LINE__;
    /* Fill the first directory (room 4) so the next grow needs a new one. */
    for (uint32_t c = 1; c < 4; ++c) {
        if (ktable_grow(&t) != 0)
            return __LINE__;
    }
    elem_t* first = (elem_t*)ktable_at(&t, 0);
    g_ktable_test_fail_alloc = 1;
    int rc = ktable_grow(&t);
    g_ktable_test_fail_alloc = 0;
    if (rc == 0)
        return __LINE__;
    if (ktable_capacity(&t) != 8 || ktable_at(&t, 8) != 0 || ktable_at(&t, 0) != first)
        return __LINE__;
    /* The chunk is allocated, the bigger directory is not. */
    g_ktable_test_fail_alloc = 1;
    g_ktable_test_allocs_before_fail = 1;
    rc = ktable_grow(&t);
    g_ktable_test_fail_alloc = 0;
    if (rc == 0 || g_ktable_test_allocs_before_fail != 0)
        return __LINE__;
    if (ktable_capacity(&t) != 8 || ktable_at(&t, 8) != 0 || ktable_at(&t, 0) != first)
        return __LINE__;
    if (ktable_grow(&t) != 0 || ktable_capacity(&t) != 10 || ktable_at(&t, 0) != first)
        return __LINE__;

    ktable_t empty;
    g_ktable_test_fail_alloc = 1;
    rc = ktable_init(&empty, sizeof(elem_t), 2, init_elem);
    g_ktable_test_fail_alloc = 0;
    if (rc == 0 || ktable_capacity(&empty) != 0 || ktable_at(&empty, 0) != 0)
        return __LINE__;
    return 0;
}

/* One writer grows the table to GROW_TO chunks while READERS threads walk it
 * without a lock. A reader must never see an element that is NULL below the
 * capacity it read, uninitialised, or at a different address than the first
 * time it saw that index. */
#define READERS 3
#define GROW_TO 512u
#define RCHUNK 2u

static ktable_t g_shared;
static volatile int g_writer_done;

typedef struct {
    elem_t** first_seen;
    uint32_t failures;
    uint64_t reads;
} reader_t;

static void* reader_main(void* arg) {
    reader_t* r = (reader_t*)arg;
    for (;;) {
        int done = __atomic_load_n(&g_writer_done, __ATOMIC_ACQUIRE);
        uint32_t cap = ktable_capacity(&g_shared);
        for (uint32_t i = 0; i < cap; ++i) {
            elem_t* e = (elem_t*)ktable_at(&g_shared, i);
            r->reads++;
            if (!e || __atomic_load_n(&e->magic, __ATOMIC_RELAXED) != MAGIC) {
                r->failures++;
                continue;
            }
            if (!r->first_seen[i]) {
                r->first_seen[i] = e;
            } else if (r->first_seen[i] != e) {
                r->failures++;
            }
        }
        if (done) {
            break;
        }
    }
    return 0;
}

static int test_readers_walk_safely_while_the_table_grows(void) {
    static elem_t* first_seen[READERS][GROW_TO * RCHUNK];
    reader_t readers[READERS];
    pthread_t threads[READERS];

    if (ktable_init(&g_shared, sizeof(elem_t), RCHUNK, init_elem) != 0)
        return __LINE__;
    g_writer_done = 0;
    for (uint32_t r = 0; r < READERS; ++r) {
        for (uint32_t i = 0; i < GROW_TO * RCHUNK; ++i) {
            first_seen[r][i] = 0;
        }
        readers[r].first_seen = first_seen[r];
        readers[r].failures = 0;
        readers[r].reads = 0;
        if (pthread_create(&threads[r], 0, reader_main, &readers[r]) != 0)
            return __LINE__;
    }
    for (uint32_t c = 1; c < GROW_TO; ++c) {
        if (ktable_grow(&g_shared) != 0)
            return __LINE__;
        /* Hand the CPU to the readers, so each grow lands mid-walk. */
        sched_yield();
    }
    __atomic_store_n(&g_writer_done, 1, __ATOMIC_RELEASE);
    uint32_t failures = 0;
    uint64_t reads = 0;
    for (uint32_t r = 0; r < READERS; ++r) {
        pthread_join(threads[r], 0);
        failures += readers[r].failures;
        reads += readers[r].reads;
    }
    printf("  %u readers, %llu element reads during growth to %u elements, %u bad\n",
           (unsigned)READERS,
           (unsigned long long)reads,
           ktable_capacity(&g_shared),
           failures);
    if (failures != 0 || ktable_capacity(&g_shared) != GROW_TO * RCHUNK)
        return __LINE__;
    return 0;
}

int main(void) {
    static const wasmos_test_case_t cases[] = {
        WASMOS_TEST_CASE(test_init_rejects_zero_sizes),
        WASMOS_TEST_CASE(test_init_publishes_one_initialised_chunk),
        WASMOS_TEST_CASE(test_growth_never_moves_an_element),
        WASMOS_TEST_CASE(test_failed_grow_leaves_the_table_unchanged),
        WASMOS_TEST_CASE(test_readers_walk_safely_while_the_table_grows),
    };
    if (wasmos_test_run_all(cases, (int)(sizeof(cases) / sizeof(cases[0]))) != 0) {
        return 1;
    }
    return 0;
}
