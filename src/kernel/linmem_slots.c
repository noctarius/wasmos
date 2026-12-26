/* linmem_slots.c - Reserved-VA, lazy-commit linear-memory slot allocator.
 *
 * See linmem_slots.h for the model. */
#include "linmem_slots.h"

#include "physmem.h"
#include "paging.h"
#include "memory.h"
#include "sync/spinlock.h"

#include "container_alloc.h"

#define LINMEM_PAGE_SIZE 4096ULL

/* Slots the window holds: one per WARP_LINMEM_VA_STRIDE of WARP_LINMEM_VA_BYTES.
 * This is a property of the VA layout, not a capacity chosen for a workload:
 * each slot still needs memory to back its pages, which runs out long before
 * the window does. */
#define LINMEM_SLOT_WINDOW ((uint32_t)(WARP_LINMEM_VA_BYTES / WARP_LINMEM_VA_STRIDE))

/* Slot state lives in chunks of LINMEM_CHUNK_SLOTS, allocated the first time a
 * slot in them is needed and never freed, so the pool grows with the number of
 * slots held at once and a pointer to a chunk stays valid for the kernel's
 * lifetime. That is what lets linmem_slot_fault_info read them without the
 * lock. The directory has one entry per chunk the window can hold. */
#define LINMEM_CHUNK_SLOTS 64u
#define LINMEM_CHUNK_COUNT ((LINMEM_SLOT_WINDOW + LINMEM_CHUNK_SLOTS - 1u) / LINMEM_CHUNK_SLOTS)

typedef struct {
    /* Bit i set: slot (chunk index * 64 + i) is held. */
    uint64_t held;
    /* Owning pid per slot, for fault reporting only; 0 = untagged. */
    uint32_t owner[LINMEM_CHUNK_SLOTS];
} linmem_chunk_t;

/* Chunks in use are [0, g_linmem_chunks_made); an entry is published with a
 * release store after its chunk is zeroed. */
static linmem_chunk_t* g_linmem_chunks[LINMEM_CHUNK_COUNT];
static uint32_t g_linmem_chunks_made;
static uint32_t g_linmem_slots_held;
/* Guards the chunks, their bitmaps and owners, and the counters: several CPUs
 * allocate and release slots at once (warp_runtime_enter takes no lock). */
static ksync_spinlock_t g_linmem_slot_lock;

/* Slots linmem_slot_alloc may hand out: indices [0, limit).  The whole window
 * unless the boot command line lowers it (linmem.slots=N). */
static uint32_t g_linmem_slot_limit = LINMEM_SLOT_WINDOW;

/* The chunk holding `slot`, or NULL when none has been made for it.  Lock-free:
 * a published chunk is never freed or moved. */
static linmem_chunk_t* chunk_of(uint32_t slot) {
    if (slot >= LINMEM_SLOT_WINDOW) {
        return 0;
    }
    return __atomic_load_n(&g_linmem_chunks[slot / LINMEM_CHUNK_SLOTS], __ATOMIC_ACQUIRE);
}

uint32_t linmem_slot_count(void) {
    return LINMEM_SLOT_WINDOW;
}

void linmem_slot_stats(uint32_t* used, uint32_t* limit, uint32_t* total) {
    ksync_spinlock_lock(&g_linmem_slot_lock);
    uint32_t in_use = g_linmem_slots_held;
    uint32_t cap = g_linmem_slot_limit;
    ksync_spinlock_unlock(&g_linmem_slot_lock);
    if (used) {
        *used = in_use;
    }
    if (limit) {
        *limit = cap;
    }
    if (total) {
        *total = LINMEM_SLOT_WINDOW;
    }
}

uint32_t linmem_slot_set_limit(uint32_t limit) {
    if (limit > LINMEM_SLOT_WINDOW) {
        limit = LINMEM_SLOT_WINDOW;
    }
    ksync_spinlock_lock(&g_linmem_slot_lock);
    g_linmem_slot_limit = limit;
    ksync_spinlock_unlock(&g_linmem_slot_lock);
    return limit;
}

