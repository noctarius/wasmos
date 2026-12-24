/* shim.c - Platform shim for the wasm3 interpreter library.
 * Provides malloc/free, printf, and other libc-like symbols that wasm3
 * expects from its host environment, bridging between wasm3's requirements
 * and the kernel's minimal libc and slab allocator. */
#include <stddef.h>
#include "klog.h"
#include <stdint.h>
#include <stdarg.h>
#include <stdio.h>
#include "process.h"
#include "physmem.h"
#include "physmap.h"
#include "paging.h"
#include "memory.h"
#include "shim.h"
#include "linmem_slots.h"
#include "sync/spinlock.h"
#include "list.h"
#include "cpu_local.h"

/* Arena tuning, all per process.
 * DEFAULT_PAGES: chunk size used when wasm3_heap_configure is given 0 (4 MiB).
 * MIN_PAGES:     floor on any configured size and on a chunk the grow loop will
 *                accept, so a shrinking retry cannot degenerate to a useless chunk.
 * ALIGN:         alignment of an ordinary allocation; large ones are page-aligned
 *                instead so they can be remapped to devices.
 * MAX_BYTES:     hard ceiling on committed arena per process, matching the 2 GiB
 *                dedicated linear-memory VA slot stride.
 * MAX_CHUNKS:    fixed chunk-array length; exhausting it fails the allocation. */
#define WASM3_HEAP_DEFAULT_PAGES 1024u
#define WASM3_HEAP_MIN_PAGES 32u
#define WASM3_HEAP_ALIGN 16u
#define WASM3_HEAP_MAX_BYTES (2ULL * 1024ULL * 1024ULL * 1024ULL)
#define WASM3_HEAP_MAX_CHUNKS 64u

/* One contiguous physical run of the arena. `base` is its physmap alias
 * phys_to_virt(phys) and `offset` the bump frontier within it: bytes
 * below `offset` are handed out, bytes above are free. Only the tail chunk is ever
 * bumped. */
typedef struct {
    uint64_t phys;
    uint8_t* base;
    size_t size;
    size_t offset;
} wasm3_heap_chunk_t;

typedef struct {
    uint32_t pid;
    size_t preferred_chunk_size;
    size_t max_size;
    size_t committed_size;
    uint32_t chunk_count;
    /* Dedicated-VA linear-memory slot.  WASM linear memory lives in a
     * reserved-VA slot (linmem_slots), not the physmap chunk arena, so its
     * base is pinned for the process lifetime and it grows by committing tail
     * pages (never relocates).  linmem_slot == LINMEM_SLOT_NONE until reserved. */
    uint32_t linmem_slot;
    uint64_t linmem_va_base;         /* slot VA base */
    uint64_t linmem_block;           /* returned block ptr (== M3MemoryHeader*) */
    uint64_t linmem_committed_pages; /* pages committed into the slot so far */
    uint64_t linmem_max_pages;       /* commit ceiling (reservation cap) */
    /* The allocator grows by appending chunks. Allocation only advances the
     * tail chunk, which keeps the implementation simple and deterministic while
     * still allowing large heaps without one giant contiguous reservation. */
    wasm3_heap_chunk_t chunks[WASM3_HEAP_MAX_CHUNKS];
} wasm3_heap_slot_t;

/* Header immediately preceding every pointer this allocator returns. `size` is the
 * requested byte count, `total` the aligned bytes consumed including this header, and
 * `start` the block's offset within its chunk — which is what lets free() recognise the
 * most recent allocation and rewind the frontier. */
typedef struct {
    size_t size;
    size_t total;
    size_t start;
} wasm3_heap_block_t;

/* One arena per process, found by search rather than indexed by pid. A slot with pid 0
 * is free and is reused; the table is a chunked list (list.h, LIST_IMPL_ARRAY_CHUNK)
 * that grows when every slot is taken and never removes one, so a slot pointer stays
 * valid. Created on first use. A process whose slot cannot be had (no memory to grow
 * the table) gets no arena and its allocations fail. */
static list_t g_wasm3_heaps;
static uint8_t g_wasm3_heaps_ready;
#define WASM3_HEAPS_CHUNK 8u
/* Protects g_wasm3_heaps globally — covers slot lookup AND allocation so
 * two CPUs cannot race on the same slot or the same chunk->offset. */
static ksync_spinlock_t g_wasm3_heap_lock;
/* g_wasm3_runtime_lock intentionally stays absent: a global gate held across
 * m3_Call deadlocks when a WASM process blocks on another WASM service.  Shared
 * side tables are protected where they live instead. */

static size_t align_up(size_t value, size_t align) {
    if (align == 0) {
        return value;
    }
    size_t mask = align - 1;
    return (value + mask) & ~mask;
}

static void wasm3_heap_slot_init(wasm3_heap_slot_t* slot, uint32_t pid) {
    if (!slot) {
        return;
    }
    slot->pid = pid;
    slot->preferred_chunk_size = (size_t)WASM3_HEAP_DEFAULT_PAGES * 4096u;
    slot->max_size = (size_t)WASM3_HEAP_MAX_BYTES;
    slot->committed_size = 0;
    slot->chunk_count = 0;
    slot->linmem_slot = LINMEM_SLOT_NONE;
    slot->linmem_va_base = 0;
    slot->linmem_block = 0;
    slot->linmem_committed_pages = 0;
    slot->linmem_max_pages = 0;
    for (uint32_t i = 0; i < WASM3_HEAP_MAX_CHUNKS; ++i) {
        slot->chunks[i].phys = 0;
        slot->chunks[i].base = 0;
        slot->chunks[i].size = 0;
        slot->chunks[i].offset = 0;
    }
}

