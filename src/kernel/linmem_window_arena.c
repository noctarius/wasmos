/* linmem_window_arena.c - per-process window arenas (linmem_window_arena.h).
 *
 * A hashmap keyed by pid holds each process's ranges as a list of disjoint,
 * non-touching [start, end) pairs; adding a range merges every pair it touches.
 * Processes hold a handful of ranges (one per stretch of windows placed above
 * the formal size), so the lists are scanned linearly. */

#include "linmem_window_arena.h"

#include "hashmap.h"
#include "list.h"
#include "sync/spinlock.h"

typedef struct {
    uint32_t start;
    uint32_t end;
} arena_range_t;

typedef struct {
    list_t ranges; /* arena_range_t */
    int ready;
} arena_t;

static hashmap_t g_arenas;
static int g_arenas_ready;
/* Guards g_arenas and every list in it. */
static ksync_spinlock_t g_arena_lock;

/* The arena of `pid`, created when `create` is set. Called with the lock held. */
static arena_t* arena_of(uint32_t pid, int create) {
    if (!g_arenas_ready) {
        if (!create || hashmap_init(&g_arenas, sizeof(arena_t), 16) != 0) {
            return 0;
        }
        g_arenas_ready = 1;
    }
    arena_t* a =
        create ? (arena_t*)hashmap_put(&g_arenas, pid) : (arena_t*)hashmap_get(&g_arenas, pid);
    if (a && !a->ready) {
        if (list_init(&a->ranges, sizeof(arena_range_t), LIST_IMPL_LINKED, 0) != 0) {
            (void)hashmap_remove(&g_arenas, pid);
            return 0;
        }
        a->ready = 1;
    }
    return a;
}

int linmem_arena_add(uint32_t pid, uint32_t start, uint32_t end) {
    if (end <= start) {
        return -1;
    }
    int rc = -1;
    ksync_spinlock_lock(&g_arena_lock);
    arena_t* a = arena_of(pid, 1);
    if (a) {
        /* The first range [start, end) touches becomes the union and every
         * other touching range is folded into it, so a merge allocates nothing
         * and cannot lose space. Only a range touching none needs a new node;
         * if that allocation fails the arena is unchanged. Ranges are disjoint
         * and non-touching, so the ranges the union touches are exactly those
         * [start, end) touches. */
        list_iter_t it;
        arena_range_t* keep = 0;
        uint32_t lo = start;
        uint32_t hi = end;
        arena_range_t* r = (arena_range_t*)list_first(&a->ranges, &it);
        while (r) {
            if (r->start <= end && start <= r->end) {
                if (r->start < lo) {
                    lo = r->start;
                }
                if (r->end > hi) {
                    hi = r->end;
                }
                if (!keep) {
                    keep = r;
                } else if (r != keep) {
                    (void)list_remove(&a->ranges, r);
                    r = (arena_range_t*)list_first(&a->ranges, &it);
                    continue;
                }
            }
            r = (arena_range_t*)list_next(&it);
        }
        if (!keep) {
            keep = (arena_range_t*)list_alloc(&a->ranges);
        }
        if (keep) {
            keep->start = lo;
            keep->end = hi;
            rc = 0;
        }
    }
    ksync_spinlock_unlock(&g_arena_lock);
    return rc;
}

int linmem_arena_find(uint32_t pid, uint32_t size, uint32_t step, uint32_t bias,
                      linmem_arena_accept_fn accept, void* user, uint32_t* out) {
    if (size == 0 || step == 0 || !accept || !out) {
        return -1;
    }
    int found = 0;
    uint32_t best = 0;
    ksync_spinlock_lock(&g_arena_lock);
    arena_t* a = arena_of(pid, 0);
    if (a) {
        list_iter_t it;
        for (arena_range_t* r = (arena_range_t*)list_first(&a->ranges, &it); r;
             r = (arena_range_t*)list_next(&it)) {
            const uint64_t first = (((uint64_t)r->start + bias + step - 1u) / step) * step - bias;
            for (uint64_t off = first; off + size <= r->end; off += step) {
                if (found && off >= best) {
                    break;
                }
                if (accept(user, (uint32_t)off)) {
                    best = (uint32_t)off;
                    found = 1;
                    break;
                }
            }
        }
    }
    ksync_spinlock_unlock(&g_arena_lock);
    if (found) {
        *out = best;
    }
    return found ? 0 : -1;
}

void linmem_arena_release_pid(uint32_t pid) {
    ksync_spinlock_lock(&g_arena_lock);
    arena_t* a = g_arenas_ready ? (arena_t*)hashmap_get(&g_arenas, pid) : 0;
    if (a) {
        if (a->ready) {
            list_destroy(&a->ranges);
        }
        (void)hashmap_remove(&g_arenas, pid);
    }
    ksync_spinlock_unlock(&g_arena_lock);
}