/* Claims the lowest free slot below the limit (linmem_slot_set_limit) and
 * returns its index, making a chunk when every made one is full.  Returns -1
 * when the limit is reached or a chunk cannot be allocated: allocation failure
 * is the only refusal short of an explicit limit.  Lowest-first keeps the VA in
 * use, and the page tables under it, as small as the number of slots held at
 * once.  Reserving a slot only reserves VA: no frame is allocated and nothing
 * is mapped until linmem_slot_commit.  Takes g_linmem_slot_lock. */
int linmem_slot_alloc(void) {
    ksync_spinlock_lock(&g_linmem_slot_lock);
    for (uint32_t c = 0; c <= g_linmem_chunks_made && c < LINMEM_CHUNK_COUNT; ++c) {
        uint32_t first = c * LINMEM_CHUNK_SLOTS;
        if (first >= g_linmem_slot_limit) {
            break;
        }
        linmem_chunk_t* chunk = g_linmem_chunks[c];
        if (!chunk) {
            chunk = (linmem_chunk_t*)container_alloc(sizeof(*chunk));
            if (!chunk) {
                break;
            }
            __builtin_memset(chunk, 0, sizeof(*chunk));
            __atomic_store_n(&g_linmem_chunks[c], chunk, __ATOMIC_RELEASE);
            g_linmem_chunks_made = c + 1u;
        }
        for (uint32_t i = 0; i < LINMEM_CHUNK_SLOTS && first + i < g_linmem_slot_limit; ++i) {
            if (!(chunk->held & (1ULL << i))) {
                chunk->held |= (1ULL << i);
                g_linmem_slots_held++;
                ksync_spinlock_unlock(&g_linmem_slot_lock);
                return (int)(first + i);
            }
        }
    }
    ksync_spinlock_unlock(&g_linmem_slot_lock);
    return -1;
}

/* Marks the slot free and clears its owner tag.  It does NOT unmap or free the
 * committed frames — call linmem_slot_decommit first, or the next holder of this
 * slot inherits the previous one's mappings.  A slot that is not held is
 * ignored.  Takes g_linmem_slot_lock. */
void linmem_slot_release(uint32_t slot) {
    linmem_chunk_t* chunk = chunk_of(slot);
    if (!chunk) {
        return;
    }
    uint32_t bit = slot % LINMEM_CHUNK_SLOTS;
    ksync_spinlock_lock(&g_linmem_slot_lock);
    if (chunk->held & (1ULL << bit)) {
        chunk->held &= ~(1ULL << bit);
        g_linmem_slots_held--;
    }
    chunk->owner[bit] = 0;
    ksync_spinlock_unlock(&g_linmem_slot_lock);
}

/* Tags a slot with the pid that owns it, for fault reporting only — nothing
 * enforces the tag, and 0 means untagged.  A slot with no chunk is ignored.
 * Takes g_linmem_slot_lock. */
void linmem_slot_set_owner(uint32_t slot, uint32_t pid) {
    linmem_chunk_t* chunk = chunk_of(slot);
    if (!chunk) {
        return;
    }
    ksync_spinlock_lock(&g_linmem_slot_lock);
    chunk->owner[slot % LINMEM_CHUNK_SLOTS] = pid;
    ksync_spinlock_unlock(&g_linmem_slot_lock);
}

/* Decomposes a faulting address inside the linmem window for the exception
 * handler's report.  Returns 0 and fills whichever out pointers are non-NULL, or
 * -1 when va is outside the window, in which case nothing is written.
 *
 * *out_slot_offset is the byte offset within the slot's WARP_LINMEM_VA_STRIDE
 * span.  *out_reserved distinguishes "a slot was allocated here" from a fault in
 * unclaimed reserved VA; *out_present distinguishes "reserved but never
 * committed" from a permission fault on a committed page.
 *
 * Deliberately lock-free, because the interrupted CPU may itself be the lock
 * holder, so a concurrent alloc/release can make the answer inconsistent; a
 * chunk, once made, is never freed, so reading one is always safe. */