static void wasm3_memset(void* dst, int value, size_t len) {
    uint8_t* p = (uint8_t*)dst;
    for (size_t i = 0; i < len; ++i) {
        p[i] = (uint8_t)value;
    }
}

static void wasm3_memcpy(void* dst, const void* src, size_t len) {
    uint8_t* d = (uint8_t*)dst;
    const uint8_t* s = (const uint8_t*)src;
    for (size_t i = 0; i < len; ++i) {
        d[i] = s[i];
    }
}

/* The slot of `pid`, or NULL. Caller holds g_wasm3_heap_lock. */
static wasm3_heap_slot_t* wasm3_heap_find_locked(uint32_t pid) {
    list_iter_t it;
    if (!g_wasm3_heaps_ready) {
        return 0;
    }
    for (wasm3_heap_slot_t* slot = (wasm3_heap_slot_t*)list_first(&g_wasm3_heaps, &it); slot;
         slot = (wasm3_heap_slot_t*)list_next(&it)) {
        if (slot->pid == pid) {
            return slot;
        }
    }
    return 0;
}

static wasm3_heap_slot_t* wasm3_heap_slot_for_pid(uint32_t pid) {
    if (pid == 0) {
        return 0;
    }
    wasm3_heap_slot_t* slot = wasm3_heap_find_locked(pid);
    if (slot) {
        return slot;
    }
    if (!g_wasm3_heaps_ready) {
        if (list_init(&g_wasm3_heaps,
                      (uint32_t)sizeof(wasm3_heap_slot_t),
                      LIST_IMPL_ARRAY_CHUNK,
                      WASM3_HEAPS_CHUNK) != 0) {
            return 0;
        }
        g_wasm3_heaps_ready = 1;
    }
    wasm3_heap_slot_t* empty = wasm3_heap_find_locked(0);
    if (!empty) {
        empty = (wasm3_heap_slot_t*)list_alloc(&g_wasm3_heaps);
    }
    if (empty) {
        wasm3_heap_slot_init(empty, pid);
    }
    return empty;
}

static wasm3_heap_slot_t* wasm3_heap_slot(void) {
    uint32_t bound = cpu_local()->wasm3_heap_bound_pid;
    uint32_t pid = bound ? bound : process_current_pid();
    return wasm3_heap_slot_for_pid(pid);
}

uint32_t wasm3_heap_bind_pid(uint32_t pid) {
    uint32_t previous_pid = cpu_local()->wasm3_heap_bound_pid;
    cpu_local()->wasm3_heap_bound_pid = pid;
    return previous_pid;
}

void wasm3_heap_restore_pid(uint32_t previous_pid) {
    cpu_local()->wasm3_heap_bound_pid = previous_pid;
}

/* Binds this CPU's wasm3 heap to pid for the duration of an m3_* call. The
 * preemption depth is left alone: the interpreter runs in ring 0, where
 * process_preempt_from_irq never switches away, and a guest that blocks or
 * yields in a host call leaves through process_yield, which saves the binding
 * with the thread and the dispatcher restores it wherever the thread resumes.
 * A level held here would stay on the CPU across that switch and be inherited
 * by every thread resumed on it (#803). */
uint32_t wasm3_runtime_enter(uint32_t pid) {
    return wasm3_heap_bind_pid(pid);
}

void wasm3_runtime_leave(uint32_t previous_pid) {
    wasm3_heap_restore_pid(previous_pid);
}

void wasm3_heap_configure(uint32_t pid, uint64_t initial_size, uint64_t max_size) {
    if (pid == 0) {
        return;
    }
    ksync_spinlock_lock(&g_wasm3_heap_lock);
    wasm3_heap_slot_t* slot = wasm3_heap_slot_for_pid(pid);
    if (slot) {
        size_t preferred = (size_t)initial_size;
        size_t limit = max_size == 0 ? (size_t)WASM3_HEAP_MAX_BYTES : (size_t)max_size;
        size_t minimum = (size_t)WASM3_HEAP_MIN_PAGES * 4096u;
        if (preferred == 0) {
            preferred = (size_t)WASM3_HEAP_DEFAULT_PAGES * 4096u;
        }
        if (preferred < minimum) {
            preferred = minimum;
        }
        if (limit < minimum) {
            limit = minimum;
        }
        if (limit > (size_t)WASM3_HEAP_MAX_BYTES) {
            limit = (size_t)WASM3_HEAP_MAX_BYTES;
        }
        if (preferred > limit) {
            preferred = limit;
        }
        slot->preferred_chunk_size = preferred;
        slot->max_size = limit;
    }
    ksync_spinlock_unlock(&g_wasm3_heap_lock);
}