int linmem_slot_fault_info(uint64_t va, uint32_t* out_slot, uint32_t* out_owner_pid,
                           uint64_t* out_slot_offset, int* out_reserved, int* out_present) {
    uint32_t slot = 0;
    if (linmem_slot_of(va, &slot) != 0) {
        return -1;
    }
    linmem_chunk_t* chunk = chunk_of(slot);
    uint32_t bit = slot % LINMEM_CHUNK_SLOTS;
    if (out_slot) {
        *out_slot = slot;
    }
    if (out_slot_offset) {
        *out_slot_offset = (va - WARP_LINMEM_VA_BASE) % WARP_LINMEM_VA_STRIDE;
    }
    if (out_owner_pid) {
        *out_owner_pid = chunk ? chunk->owner[bit] : 0u;
    }
    if (out_reserved) {
        *out_reserved = (chunk && (chunk->held & (1ULL << bit))) ? 1 : 0;
    }
    if (out_present) {
        *out_present = paging_virt_to_phys(va & ~0xFFFULL) ? 1 : 0;
    }
    return 0;
}

/* Base VA of a slot, computed arithmetically with no range check: an index at or
 * above linmem_slot_count() yields an address past the window. */
uint64_t linmem_slot_va(uint32_t slot) {
    return WARP_LINMEM_VA_BASE + (uint64_t)slot * WARP_LINMEM_VA_STRIDE;
}

/* Backs the half-open page range [from_page, to_page) of a slot with freshly
 * allocated frames, mapping each into the CURRENT root and zeroing it.  Page
 * indices are relative to va_base, which is the slot base from linmem_slot_va.
 *
 * Frames are allocated one at a time and are not contiguous, all at or above
 * WASMOS_BUFFER_PHYS_LIMIT: linear memory stays out of the transfer-buffer zone
 * so a zero-fill through the physmap never lands on a live buffer
 * (memory.h).  Each mapped frame becomes the slot's to free through
 * linmem_slot_decommit.
 *
 * Returns 0 when the whole range is committed, -1 on the first frame that cannot
 * be allocated or mapped.  The failure is PARTIAL: pages already committed
 * earlier in the loop stay mapped, so the caller must decommit the range to
 * unwind.  Only the frame that failed to map is returned immediately.
 *
 * A page of the range that is already mapped keeps its frame and contents: the
 * slot of a dylink.0 link set's main module has pages committed through the
 * slots of the other instances (linmem_slot_alias). */
int linmem_slot_commit(uint64_t va_base, uint64_t from_page, uint64_t to_page) {
    for (uint64_t p = from_page; p < to_page; ++p) {
        uint64_t va = va_base + p * LINMEM_PAGE_SIZE;
        if (paging_virt_to_phys(va) != 0) {
            continue;
        }
        uint64_t phys = pfa_alloc_pages_above(1, WASMOS_BUFFER_PHYS_LIMIT);
        if (!phys) {
            return -1;
        }
        /* SUPERVISOR only (no MEM_REGION_FLAG_USER): this kernel alias must be
         * unreachable from ring 3, and paging_map_4k_in_root rejects the USER
         * bit on higher-half VAs anyway.  The page was absent, so no CPU holds
         * a translation of it and paging_map_4k's local invalidation suffices:
         * linmem_slot_decommit removed the previous one from every CPU. */
        if (paging_map_4k(va, phys, MEM_REGION_FLAG_READ | MEM_REGION_FLAG_WRITE) != 0) {
            pfa_free_pages(phys, 1);
            return -1;
        }
        /* Zero the possibly-recycled frame via its now-mapped VA: fresh linear
         * memory must read as zero, and this prevents cross-app data leakage. */
        __builtin_memset(ptr_cast(void, va), 0, (size_t)LINMEM_PAGE_SIZE);
    }
    return 0;
}

/* The reference an alias holds on a frame the allocator handed out
 * (pfa_page_in_use); a firmware or device frame has none to take, and dropping
 * one on it would hand it to the allocator's free pool. A frame an alias holds a
 * reference on stays in use until that reference is dropped, so the test at drop
 * time sees what it saw at take time. */