static int wasm3_heap_grow(wasm3_heap_slot_t* slot, size_t min_total) {
    if (!slot || min_total == 0) {
        return -1;
    }
    if (slot->chunk_count >= WASM3_HEAP_MAX_CHUNKS) {
        return -1;
    }
    if (slot->committed_size >= slot->max_size) {
        return -1;
    }

    size_t remaining = slot->max_size - slot->committed_size;
    if (min_total > remaining) {
        return -1;
    }

    /* New chunks try to preserve the configured startup footprint and then grow
     * from the size of the previous chunk, capped by the per-process limit. */
    size_t target = slot->preferred_chunk_size;
    if (slot->chunk_count > 0) {
        size_t last_size = slot->chunks[slot->chunk_count - 1].size;
        if (last_size > target) {
            target = last_size;
        }
    }
    if (target < min_total) {
        target = min_total;
    }
    if (target > remaining) {
        target = remaining;
    }

    uint64_t min_pages = (uint64_t)((min_total + 4095u) / 4096u);
    if (min_pages < WASM3_HEAP_MIN_PAGES) {
        min_pages = WASM3_HEAP_MIN_PAGES;
    }

    uint64_t pages = (uint64_t)((target + 4095u) / 4096u);
    if (pages < min_pages) {
        pages = min_pages;
    }

    uint64_t phys = 0;
    while (pages >= min_pages) {
        phys = pfa_alloc_pages_below(pages, 0x100000000ULL);
        if (!phys) {
            phys = pfa_alloc_pages(pages);
        }
        if (phys) {
            wasm3_heap_chunk_t* chunk = &slot->chunks[slot->chunk_count++];
            chunk->phys = phys;
            chunk->base = ptr_cast(uint8_t, phys_to_virt(phys));
            chunk->size = (size_t)pages * 4096u;
            chunk->offset = 0;
            slot->committed_size += chunk->size;
            return 0;
        }
        if (pages == min_pages) {
            break;
        }
        pages /= 2u;
        if (pages < min_pages) {
            pages = min_pages;
        }
    }
    return -1;
}

static wasm3_heap_chunk_t* wasm3_heap_tail_chunk(wasm3_heap_slot_t* slot) {
    if (!slot || slot->chunk_count == 0) {
        return 0;
    }
    return &slot->chunks[slot->chunk_count - 1];
}

static wasm3_heap_chunk_t* wasm3_heap_chunk_for_ptr(wasm3_heap_slot_t* slot, const void* ptr,
                                                    uint32_t* out_index) {
    if (!slot || !ptr) {
        return 0;
    }
    uintptr_t addr = (uintptr_t)ptr;
    for (uint32_t i = 0; i < slot->chunk_count; ++i) {
        wasm3_heap_chunk_t* chunk = &slot->chunks[i];
        uintptr_t base = (uintptr_t)chunk->base;
        uintptr_t end = base + chunk->size;
        if (addr >= base && addr < end) {
            if (out_index) {
                *out_index = i;
            }
            return chunk;
        }
    }
    return 0;
}

static void wasm3_heap_release_empty_tail_chunks(wasm3_heap_slot_t* slot) {
    if (!slot) {
        return;
    }
    /* Empty tail chunks can be returned to the frame allocator immediately.
     * Interior holes are intentionally not compacted yet. */
    while (slot->chunk_count > 1) {
        wasm3_heap_chunk_t* chunk = &slot->chunks[slot->chunk_count - 1];
        if (!chunk->base || chunk->offset != 0) {
            break;
        }
        uint64_t pages = ((uint64_t)chunk->size + 4095ULL) / 4096ULL;
        pfa_free_pages(chunk->phys, pages);
        slot->committed_size -= chunk->size;
        chunk->phys = 0;
        chunk->base = 0;
        chunk->size = 0;
        chunk->offset = 0;
        slot->chunk_count--;
    }
}

static void* wasm3_alloc(size_t size, int zero) {
    if (size == 0) {
        return 0;
    }

    ksync_spinlock_lock(&g_wasm3_heap_lock);
    wasm3_heap_slot_t* slot = wasm3_heap_slot();
    if (!slot) {
        ksync_spinlock_unlock(&g_wasm3_heap_lock);
        return 0;
    }
    size_t total = align_up(sizeof(wasm3_heap_block_t) + size, WASM3_HEAP_ALIGN);
    /* Keep small allocations tightly packed but ensure larger buffers (notably
     * wasm3 linear memory) are page-aligned so they can be remapped to devices. */
    size_t align = WASM3_HEAP_ALIGN;
    if (size >= 4096u) {
        align = 4096u;
    }
    size_t header = sizeof(wasm3_heap_block_t);
    size_t skew = 0;
    /* wasm3 hostcalls receive the linear memory base as m3MemData(header),
     * i.e. (returned_ptr + sizeof(M3MemoryHeader)). Keep that data base page
     * aligned by skewing large allocations by 0x18. */
    if (align == 4096u) {
        skew = 0x18u;
    }
    wasm3_heap_chunk_t* chunk = wasm3_heap_tail_chunk(slot);
    size_t aligned_offset = 0;
    if (chunk) {
        aligned_offset = align_up(chunk->offset + header + skew, align);
        if (aligned_offset >= header + skew) {
            aligned_offset -= (header + skew);
        } else {
            aligned_offset = 0;
        }
    }
    if (!chunk || aligned_offset == 0 || aligned_offset + total > chunk->size) {
        /* Ensure new chunks account for the worst-case alignment slop. */
        if (wasm3_heap_grow(slot, total + align) != 0) {
            klog_printf("[wasm3-heap] grow failed pid=%016llx\n"
                        "[wasm3-heap] req=%016llx\n"
                        "[wasm3-heap] committed=%016llx\n"
                        "[wasm3-heap] limit=%016llx\n",
                        (unsigned long long)slot->pid,
                        (unsigned long long)size,
                        (unsigned long long)slot->committed_size,
                        (unsigned long long)slot->max_size);
            ksync_spinlock_unlock(&g_wasm3_heap_lock);
            return 0;
        }
        chunk = wasm3_heap_tail_chunk(slot);
        if (!chunk) {
            ksync_spinlock_unlock(&g_wasm3_heap_lock);
            return 0;
        }
        aligned_offset = align_up(chunk->offset + header + skew, align);
        if (aligned_offset < header + skew) {
            ksync_spinlock_unlock(&g_wasm3_heap_lock);
            return 0;
        }
        aligned_offset -= (header + skew);
        if (aligned_offset + total > chunk->size) {
            ksync_spinlock_unlock(&g_wasm3_heap_lock);
            return 0;
        }
    }

    wasm3_heap_block_t* block = (wasm3_heap_block_t*)(chunk->base + aligned_offset);
    block->size = size;
    block->total = total;
    block->start = aligned_offset;
    void* ptr = (uint8_t*)block + sizeof(wasm3_heap_block_t);
    chunk->offset = aligned_offset + total;
    ksync_spinlock_unlock(&g_wasm3_heap_lock);
    if (zero) {
        wasm3_memset(ptr, 0, size);
    }
    return ptr;
}

/* The C allocator wasm3 and its dependencies link against, served from the arena of
 * whichever pid this CPU is bound to (falling back to the running process).
 *
 * malloc:  uninitialised bytes, or 0 for a zero size or an arena that cannot grow.
 * calloc:  zeroed, with the nmemb*size product overflow-checked; 0 for a zero factor.
 * free:    returns storage only when the pointer is the newest allocation in the tail
 *          chunk — anything else leaves an interior hole that is never reclaimed, so
 *          this allocator is stack-like, not general purpose. A pointer into the
 *          dedicated linear-memory slot is routed to the slot release instead.
 * realloc: grows in place only for that same newest-allocation case; otherwise it
 *          allocates, copies and frees, so the returned pointer usually differs.
 *          realloc(p, 0) returns 0 WITHOUT freeing p, which is not the C contract.
 *
 * Every entry point takes the global arena lock; none of them blocks. */
void* malloc(size_t size) {
    return wasm3_alloc(size, 0);
}

void* calloc(size_t nmemb, size_t size) {
    if (nmemb == 0 || size == 0) {
        return 0;
    }
    size_t total = nmemb * size;
    if (size != 0 && total / size != nmemb) {
        return 0;
    }
    return wasm3_alloc(total, 1);
}

/* Forward declarations: dedicated-VA linmem helpers defined below (near
 * realloc); referenced here by free() and by wasm3_heap_release(). */
static int wasm3_ptr_in_linmem_slot(const void* p);
static void wasm3_linmem_free_slot_locked(wasm3_heap_slot_t* slot);

void free(void* ptr) {
    if (!ptr) {
        return;
    }
    /* Slot-backed linear memory: release the whole slot (decommit + free). */
    if (wasm3_ptr_in_linmem_slot(ptr)) {
        ksync_spinlock_lock(&g_wasm3_heap_lock);
        wasm3_heap_slot_t* lslot = wasm3_heap_slot();
        if (lslot && addr_cast(uint64_t, ptr) == lslot->linmem_block) {
            wasm3_linmem_free_slot_locked(lslot);
        }
        ksync_spinlock_unlock(&g_wasm3_heap_lock);
        return;
    }
    ksync_spinlock_lock(&g_wasm3_heap_lock);
    wasm3_heap_slot_t* slot = wasm3_heap_slot();
    if (!slot || slot->chunk_count == 0) {
        ksync_spinlock_unlock(&g_wasm3_heap_lock);
        return;
    }
    uint32_t chunk_index = 0;
    wasm3_heap_chunk_t* chunk = wasm3_heap_chunk_for_ptr(slot, ptr, &chunk_index);
    if (!chunk) {
        ksync_spinlock_unlock(&g_wasm3_heap_lock);
        return;
    }
    wasm3_heap_block_t* block = (wasm3_heap_block_t*)((uint8_t*)ptr - sizeof(wasm3_heap_block_t));
    /* Free is stack-like: only the most recent allocation in the tail chunk
     * shrinks the live frontier.  Freeing anything else leaves an interior hole
     * that is never reclaimed. */
    if (chunk_index + 1 == slot->chunk_count && block->start + block->total == chunk->offset) {
        chunk->offset = block->start;
        wasm3_heap_release_empty_tail_chunks(slot);
    }
    ksync_spinlock_unlock(&g_wasm3_heap_lock);
}

void wasm3_heap_release(uint32_t pid) {
    if (pid == 0) {
        return;
    }
    ksync_spinlock_lock(&g_wasm3_heap_lock);
    wasm3_heap_slot_t* slot = wasm3_heap_find_locked(pid);
    if (slot) {
        /* Release the dedicated-VA linear-memory slot before init clears the
         * bookkeeping (idempotent if the runtime already freed it). */
        wasm3_linmem_free_slot_locked(slot);
        for (uint32_t chunk_index = 0; chunk_index < slot->chunk_count; ++chunk_index) {
            wasm3_heap_chunk_t* chunk = &slot->chunks[chunk_index];
            if (!chunk->base || chunk->size == 0) {
                continue;
            }
            uint64_t pages = ((uint64_t)chunk->size + 4095ULL) / 4096ULL;
            pfa_free_pages(chunk->phys, pages);
        }
        wasm3_heap_slot_init(slot, 0);
    }
    ksync_spinlock_unlock(&g_wasm3_heap_lock);
}