static void alias_ref_take(uint64_t phys) {
    if (phys != 0 && pfa_page_in_use(phys)) {
        pfa_pin_pages(phys, 1);
    }
}

static void alias_ref_drop(uint64_t phys) {
    if (phys != 0 && pfa_page_in_use(phys)) {
        pfa_free_pages(phys, 1);
    }
}

/* Maps the frames behind pages [src_from_page, src_from_page + (to_page -
 * from_page)) of the slot at src_va_base at pages [from_page, to_page) of the
 * slot at dst_va_base, in the CURRENT root, SUPERVISOR-only like a commit, each
 * with the access its source page grants: a page the source maps read-only (a
 * read-only transfer-buffer window, docs/architecture/12 "Read-only windows")
 * is aliased read-only, and the ring-3 window published from the destination
 * slot copies that access in turn. A destination page already mapped to the
 * same frame keeps it and its reference and takes the source page's access.
 * Returns 0, or -1 when a source page is not
 * committed, a destination page is mapped to another frame, or a mapping fails;
 * pages aliased before the failure stay mapped. Each alias of a frame the
 * allocator handed out holds a reference of its own on it, so the frame stays
 * allocated while the alias maps it, whatever the source slot does with it; a
 * frame the allocator does not own (firmware under a phys_map window) is
 * aliased without one. The destination releases its aliases with
 * linmem_slot_unmap, never linmem_slot_decommit. */
int linmem_slot_alias(uint64_t dst_va_base, uint64_t from_page, uint64_t to_page,
                      uint64_t src_va_base, uint64_t src_from_page) {
    for (uint64_t p = from_page; p < to_page; ++p) {
        uint64_t src_va = src_va_base + (src_from_page + (p - from_page)) * LINMEM_PAGE_SIZE;
        uint64_t dst_va = dst_va_base + p * LINMEM_PAGE_SIZE;
        uint32_t access = 0;
        uint64_t phys = paging_virt_to_phys_access(src_va, &access) & ~0xFFFULL;
        if (phys == 0) {
            return -1;
        }
        uint32_t held_access = 0;
        uint64_t held = paging_virt_to_phys_access(dst_va, &held_access) & ~0xFFFULL;
        const uint64_t flags = MEM_REGION_FLAG_READ | (access & MEM_REGION_FLAG_WRITE);
        if (held == phys) {
            /* Already on this frame, with its reference: only the access may
             * differ, and paging_map_4k drops the old translation on every CPU
             * before it returns. */
            if ((held_access & MEM_REGION_FLAG_WRITE) != (access & MEM_REGION_FLAG_WRITE) &&
                paging_map_4k(dst_va, phys, flags) != 0) {
                return -1;
            }
            continue;
        }
        if (held != 0) {
            return -1;
        }
        /* The page was absent: no CPU holds a translation of it (see
         * linmem_slot_commit). */
        if (paging_map_4k(dst_va, phys, flags) != 0) {
            return -1;
        }
        alias_ref_take(phys);
    }
    return 0;
}

/* linmem_slots.h */
uint64_t linmem_slot_alias_set(uint64_t va_base, uint64_t page, uint64_t phys, int writable) {
    const uint64_t va = va_base + page * LINMEM_PAGE_SIZE;
    uint32_t held_access = 0;
    const uint64_t held = paging_virt_to_phys_access(va, &held_access) & ~0xFFFULL;
    phys &= ~0xFFFULL;
    if (held == phys &&
        (held == 0 || ((held_access & MEM_REGION_FLAG_WRITE) != 0) == (writable != 0))) {
        return 0;
    }
    /* The reference on the new frame is taken before any CPU can reach it
     * through this page; paging_map_4k and the unmap below drop the old
     * translation on every CPU before they return. The same frame with
     * another access is mapped anew the same way: it gains a reference here
     * and the caller's put of the frame returned drops the one it held. */
    alias_ref_take(phys);
    if (phys == 0 ||
        paging_map_4k(va, phys, MEM_REGION_FLAG_READ | (writable ? MEM_REGION_FLAG_WRITE : 0u)) !=
            0) {
        alias_ref_drop(phys);
        if (held != 0) {
            (void)paging_unmap_range_in_root(paging_get_current_root_table(), va, LINMEM_PAGE_SIZE);
        }
    }
    return held;
}