/* process.h: the wasm3 answer is the pid's arena (every chunk it committed,
 * which holds the module, runtime and interpreter state wasm3 allocates while
 * bound to the pid) and the pages committed into its linear-memory slot. */
void wasm_runtime_mem_usage(uint32_t pid, uint64_t* out_linmem_bytes, uint64_t* out_runtime_bytes) {
    uint64_t linmem = 0;
    uint64_t runtime = 0;
    if (pid != 0) {
        ksync_spinlock_lock(&g_wasm3_heap_lock);
        const wasm3_heap_slot_t* slot = wasm3_heap_find_locked(pid);
        if (slot) {
            runtime = (uint64_t)slot->committed_size;
            if (slot->linmem_slot != LINMEM_SLOT_NONE) {
                linmem = slot->linmem_committed_pages * 4096ULL;
            }
        }
        ksync_spinlock_unlock(&g_wasm3_heap_lock);
    }
    *out_linmem_bytes = linmem;
    *out_runtime_bytes = runtime;
}

int wasm3_heap_query_phys(uint32_t pid, const void* ptr, uint64_t size, uint64_t* out_phys_base) {
    wasm3_heap_slot_t* slot = 0;
    wasm3_heap_chunk_t* chunk = 0;
    uintptr_t chunk_base = 0;
    uintptr_t addr = 0;
    uint64_t offset = 0;

    if (pid == 0 || !ptr || size == 0 || !out_phys_base) {
        return -1;
    }

    ksync_spinlock_lock(&g_wasm3_heap_lock);
    slot = wasm3_heap_slot_for_pid(pid);
    if (!slot || slot->chunk_count == 0) {
        ksync_spinlock_unlock(&g_wasm3_heap_lock);
        return -1;
    }

    chunk = wasm3_heap_chunk_for_ptr(slot, ptr, 0);
    if (!chunk || !chunk->base || chunk->phys == 0) {
        ksync_spinlock_unlock(&g_wasm3_heap_lock);
        return -1;
    }

    chunk_base = (uintptr_t)chunk->base;
    addr = (uintptr_t)ptr;
    if (addr < chunk_base) {
        ksync_spinlock_unlock(&g_wasm3_heap_lock);
        return -1;
    }
    offset = (uint64_t)(addr - chunk_base);
    if (offset > (uint64_t)chunk->size || size > ((uint64_t)chunk->size - offset)) {
        ksync_spinlock_unlock(&g_wasm3_heap_lock);
        return -1;
    }

    *out_phys_base = chunk->phys + offset;
    ksync_spinlock_unlock(&g_wasm3_heap_lock);
    return 0;
}

/* ---- Dedicated-VA linear-memory slot -------------------------------------- *
 * WASM linear memory is backed by a reserved-VA slot (linmem_slots) instead of
 * the physmap chunk arena: the base is pinned for the process lifetime and
 * growth commits scattered tail pages in place (never relocates).  The block is
 * positioned so m3MemData (block + data_offset) is page-aligned within the
 * slot, so each guest page maps 1:1 to a slot page.  Reserve/grow/free are
 * driven from the vendored wasm3 InitMemory/ResizeMemory/Runtime_Release path;
 * the free routing below + wasm3_heap_release make teardown idempotent. */

/* Resolve the context that owns this heap slot's process (needed to bind the
 * user-VA linear-memory window). */
static uint32_t wasm3_slot_context_id(const wasm3_heap_slot_t* slot) {
    if (!slot || slot->pid == 0) {
        return 0;
    }
    process_t* proc = process_get(slot->pid);
    return proc ? proc->context_id : 0;
}

/* Under the unified linmem model the block pointer handed to the interpreter is
 * a USER VA in the PML4[1] linear window (mm_user_wasm_linear_base()), not the
 * kernel slot alias.  A block never spans more than one slot's worth of VA, so
 * the window range is a cheap pre-filter; free()/realloc() then exact-match the
 * per-process slot->linmem_block. */
static int wasm3_ptr_in_linmem_slot(const void* p) {
    uint64_t v = addr_cast(uint64_t, p);
    uint64_t lo = mm_user_wasm_linear_base();
    uint64_t hi = lo + WARP_LINMEM_VA_STRIDE;
    return v >= lo && v < hi;
}

/* Release the pid's linmem slot (decommit + free); lock held; idempotent. */
static void wasm3_linmem_free_slot_locked(wasm3_heap_slot_t* slot) {
    if (!slot || slot->linmem_slot == LINMEM_SLOT_NONE) {
        return;
    }
    linmem_slot_decommit(slot->linmem_va_base, slot->linmem_committed_pages);
    linmem_slot_release(slot->linmem_slot);
    slot->linmem_slot = LINMEM_SLOT_NONE;
    slot->linmem_va_base = 0;
    slot->linmem_block = 0;
    slot->linmem_committed_pages = 0;
    slot->linmem_max_pages = 0;
}

/* Reserve a slot-backed linear-memory block for the current process, committing
 * enough pages for `total_bytes` and positioning the block so that
 * `block + data_offset` (i.e. m3MemData) is page-aligned.  `max_bytes` caps
 * growth (also bounded by the slot's VA capacity).  Returns the block pointer
 * (used as M3MemoryHeader*) or 0 on failure. */
void* wasm3_linmem_reserve(size_t total_bytes, size_t max_bytes, size_t data_offset) {
    if (total_bytes == 0 || data_offset >= 4096u) {
        return 0;
    }
    ksync_spinlock_lock(&g_wasm3_heap_lock);
    wasm3_heap_slot_t* slot = wasm3_heap_slot();
    if (!slot || slot->linmem_slot != LINMEM_SLOT_NONE) {
        ksync_spinlock_unlock(&g_wasm3_heap_lock);
        return 0;
    }
    uint32_t context_id = wasm3_slot_context_id(slot);
    if (context_id == 0) {
        ksync_spinlock_unlock(&g_wasm3_heap_lock);
        return 0;
    }
    int s = linmem_slot_alloc();
    if (s < 0) {
        ksync_spinlock_unlock(&g_wasm3_heap_lock);
        klog_printf("[wasm3] linear memory of context %u has no slot (none free, or commit "
                    "failed); refusing the module\n",
                    (unsigned)context_id);
        return 0;
    }
    uint64_t va_base = linmem_slot_va((uint32_t)s);
    /* Place the block so m3MemData (block + data_offset) starts at page 1; the
     * header occupies the tail of page 0.  Guest offset 0 is therefore at region
     * page 1, and the header page (page 0) is part of the committed range. */
    uint64_t block_off = 4096u - (uint64_t)data_offset;
    uint64_t need_pages = (block_off + (uint64_t)total_bytes + 4095u) / 4096u;
    uint64_t slot_pages = WARP_LINMEM_VA_STRIDE / 4096u;
    uint64_t max_pages = ((uint64_t)max_bytes + 4095u) / 4096u + 1u; /* +header page */
    if (max_pages > slot_pages) {
        max_pages = slot_pages;
    }
    if (need_pages > max_pages || linmem_slot_commit(va_base, 0, need_pages) != 0) {
        linmem_slot_release((uint32_t)s);
        ksync_spinlock_unlock(&g_wasm3_heap_lock);
        return 0;
    }
    /* Dual-map: the interpreter reads the USER-VA window (PML4[1]); bind it to
     * the slot's freshly committed frames (region page P -> slot frame P) so the
     * interpreter, hostcall copies and zero-copy overlays all share one view.
     * The kernel slot alias stays live for cross-process / hostcall access. */
    if (mm_context_bind_wasm_linear_scattered(context_id, va_base, 0, need_pages) != 0) {
        linmem_slot_decommit(va_base, need_pages);
        linmem_slot_release((uint32_t)s);
        ksync_spinlock_unlock(&g_wasm3_heap_lock);
        return 0;
    }
    uint64_t user_block = mm_user_wasm_linear_base() + block_off;
    slot->linmem_slot = (uint32_t)s;
    slot->linmem_va_base = va_base;  /* slot VA: decommit + bind source */
    slot->linmem_block = user_block; /* user VA: interpreter's mem_base */
    slot->linmem_committed_pages = need_pages;
    slot->linmem_max_pages = max_pages;
    ksync_spinlock_unlock(&g_wasm3_heap_lock);
    return ptr_cast(void, user_block);
}

/* Grow the slot-backed block in place to `new_total_bytes` (commit tail pages).
 * The base never moves; returns the same block pointer, or 0 on failure. */
void* wasm3_linmem_grow(void* blockp, size_t new_total_bytes) {
    if (!blockp) {
        return 0;
    }
    ksync_spinlock_lock(&g_wasm3_heap_lock);
    wasm3_heap_slot_t* slot = wasm3_heap_slot();
    if (!slot || slot->linmem_slot == LINMEM_SLOT_NONE ||
        addr_cast(uint64_t, blockp) != slot->linmem_block) {
        ksync_spinlock_unlock(&g_wasm3_heap_lock);
        return 0;
    }
    uint32_t context_id = wasm3_slot_context_id(slot);
    if (context_id == 0) {
        ksync_spinlock_unlock(&g_wasm3_heap_lock);
        return 0;
    }
    /* linmem_block is a user VA, so its offset (the header tail of page 0) is
     * measured against the user window base, not the slot alias. */
    uint64_t block_off = slot->linmem_block - mm_user_wasm_linear_base();
    uint64_t need_pages = (block_off + (uint64_t)new_total_bytes + 4095u) / 4096u;
    if (need_pages > slot->linmem_max_pages) {
        ksync_spinlock_unlock(&g_wasm3_heap_lock);
        return 0;
    }
    if (need_pages > slot->linmem_committed_pages) {
        uint64_t from_page = slot->linmem_committed_pages;
        if (linmem_slot_commit(slot->linmem_va_base, from_page, need_pages) != 0) {
            ksync_spinlock_unlock(&g_wasm3_heap_lock);
            return 0;
        }
        /* Advance committed before binding so a bind failure still frees the
         * just-committed frames at teardown (decommit covers all committed). */
        slot->linmem_committed_pages = need_pages;
        /* Bind ONLY the freshly committed tail into the user window; lower pages
         * keep their bindings and any overlays mapped over them. */
        if (mm_context_bind_wasm_linear_scattered(
                context_id, slot->linmem_va_base, from_page, need_pages) != 0) {
            ksync_spinlock_unlock(&g_wasm3_heap_lock);
            return 0;
        }
    }
    ksync_spinlock_unlock(&g_wasm3_heap_lock);
    return blockp;
}