/* linmem_slots.h */
void linmem_slot_alias_put(uint64_t phys) {
    alias_ref_drop(phys & ~0xFFFULL);
}

#define LINMEM_DECOMMIT_BATCH 64u

/* Unmaps pages [from_page, to_page) of the slot at va_base from the CURRENT
 * root, on every CPU, then drops the reference each alias linmem_slot_alias or
 * linmem_slot_alias_set made holds on its frame (none on a frame the allocator
 * does not own).  As in linmem_slot_decommit, a reference is dropped only after
 * the batch's translations are gone from every CPU. */
void linmem_slot_unmap(uint64_t va_base, uint64_t from_page, uint64_t to_page) {
    uint64_t frames[LINMEM_DECOMMIT_BATCH];
    for (uint64_t first = from_page; first < to_page; first += LINMEM_DECOMMIT_BATCH) {
        uint64_t count = to_page - first;
        uint32_t held = 0;
        if (count > LINMEM_DECOMMIT_BATCH) {
            count = LINMEM_DECOMMIT_BATCH;
        }
        for (uint64_t p = first; p < first + count; ++p) {
            uint64_t phys = paging_virt_to_phys(va_base + p * LINMEM_PAGE_SIZE);
            if (phys) {
                frames[held++] = phys & ~0xFFFULL;
            }
        }
        (void)paging_unmap_range_in_root(paging_get_current_root_table(),
                                         va_base + first * LINMEM_PAGE_SIZE,
                                         count * LINMEM_PAGE_SIZE);
        for (uint32_t i = 0; i < held; ++i) {
            alias_ref_drop(frames[i]);
        }
    }
}

/* Unmaps `pages` pages from va_base in the CURRENT root and frees the frame each
 * one resolved to.  A page that is not mapped is skipped, so the range may be
 * larger than what was committed and calling it twice for the same range is
 * safe — the second pass finds nothing to resolve.
 *
 * A frame is freed only after paging_unmap_range_in_root has dropped its
 * page's translation on every CPU: the slot VA is in the shared kernel half,
 * so any CPU that ran a host call for the owner may still hold it, and a frame
 * freed earlier could be reached through that stale entry once the allocator
 * hands it to someone else.  Pages go in batches of LINMEM_DECOMMIT_BATCH, one
 * cross-CPU invalidation per batch.
 *
 * It must run under the same root the pages were committed in: the frame to free
 * is recovered by walking that root, and a walk in the wrong address space frees
 * nothing (or, if the VA resolves elsewhere, the wrong frame). */
void linmem_slot_decommit(uint64_t va_base, uint64_t pages) {
    uint64_t frames[LINMEM_DECOMMIT_BATCH];
    for (uint64_t first = 0; first < pages; first += LINMEM_DECOMMIT_BATCH) {
        uint64_t count = pages - first;
        uint32_t held = 0;
        if (count > LINMEM_DECOMMIT_BATCH) {
            count = LINMEM_DECOMMIT_BATCH;
        }
        for (uint64_t p = first; p < first + count; ++p) {
            uint64_t phys = paging_virt_to_phys(va_base + p * LINMEM_PAGE_SIZE);
            if (phys) {
                frames[held++] = phys & ~0xFFFULL;
            }
        }
        if (held == 0u) {
            continue;
        }
        (void)paging_unmap_range_in_root(paging_get_current_root_table(),
                                         va_base + first * LINMEM_PAGE_SIZE,
                                         count * LINMEM_PAGE_SIZE);
        for (uint32_t i = 0; i < held; ++i) {
            pfa_free_pages(frames[i], 1);
        }
    }
}