/* Point user-window pages [from_page, to_page) of pid's linear memory back at the
 * slot frames that back them (region page P -> slot frame P), replacing whatever
 * an overlay mapped there.  An overlay only rewrites the user window; the slot
 * frames underneath stay committed, so the guest gets its own memory back with
 * its contents intact.  Page 0 is the header page, so a guest offset `off` lies
 * on region page (off >> 12) + 1.  Every CPU has stopped reaching the overlay's
 * frames through this window on return (paging_unmap_4k_in_root shoots the
 * TLBs down), so the caller may then free or unpin them.
 * Returns 0, or -1 for an unknown pid, a pid without a slot, or a range past
 * the committed pages. */
int wasm3_linmem_restore_window(uint32_t pid, uint64_t from_page, uint64_t to_page) {
    if (pid == 0 || to_page <= from_page) {
        return -1;
    }
    ksync_spinlock_lock(&g_wasm3_heap_lock);
    wasm3_heap_slot_t* slot = wasm3_heap_find_locked(pid);
    if (!slot || slot->linmem_slot == LINMEM_SLOT_NONE || to_page > slot->linmem_committed_pages) {
        ksync_spinlock_unlock(&g_wasm3_heap_lock);
        return -1;
    }
    uint32_t context_id = wasm3_slot_context_id(slot);
    int rc = context_id == 0 ? -1
                             : mm_context_bind_wasm_linear_scattered(
                                   context_id, slot->linmem_va_base, from_page, to_page);
    ksync_spinlock_unlock(&g_wasm3_heap_lock);
    return rc;
}

void* realloc(void* ptr, size_t size) {
    if (!ptr) {
        return malloc(size);
    }
    if (size == 0) {
        return 0;
    }
    /* Slot-backed linear memory grows in place (base pinned). */
    if (wasm3_ptr_in_linmem_slot(ptr)) {
        return wasm3_linmem_grow(ptr, size);
    }
    wasm3_heap_block_t* block = (wasm3_heap_block_t*)((uint8_t*)ptr - sizeof(wasm3_heap_block_t));
    size_t old_size = block->size;
    size_t new_total = align_up(sizeof(wasm3_heap_block_t) + size, WASM3_HEAP_ALIGN);

    ksync_spinlock_lock(&g_wasm3_heap_lock);
    wasm3_heap_slot_t* slot = wasm3_heap_slot();
    uint32_t chunk_index = 0;
    wasm3_heap_chunk_t* chunk = slot ? wasm3_heap_chunk_for_ptr(slot, ptr, &chunk_index) : 0;
    /* In-place growth is only safe for the newest allocation in the active
     * tail chunk. All other cases fall back to allocate-copy-free. */
    if (slot && chunk && chunk_index + 1 == slot->chunk_count &&
        block->start + block->total == chunk->offset && block->start + new_total <= chunk->size) {
        chunk->offset = block->start + new_total;
        block->size = size;
        block->total = new_total;
        ksync_spinlock_unlock(&g_wasm3_heap_lock);
        return ptr;
    }
    ksync_spinlock_unlock(&g_wasm3_heap_lock);

    void* new_ptr = malloc(size);
    if (!new_ptr) {
        return 0;
    }
    size_t copy_size = old_size < size ? old_size : size;
    wasm3_memcpy(new_ptr, ptr, copy_size);
    free(ptr);
    return new_ptr;
}

int wasm3_heap_probe_growth(size_t size) {
    if (size == 0) {
        return -1;
    }
    uint8_t* ptr = (uint8_t*)malloc(size);
    if (!ptr) {
        return -1;
    }
    ptr[0] = 0xA5u;
    ptr[size - 1] = 0x5Au;
    if (ptr[0] != 0xA5u || ptr[size - 1] != 0x5Au) {
        free(ptr);
        return -1;
    }
    free(ptr);
    return 0;
}

static int append_char(char* buf, size_t size, int* idx, char ch) {
    if (*idx + 1 < (int)size) {
        buf[*idx] = ch;
    }
    (*idx)++;
    return 0;
}

static int append_str(char* buf, size_t size, int* idx, const char* s) {
    if (!s) {
        s = "(null)";
    }
    while (*s) {
        append_char(buf, size, idx, *s++);
    }
    return 0;
}

static int append_uint(char* buf, size_t size, int* idx, uint64_t value, int base, int prefix) {
    char tmp[32];
    int n = 0;
    if (value == 0) {
        tmp[n++] = '0';
    } else {
        while (value > 0 && n < (int)sizeof(tmp)) {
            uint64_t digit = value % (uint64_t)base;
            tmp[n++] = (char)(digit < 10 ? '0' + digit : 'a' + (digit - 10));
            value /= (uint64_t)base;
        }
    }
    if (prefix && base == 16) {
        append_char(buf, size, idx, '0');
        append_char(buf, size, idx, 'x');
    }
    for (int i = n - 1; i >= 0; --i) {
        append_char(buf, size, idx, tmp[i]);
    }
    return 0;
}

static int format_to_buffer(char* buf, size_t size, const char* fmt, va_list ap) {
    int idx = 0;
    if (!buf || size == 0) {
        return 0;
    }
    if (!fmt) {
        buf[0] = '\0';
        return 0;
    }
    for (const char* p = fmt; *p; ++p) {
        if (*p != '%') {
            append_char(buf, size, &idx, *p);
            continue;
        }
        ++p;
        if (*p == '%') {
            append_char(buf, size, &idx, '%');
            continue;
        }
        if (*p == 's') {
            append_str(buf, size, &idx, va_arg(ap, const char*));
            continue;
        }
        if (*p == 'd' || *p == 'i') {
            int v = va_arg(ap, int);
            if (v < 0) {
                append_char(buf, size, &idx, '-');
                append_uint(buf, size, &idx, (uint64_t)(-v), 10, 0);
            } else {
                append_uint(buf, size, &idx, (uint64_t)v, 10, 0);
            }
            continue;
        }
        if (*p == 'u') {
            unsigned int v = va_arg(ap, unsigned int);
            append_uint(buf, size, &idx, (uint64_t)v, 10, 0);
            continue;
        }
        if (*p == 'x') {
            unsigned int v = va_arg(ap, unsigned int);
            append_uint(buf, size, &idx, (uint64_t)v, 16, 0);
            continue;
        }
        if (*p == 'p') {
            uintptr_t v = (uintptr_t)va_arg(ap, void*);
            append_uint(buf, size, &idx, (uint64_t)v, 16, 1);
            continue;
        }
        append_char(buf, size, &idx, '%');
        append_char(buf, size, &idx, *p);
    }
    if (idx >= (int)size) {
        buf[size - 1] = '\0';
    } else {
        buf[idx] = '\0';
    }
    return idx;
}

/* stderr exists only so wasm3's diagnostics link. It points at an otherwise unused FILE
 * object; fprintf ignores its stream argument entirely, so writing to any stream — or to
 * this one after reassigning it — goes to the kernel log all the same. */
static FILE wasm3_stderr_instance;
FILE* stderr = &wasm3_stderr_instance;

/* printf/fprintf for wasm3, rendered into a 256-byte stack buffer and emitted to the
 * kernel log as one klog_write. Output longer than 255 bytes is TRUNCATED, though the
 * return value is the length the full format would have produced, as C requires.
 * fprintf's `stream` is ignored. Only %%, %s, %d, %i, %u, %x and %p are recognised; any
 * other conversion is copied through literally, and no width, precision, length modifier
 * or floating-point conversion is supported — a %f would emit "%f" while leaving its
 * argument unconsumed and desynchronising every later conversion. A null `fmt` produces
 * the empty string, and a null %s argument prints "(null)". */
int fprintf(FILE* stream, const char* fmt, ...) {
    (void)stream;
    char buf[256];
    va_list ap;
    va_start(ap, fmt);
    int rc = format_to_buffer(buf, sizeof(buf), fmt, ap);
    va_end(ap);
    klog_write(buf);
    return rc;
}

int printf(const char* fmt, ...) {
    char buf[256];
    va_list ap;
    va_start(ap, fmt);
    int rc = format_to_buffer(buf, sizeof(buf), fmt, ap);
    va_end(ap);
    klog_write(buf);
    return rc;
}

static unsigned long parse_ul(const char* nptr, char** endptr, int base) {
    if (base == 0) {
        base = 10;
    }
    unsigned long value = 0;
    const char* s = nptr;
    while (s && *s == ' ') {
        s++;
    }
    while (s && *s) {
        char c = *s;
        unsigned int digit = 0;
        if (c >= '0' && c <= '9') {
            digit = (unsigned int)(c - '0');
        } else if (c >= 'a' && c <= 'f') {
            digit = (unsigned int)(10 + (c - 'a'));
        } else if (c >= 'A' && c <= 'F') {
            digit = (unsigned int)(10 + (c - 'A'));
        } else {
            break;
        }
        if (digit >= (unsigned int)base) {
            break;
        }
        value = value * (unsigned long)base + (unsigned long)digit;
        s++;
    }
    if (endptr) {
        *endptr = ptr_cast(char, s);
    }
    return value;
}

/* Numeric parsing for wasm3. strtoul/strtoull accept optional leading spaces then
 * digits valid in `base` (0 is treated as 10, not as C's auto-detect); there is no sign
 * handling, no 0x prefix handling, and no overflow detection — the accumulator simply
 * wraps. On no valid digits they return 0 with *endptr at the first unconsumed
 * character. strtod parses an optional sign, an integer part and a fractional part only:
 * exponents, inf and nan are not recognised and stop the parse. */
unsigned long strtoul(const char* nptr, char** endptr, int base) {
    return parse_ul(nptr, endptr, base);
}

unsigned long long strtoull(const char* nptr, char** endptr, int base) {
    return (unsigned long long)parse_ul(nptr, endptr, base);
}

double strtod(const char* nptr, char** endptr) {
    /* Minimal implementation: parse optional sign, integer part, optional
     * fractional part.  Exponent notation and special values (inf/nan) are
     * not needed because this path is only reached when wasm3's m3_Call is
     * driven by string arguments, which does not happen in the WASMOS kernel. */
    if (!nptr) {
        if (endptr)
            *endptr = (char*)nptr;
        return 0.0;
    }
    const char* s = nptr;
    while (*s == ' ' || *s == '\t')
        s++;
    int neg = 0;
    if (*s == '-') {
        neg = 1;
        s++;
    } else if (*s == '+') {
        s++;
    }
    double val = 0.0;
    while (*s >= '0' && *s <= '9') {
        val = val * 10.0 + (double)(*s - '0');
        s++;
    }
    if (*s == '.') {
        s++;
        double frac = 0.1;
        while (*s >= '0' && *s <= '9') {
            val += (double)(*s - '0') * frac;
            frac *= 0.1;
            s++;
        }
    }
    if (endptr)
        *endptr = (char*)s;
    return neg ? -val : val;
}
