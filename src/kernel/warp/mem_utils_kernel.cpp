/* warp/mem_utils_kernel.cpp - Kernel implementation of vb::MemUtils.
 *
 * Replaces WARP's MemUtils.cpp and ExecutableMemory.cpp entirely.
 * All JIT code pages are allocated from the kernel physical frame allocator
 * and written through the kernel direct map: virt = phys | KERNEL_HIGHER_HALF_BASE,
 * valid for a frame below KERNEL_HIGHER_HALF_WINDOW_BYTES (arch/vm_layout.h).
 * A RAM frame's direct-map alias is writable and kernel-executable on every
 * architecture.
 *
 * W^X is not enforced: all JIT pages remain RWX (see setPermissionRX below,
 * which is deliberately left undefined). */

#include <cstddef>
#include <cstdint>
#include <cstring>
#include <new>

extern "C" {
#include "physmem.h"
#include "paging.h"
#include "slab.h"
#include "klog.h"
#include "container_alloc.h"
#include "linmem_slots.h"
#include "list.h"
#include "memory.h"
#include "serial.h"
#include "sync/spinlock.h"
#ifdef WASMOS_WASM_RUNTIME_WARP
#include "warp_ring3.h"
#endif
}

#include "src/utils/MemUtils.hpp"
#include "src/utils/ExecutableMemory.hpp"

/* -----------------------------------------------------------------------
 * Internal helpers
 * ----------------------------------------------------------------------- */

namespace {

constexpr uint64_t kPageSize = 4096ULL;
/* Kernel direct-map base: a frame inside KERNEL_HIGHER_HALF_WINDOW_BYTES is reachable at
 * phys | kHalfBase. */
constexpr uint64_t kHalfBase = KERNEL_HIGHER_HALF_BASE;

inline uint64_t round_up_page(uint64_t n) {
    return (n + kPageSize - 1) & ~(kPageSize - 1);
}

/* Per-pid accounting of paged runtime memory (warp/shim.cpp): the charge goes to
 * the pid bound to this CPU and returns it (0 = charged to nobody); the discharge
 * takes the same bytes off that pid. */
extern "C" uint32_t warp_mem_charge_bound(uint64_t bytes);
extern "C" void warp_mem_discharge(uint32_t pid, uint64_t bytes);

#ifdef WASMOS_WASM_RUNTIME_WARP
extern "C" int warp_mem_ring3_map_jit_at(uint64_t user_root, uint8_t const* jit_kernel_ptr,
                                         size_t jit_size, uint64_t user_base);
extern "C" int warp_mem_ring3_map_linmem_at(uint64_t user_root, uint8_t const* linmem_kernel_ptr,
                                            uint64_t user_linmem_base);
extern "C" int warp_linmem_kernel_window_query(const uint8_t* linmem_kernel_ptr,
                                               uint64_t* out_slot_va_base,
                                               uint64_t* out_basedata_length,
                                               uint64_t* out_committed_pages);

static inline bool is_ring3_linmem_kernel_window(uint64_t virt) {
    return linmem_slot_contains(virt) != 0;
}
#endif

/* Re-map `pages` 4 KiB pages of a direct-mapped kernel alias onto their own frames as
 * RWX, splitting whatever large-page mapping covered them.  `ptr` must be a kernel
 * higher-half address whose frame is virt - kHalfBase; anything below kHalfBase, a null
 * pointer or a zero count is rejected with -1, as is a mapping failure.  Returns 0 on
 * success.  Idempotent: re-mapping an already-4 KiB-mapped range is harmless. */
static int remap_direct_alias_pages(uint8_t* ptr, uint64_t pages) {
    if (!ptr || pages == 0) {
        return -1;
    }
    uint64_t virt = reinterpret_cast<uint64_t>(ptr);
    if (virt < kHalfBase) {
        return -1;
    }
    for (uint64_t i = 0; i < pages; ++i) {
        uint64_t page_virt = virt + (i * kPageSize);
        uint64_t page_phys = page_virt - kHalfBase;
        if (paging_map_4k(page_virt,
                          page_phys,
                          MEM_REGION_FLAG_READ | MEM_REGION_FLAG_WRITE | MEM_REGION_FLAG_EXEC) !=
            0) {
            return -1;
        }
    }
    return 0;
}

/* Tracking table for mmap → phys mapping so munmap can free pages.
 * The type field distinguishes linmem from JIT allocations for ring-3 mapping.
 * data_offset: bytes from phys to the first usable data byte (0 for mmap entries,
 * sizeof(AllocHeader) for warp_kmalloc large entries). */
/* Which physical zone an allocation came from, and therefore how ring-3 mapping should
 * treat it.  JIT allocations are taken from WARP_JIT_PHYS_MIN upward and linmem from
 * WASMOS_BUFFER_PHYS_LIMIT upward precisely so a linmem commit's zero-fill can never
 * land on JIT code. */
enum MmapType : uint8_t { MMAP_OTHER = 0, MMAP_JIT = 1, MMAP_LINMEM = 2 };
struct MmapEntry {
    uint8_t* virt;
    uint64_t phys;
    uint64_t pages;
    MmapType type;
    uint64_t data_offset;
    /* Pid an alloc_paged_in_zone allocation is charged to (warp_mem_charge_bound),
     * 0 for none; warp_kmalloc's registered entries are charged by the shim. */
    uint32_t owner_pid;
};
/* The tracking table: one entry per live allocation, in a list that grows by a chunk
 * whenever every entry is taken and has no capacity.  An allocation whose entry cannot
 * be allocated fails (alloc_paged_in_zone) or is not tracked (warp_mem_kmalloc_register,
 * which logs it), and only when the kernel allocator is exhausted.
 *
 * g_mmap_lock guards every read and write of the table: several CPUs can be inside
 * WARP at once (see warp_runtime_enter in warp/shim.cpp).  An entry is claimed and
 * filled in one critical section, and readers copy the fields they need out of an
 * entry before releasing the lock -- an entry pointer is not valid past the unlock.
 * The helpers below require the lock held.  It is the noirq flavour: interrupts and
 * preemption stay enabled while it is held, because a legacy linear-memory
 * publication holds it across the whole user page-table walk so the block cannot be
 * freed while its frames are being mapped.  Every taker runs in thread context and
 * holds no interrupt-masking lock.  No path holds it across a blocking wait. */
static list_t g_mmap_table;
static uint8_t g_mmap_table_ready;
static ksync_spinlock_t g_mmap_lock;

/* Entries per chunk: one container allocation covers this many allocations. */
constexpr uint32_t kMmapEntriesPerChunk = 64u;

/* A new zeroed entry, or nullptr when the kernel allocator is exhausted. */
static MmapEntry* alloc_entry() {
    if (!g_mmap_table_ready) {
        if (list_init(
                &g_mmap_table, sizeof(MmapEntry), LIST_IMPL_ARRAY_CHUNK, kMmapEntriesPerChunk) !=
            0) {
            return nullptr;
        }
        g_mmap_table_ready = 1;
    }
    return static_cast<MmapEntry*>(list_alloc(&g_mmap_table));
}

/* The first entry `match` accepts, or nullptr. */
template <typename Match> static MmapEntry* find_entry_if(Match match) {
    if (!g_mmap_table_ready) {
        return nullptr;
    }
    list_iter_t it;
    for (void* p = list_first(&g_mmap_table, &it); p; p = list_next(&it)) {
        auto* e = static_cast<MmapEntry*>(p);
        if (match(*e)) {
            return e;
        }
    }
    return nullptr;
}

static MmapEntry* find_entry(uint8_t* v) {
    return find_entry_if([v](const MmapEntry& e) { return e.virt == v; });
}

static void clear_entry(MmapEntry* e) {
    if (e) {
        (void)list_remove(&g_mmap_table, e);
    }
}

/* Find the entry that contains the given physical address.  Requires g_mmap_lock. */
#ifdef WASMOS_WASM_RUNTIME_WARP
static MmapEntry* find_entry_by_phys(uint64_t phys) {
    return find_entry_if([phys](const MmapEntry& e) {
        return e.phys <= phys && phys < e.phys + e.pages * kPageSize;
    });
}

/* Last linear-memory publication into one user root, so a re-publication can tell an
 * incremental extension (same base, same phys identity, more pages — map only the tail)
 * from a relocation (unmap the old range first).  Two homes:
 *
 *  - a block in a dedicated VA slot publishes through the slot's own state (a slot has
 *    one owner at a time), held in chunks made as slots are first published.
 *    warp_mem_ring3_linmem_slot_forget clears it when the slot is released, so the
 *    next owner -- whose root may be a recycled frame of the old one -- starts with a
 *    full publication;
 *  - a block still in the legacy contiguous layout publishes through
 *    g_ring3_linmem_maps, keyed by root.  A root holds its entry from its first
 *    publication until warp_mem_ring3_release_root: when its block moves into a slot,
 *    or when wasm_driver_stop tears the root down (a root value is a root frame's
 *    address and is reused by a later address space, which must not find the dead
 *    root's entry).
 *
 * Every live legacy root has an entry of its own.  Two roots sharing one would make
 * every dispatch of either a full republish -- an unmap and a map of every committed
 * page, each with a cross-CPU TLB shootdown -- so there is no capacity: the entries live
 * in a list that grows by a chunk whenever every entry is taken.  A released entry
 * (root 0) is reused by the next claim and its memory is never freed (the array-chunk
 * list frees nothing before list_destroy), so an entry pointer stays valid for the
 * kernel's lifetime even after the root that held it is gone.
 *
 * A state's `lock` (noirq flavour, like g_mmap_lock) is held from the state comparison
 * through the page-table writes to the state update, so two publications into one
 * state cannot interleave their unmap and map walks while publications into different
 * states proceed in parallel.  g_ring3_linmem_lock guards the legacy list and the
 * choice of an entry for a root; a free entry is marked with its root inside that
 * section, so two roots cannot claim one.  A state lock nests outside g_mmap_lock, and
 * is never taken while g_ring3_linmem_lock is held; a slot state's lock nests outside a
 * legacy entry's (a slot publication releases the root's legacy entry). */
struct Ring3LinmemMapState {
    ksync_spinlock_t lock;
    uint64_t user_root;
    uint64_t user_va_base;
    uint64_t phys_base;
    uint64_t pages;
    uint64_t basedata_length;
    uint64_t data_offset;
};

/* States per chunk: one container allocation covers this many roots. */
constexpr uint32_t kRing3LinmemStatesPerChunk = 16u;

static list_t g_ring3_linmem_maps;
static uint8_t g_ring3_linmem_maps_ready;
static ksync_spinlock_t g_ring3_linmem_lock;

/* The state `user_root` holds, or nullptr.  When `claim` is set and the root holds
 * none, a released state is claimed for it, or a new one allocated; nullptr then means
 * the allocator is exhausted.  Requires g_ring3_linmem_lock. */
static Ring3LinmemMapState* find_ring3_linmem_map_locked(uint64_t user_root, bool claim) {
    if (!g_ring3_linmem_maps_ready) {
        if (!claim || list_init(&g_ring3_linmem_maps,
                                sizeof(Ring3LinmemMapState),
                                LIST_IMPL_ARRAY_CHUNK,
                                kRing3LinmemStatesPerChunk) != 0) {
            return nullptr;
        }
        g_ring3_linmem_maps_ready = 1;
    }
    Ring3LinmemMapState* released = nullptr;
    list_iter_t it;
    for (void* p = list_first(&g_ring3_linmem_maps, &it); p; p = list_next(&it)) {
        auto* state = static_cast<Ring3LinmemMapState*>(p);
        uint64_t root = __atomic_load_n(&state->user_root, __ATOMIC_RELAXED);
        if (root == user_root) {
            return state;
        }
        if (root == 0 && released == nullptr) {
            released = state;
        }
    }
    if (!claim) {
        return nullptr;
    }
    if (!released) {
        released = static_cast<Ring3LinmemMapState*>(list_alloc(&g_ring3_linmem_maps));
        if (!released) {
            return nullptr;
        }
    }
    released->pages = 0;
    __atomic_store_n(&released->user_root, user_root, __ATOMIC_RELAXED);
    return released;
}

/* `user_root`'s state, claimed if it has none, with its lock held; nullptr when no
 * state could be allocated.  Ownership is re-checked under the state lock: between the
 * lookup and the lock the root's state can be released and claimed by another root,
 * whose state this caller must not write, and the lookup is then repeated. */
static Ring3LinmemMapState* lock_ring3_linmem_map(uint64_t user_root) {
    for (;;) {
        ksync_spinlock_lock(&g_ring3_linmem_lock);
        Ring3LinmemMapState* state = find_ring3_linmem_map_locked(user_root, true);
        ksync_spinlock_unlock(&g_ring3_linmem_lock);
        if (!state) {
            return nullptr;
        }
        ksync_spinlock_lock_noirq(&state->lock);
        if (__atomic_load_n(&state->user_root, __ATOMIC_RELAXED) == user_root) {
            return state;
        }
        ksync_spinlock_unlock_noirq(&state->lock);
    }
}

/* Slot states, LINMEM_STATES_PER_CHUNK to a chunk, made the first time a slot in the
 * chunk is published and never freed, so a state pointer stays valid for the kernel's
 * lifetime and the states grow with the slots in use, not with the window
 * (linmem_slots.h). The directory has one entry per chunk the window can hold; an entry
 * is published with a release store after its chunk is initialised, and made under
 * g_ring3_slot_chunk_lock. */
constexpr uint32_t kSlotStatesPerChunk = 64u;
constexpr uint64_t kSlotWindow = WARP_LINMEM_VA_BYTES / WARP_LINMEM_VA_STRIDE;
constexpr uint64_t kSlotChunkCount = (kSlotWindow + kSlotStatesPerChunk - 1u) / kSlotStatesPerChunk;
static Ring3LinmemMapState* g_ring3_slot_chunks[kSlotChunkCount];
static ksync_spinlock_t g_ring3_slot_chunk_lock;

/* The state of the dedicated slot whose VA base is `slot_va_base`, or nullptr for an
 * address that is not a slot base. With `make`, a missing chunk is allocated (nullptr
 * then also means the allocator is exhausted); without it, a slot whose chunk was never
 * made has no state. */
static Ring3LinmemMapState* ring3_slot_map(uint64_t slot_va_base, bool make) {
    uint32_t slot = 0;
    if (linmem_slot_of(slot_va_base, &slot) != 0 ||
        (slot_va_base - WARP_LINMEM_VA_BASE) % WARP_LINMEM_VA_STRIDE != 0) {
        return nullptr;
    }
    Ring3LinmemMapState** entry = &g_ring3_slot_chunks[slot / kSlotStatesPerChunk];
    Ring3LinmemMapState* chunk = __atomic_load_n(entry, __ATOMIC_ACQUIRE);
    if (!chunk && make) {
        ksync_spinlock_lock(&g_ring3_slot_chunk_lock);
        chunk = *entry;
        if (!chunk) {
            chunk = static_cast<Ring3LinmemMapState*>(
                container_alloc(sizeof(Ring3LinmemMapState) * kSlotStatesPerChunk));
            if (chunk) {
                __builtin_memset(chunk, 0, sizeof(Ring3LinmemMapState) * kSlotStatesPerChunk);
                for (uint32_t i = 0; i < kSlotStatesPerChunk; ++i) {
                    ksync_spinlock_init(&chunk[i].lock);
                }
                __atomic_store_n(entry, chunk, __ATOMIC_RELEASE);
            }
        }
        ksync_spinlock_unlock(&g_ring3_slot_chunk_lock);
    }
    return chunk ? &chunk[slot % kSlotStatesPerChunk] : nullptr;
}
#endif /* WASMOS_WASM_RUNTIME_WARP */

} // namespace

/* Physical address backing a warp allocation's kernel-alias pointer.  All
 * phys-from-virt derivations for linmem/JIT blocks route through here so the
 * dedicated-VA linmem block (scattered physical pages) resolves without a
 * per-page list.  A VA in the dedicated linmem window is resolved by walking
 * the page tables; a miss there means a tracking gap / uncommitted linmem VA and
 * returns 0 (loud failure at the caller) rather than silently corrupting with a
 * virt-kHalfBase phys.  Direct-mapped pointers (JIT, ad-hoc) fall back to
 * `virt - kHalfBase` (identical to a tracked contiguous entry). */
extern "C" uint64_t warp_mem_alias_phys(uint64_t virt) {
    if (linmem_slot_contains(virt)) {
        uint64_t phys = paging_virt_to_phys(virt);
        if (!phys) {
            klog_write("[warp-mem] linmem VA unmapped in alias_phys (tracking gap)\n");
        }
        return phys;
    }
    /* Every tracked allocation's alias is phys | kHalfBase with phys below the
     * direct map's limit, which equals phys + kHalfBase, so the tracking table
     * would only ever confirm this subtraction. */
    return virt - kHalfBase;
}

#ifdef WASMOS_WASM_RUNTIME_WARP
/* Return basedataLength = byte offset from memoryBase (warp_kmalloc result or
 * allocPagedMemory result) to the first linmem byte.
 * data_offset accounts for the AllocHeader prepended by warp_kmalloc. */
extern "C" uint64_t warp_mem_linmem_basedata_length(uint8_t const* linmem_kernel_ptr) {
    if (!linmem_kernel_ptr)
        return 0;
    uint64_t linmem_virt = reinterpret_cast<uint64_t>(linmem_kernel_ptr);
    if (is_ring3_linmem_kernel_window(linmem_virt)) {
        uint64_t slot_va_base = 0;
        uint64_t basedata_length = 0;
        uint64_t committed_pages = 0;
        if (warp_linmem_kernel_window_query(
                linmem_kernel_ptr, &slot_va_base, &basedata_length, &committed_pages) != 0) {
            return 0;
        }
        return basedata_length;
    }
    if (linmem_virt < kHalfBase && !is_ring3_linmem_kernel_window(linmem_virt)) {
        return 0;
    }
    uint64_t linmem_phys = warp_mem_alias_phys(linmem_virt);
    uint64_t basedata_length = 0;
    ksync_spinlock_lock_noirq(&g_mmap_lock);
    MmapEntry* e = find_entry_by_phys(linmem_phys);
    if (e) {
        basedata_length = linmem_phys - e->phys - e->data_offset;
    }
    ksync_spinlock_unlock_noirq(&g_mmap_lock);
    return basedata_length;
}

/* Register a large warp_kmalloc allocation so ring-3 mapping can find its phys range.
 * phys: page-aligned physical base of the allocation (AllocHeader sits here).
 * data_offset: sizeof(AllocHeader) — bytes from phys to first usable byte. */
extern "C" void warp_mem_kmalloc_register(uint64_t phys, uint64_t pages, uint64_t data_offset) {
    ksync_spinlock_lock_noirq(&g_mmap_lock);
    auto* slot = alloc_entry();
    if (slot) {
        slot->virt = reinterpret_cast<uint8_t*>(phys | kHalfBase);
        slot->phys = phys;
        slot->pages = pages;
        slot->type = MMAP_OTHER;
        slot->data_offset = data_offset;
    }
    ksync_spinlock_unlock_noirq(&g_mmap_lock);
    if (!slot) {
        klog_write("[warp-mem] no memory for a tracking entry, kmalloc not tracked\n");
    }
}

/* Remove the tracking entry for a warp_kmalloc large allocation. */
extern "C" void warp_mem_kmalloc_unregister(uint64_t phys) {
    ksync_spinlock_lock_noirq(&g_mmap_lock);
    clear_entry(find_entry_if([phys](const MmapEntry& e) { return e.phys == phys; }));
    ksync_spinlock_unlock_noirq(&g_mmap_lock);
}

/* Map JIT binary pages into the ring-3 user CR3 at WARP_R3_JIT_BASE.
 * jit_kernel_ptr = getCompiledBinary().data() (kernel alias of JIT code). */
/* Returns 0 when every page was mapped, -1 on a null/empty range, a `jit_kernel_ptr`
 * that is not a kernel higher-half address, or a mapping failure — in which case the
 * pages mapped so far are left in place. */
extern "C" int warp_mem_ring3_map_jit(uint64_t user_root, uint8_t const* jit_kernel_ptr,
                                      size_t jit_size) {
    return warp_mem_ring3_map_jit_at(user_root, jit_kernel_ptr, jit_size, WARP_R3_JIT_BASE);
}

/* warp_mem_ring3_map_jit at the page-aligned user VA `user_base` (a link-set
 * library's member window, warp_ring3.h). */
extern "C" int warp_mem_ring3_map_jit_at(uint64_t user_root, uint8_t const* jit_kernel_ptr,
                                         size_t jit_size, uint64_t user_base) {
    if (!jit_kernel_ptr || jit_size == 0)
        return -1;
    uint64_t jit_virt = reinterpret_cast<uint64_t>(jit_kernel_ptr);
    if (jit_virt < kHalfBase)
        return -1;
    uint64_t phys = warp_mem_alias_phys(jit_virt);
    uint64_t pages = (static_cast<uint64_t>(jit_size) + kPageSize - 1) / kPageSize;
    uint64_t flags = MEM_REGION_FLAG_READ | MEM_REGION_FLAG_EXEC | MEM_REGION_FLAG_USER;
    for (uint64_t i = 0; i < pages; ++i) {
        if (paging_map_4k_in_root(
                user_root, user_base + i * kPageSize, phys + i * kPageSize, flags) != 0) {
            return -1;
        }
    }
    return 0;
}

/* Map the full basedata+linmem allocation into the ring-3 user CR3.
 * linmem_kernel_ptr = getLinearMemoryRegion(0, 0) (= linmem base kernel alias).
 * Finds the containing MmapEntry (type=LINMEM) to get the alloc start and
 * page count, then maps from WARP_R3_LINMEM_BASE - basedataLength upwards. */
/* Handles both linmem layouts: a dedicated-VA slot, whose frames are scattered and are
 * resolved per page by walking the page tables, and a legacy contiguous allocation
 * resolved through the tracking table.  The contiguous layout is a normal state, not a
 * failure: a module whose linear memory first grows after start is published while its
 * block is still contiguous, and is republished from the slot once that growth moves
 * the block (warp_krealloc in warp/shim.cpp).  A re-publication for the same root extends the
 * existing mapping when base, physical identity and offsets are unchanged and only the
 * page count grew; otherwise the previous range is unmapped first.  Returns 0 on
 * success, -1 when the allocation cannot be located, a page has no backing frame, or a
 * mapping failed — partial mappings are not rolled back. */
/* Write one linear-memory layout into `user_root` and record it in `state`.  Requires
 * state->lock; for a contiguous block the caller also holds g_mmap_lock, which keeps
 * the block's frames allocated for the whole walk.  `dedicated_slot` selects how a
 * page's frame is found: by walking the kernel page tables from `phys_identity` (a
 * slot's VA base) or by offset from `phys_identity` (a contiguous block's frame). */
static int ring3_map_linmem_locked(Ring3LinmemMapState* state, uint64_t user_root,
                                   uint64_t user_va_base, uint64_t phys_identity,
                                   uint64_t total_pages, uint64_t basedataLength,
                                   uint64_t data_offset, uint8_t dedicated_slot) {
    const uint64_t flags = MEM_REGION_FLAG_READ | MEM_REGION_FLAG_WRITE | MEM_REGION_FLAG_USER;
    const uint8_t same_root = __atomic_load_n(&state->user_root, __ATOMIC_RELAXED) == user_root;
    uint64_t start_page = 0;
    uint8_t incremental = same_root && state->user_va_base == user_va_base &&
                          state->phys_base == phys_identity &&
                          state->basedata_length == basedataLength &&
                          state->data_offset == data_offset && state->pages <= total_pages;

    if (!incremental && same_root) {
        for (uint64_t i = 0; i < state->pages; ++i) {
            (void)paging_unmap_4k_in_root(user_root, state->user_va_base + i * kPageSize);
        }
    } else if (incremental) {
        start_page = state->pages;
    }

    for (uint64_t i = start_page; i < total_pages; ++i) {
        uint64_t phys_page = 0;
        if (!incremental) {
            (void)paging_unmap_4k_in_root(user_root, user_va_base + i * kPageSize);
        }
        if (dedicated_slot) {
            phys_page = paging_virt_to_phys(phys_identity + i * kPageSize) & ~(kPageSize - 1ULL);
        } else {
            phys_page = phys_identity + i * kPageSize;
        }
        if (!phys_page) {
            /* A committed page with no frame: the committed count and the page
             * tables disagree, which is the invariant this walk depends on. */
            klog_write("[warp] r3 linmem: committed page has no frame\n");
            return -1;
        }
        if (paging_map_4k_in_root(user_root, user_va_base + i * kPageSize, phys_page, flags) != 0) {
            /* Installing a PTE needs page-table frames from the allocator, so
             * this is the one failure here that is a SHORTAGE rather than a
             * broken invariant -- and the one that can come and go with load. */
            klog_write("[warp] r3 linmem: user PTE install failed\n");
            return -1;
        }
    }
    __atomic_store_n(&state->user_root, user_root, __ATOMIC_RELAXED);
    state->user_va_base = user_va_base;
    state->phys_base = phys_identity;
    state->pages = total_pages;
    state->basedata_length = basedataLength;
    state->data_offset = data_offset;
    return 0;
}

/* Forget `user_root`'s legacy publication entry and return it for reuse.  Called by
 * wasm_driver_stop while the ring-3 root still exists, before warp_r3_teardown
 * destroys it, and when the root's block moves into a dedicated slot, whose own state
 * takes over; the root's page tables are left as they are.  Taking
 * the state lock waits out a publication in flight; the root is re-checked under it so
 * that a state released and claimed by another root since the lookup is left to its new
 * owner.  A root with no state is a no-op. */
extern "C" void warp_mem_ring3_release_root(uint64_t user_root) {
    if (user_root == 0) {
        return;
    }
    Ring3LinmemMapState* state = nullptr;
    ksync_spinlock_lock(&g_ring3_linmem_lock);
    state = find_ring3_linmem_map_locked(user_root, false);
    ksync_spinlock_unlock(&g_ring3_linmem_lock);
    if (!state) {
        return;
    }
    ksync_spinlock_lock_noirq(&state->lock);
    if (__atomic_load_n(&state->user_root, __ATOMIC_RELAXED) == user_root) {
        state->user_va_base = 0;
        state->phys_base = 0;
        state->pages = 0;
        state->basedata_length = 0;
        state->data_offset = 0;
        /* Last: a zero root is what makes the state claimable again. */
        __atomic_store_n(&state->user_root, 0, __ATOMIC_RELEASE);
    }
    ksync_spinlock_unlock_noirq(&state->lock);
}

extern "C" int warp_mem_ring3_map_linmem(uint64_t user_root, uint8_t const* linmem_kernel_ptr) {
    return warp_mem_ring3_map_linmem_at(user_root, linmem_kernel_ptr, WARP_R3_LINMEM_BASE);
}

/* warp_mem_ring3_map_linmem with the linear-memory window at the page-aligned
 * user VA `user_linmem_base` instead of WARP_R3_LINMEM_BASE: a link-set library
 * instance's member window (warp_ring3.h). A library's block is always a
 * dedicated slot (warp_linmem_link_set_hint); the contiguous layout is
 * published only at WARP_R3_LINMEM_BASE, the one window its root state covers. */
extern "C" int warp_mem_ring3_map_linmem_at(uint64_t user_root, uint8_t const* linmem_kernel_ptr,
                                            uint64_t user_linmem_base) {
    if (!linmem_kernel_ptr) {
        klog_write("[warp] r3 linmem: null kernel base\n");
        return -1;
    }
    uint64_t linmem_virt = reinterpret_cast<uint64_t>(linmem_kernel_ptr);

    if (is_ring3_linmem_kernel_window(linmem_virt)) {
        uint64_t slot_va_base = 0;
        uint64_t basedataLength = 0;
        uint64_t total_pages = 0;
        if (warp_linmem_kernel_window_query(
                linmem_kernel_ptr, &slot_va_base, &basedataLength, &total_pages) != 0) {
            klog_write("[warp] r3 linmem: slot window query failed\n");
            return -1;
        }
        /* The slot's whole pages before the block's data hold only the allocator
         * header (warp/shim.cpp, linmem_slot_header): kernel-only, not published. */
        uint64_t data_offset = linmem_virt - basedataLength - slot_va_base;
        uint64_t header_bytes = data_offset & ~(kPageSize - 1ULL);
        if (header_bytes / kPageSize >= total_pages) {
            klog_write("[warp] r3 linmem: slot has no committed data page\n");
            return -1;
        }
        uint64_t data_va_base = slot_va_base + header_bytes;
        data_offset -= header_bytes;
        total_pages -= header_bytes / kPageSize;
        uint64_t user_linmem = user_linmem_base + (linmem_virt & (kPageSize - 1ULL));
        uint64_t user_va_base = user_linmem - data_offset - basedataLength;
        Ring3LinmemMapState* state = ring3_slot_map(slot_va_base, true);
        if (!state) {
            klog_write("[warp] r3 linmem: no state for the slot (outside the window, or out of "
                       "memory)\n");
            return -1;
        }
        ksync_spinlock_lock_noirq(&state->lock);
        if (__atomic_load_n(&state->user_root, __ATOMIC_RELAXED) != user_root) {
            warp_mem_ring3_release_root(user_root);
        }
        int rc = ring3_map_linmem_locked(state,
                                         user_root,
                                         user_va_base,
                                         data_va_base,
                                         total_pages,
                                         basedataLength,
                                         data_offset,
                                         1);
        ksync_spinlock_unlock_noirq(&state->lock);
        return rc;
    }

    if (linmem_virt < kHalfBase || user_linmem_base != WARP_R3_LINMEM_BASE) {
        klog_write("[warp] r3 linmem: base is not a kernel alias\n");
        return -1;
    }
    uint64_t linmem_phys = warp_mem_alias_phys(linmem_virt);
    if (!linmem_phys) {
        klog_write("[warp] r3 linmem: base has no physical frame\n");
        return -1;
    }

    /* The MmapEntry whose phys range contains linmem_phys is the backing allocation
     * (warp_kmalloc or allocPagedMemory); data_offset accounts for the AllocHeader
     * warp_kmalloc prepends (0 for mmap entries).  g_mmap_lock stays held until the
     * frames are mapped, so the block cannot be freed and its frames reused while
     * they are being made user-writable. */
    Ring3LinmemMapState* state = lock_ring3_linmem_map(user_root);
    if (!state) {
        klog_write("[warp] r3 linmem: no memory for the root's publication state\n");
        return -1;
    }
    ksync_spinlock_lock_noirq(&g_mmap_lock);
    MmapEntry* e = find_entry_by_phys(linmem_phys);
    int rc = -1;
    if (e) {
        uint64_t basedataLength = linmem_phys - e->phys - e->data_offset;
        uint64_t user_linmem_base = WARP_R3_LINMEM_BASE + (linmem_phys & (kPageSize - 1ULL));
        uint64_t user_va_base = user_linmem_base - e->data_offset - basedataLength;
        rc = ring3_map_linmem_locked(
            state, user_root, user_va_base, e->phys, e->pages, basedataLength, e->data_offset, 0);
    }
    ksync_spinlock_unlock_noirq(&g_mmap_lock);
    ksync_spinlock_unlock_noirq(&state->lock);
    if (!e) {
        klog_write("[warp] r3 linmem: no tracked allocation for the base\n");
    }
    return rc;
}

/* Forget the publication state of the dedicated slot at `slot_va_base`.  Called when
 * the slot is released: its next owner publishes into a fresh root, and a root frame
 * recycled from the old one must not pass for an up-to-date mapping.  The user mappings
 * themselves go with the old root's address space. */
extern "C" void warp_mem_ring3_linmem_slot_forget(uint64_t slot_va_base) {
    Ring3LinmemMapState* state = ring3_slot_map(slot_va_base, false);
    if (!state) {
        return;
    }
    ksync_spinlock_lock_noirq(&state->lock);
    __atomic_store_n(&state->user_root, 0, __ATOMIC_RELAXED);
    state->pages = 0;
    ksync_spinlock_unlock_noirq(&state->lock);
}

/* Point page `slot_page` of the dedicated slot at `slot_va_base`, in the ring-3
 * window that slot is published in, at the frame `phys`, writable when `writable`
 * is non-zero; unmap it when `phys` is 0 or the mapping fails. A page the
 * publication does not cover, and a slot published in no root, are left alone:
 * the next publication maps them from the slot. Called by
 * warp_linmem_members_follow when a link-set member's alias changes frame, so
 * the member's window never keeps a frame its slot no longer maps. */
extern "C" void warp_mem_ring3_slot_page_follow(uint64_t slot_va_base, uint64_t slot_page,
                                                uint64_t phys, int writable) {
    Ring3LinmemMapState* state = ring3_slot_map(slot_va_base, false);
    if (!state) {
        return;
    }
    const uint64_t va = slot_va_base + slot_page * kPageSize;
    const uint64_t flags =
        MEM_REGION_FLAG_READ | MEM_REGION_FLAG_USER | (writable ? MEM_REGION_FLAG_WRITE : 0u);
    ksync_spinlock_lock_noirq(&state->lock);
    const uint64_t root = __atomic_load_n(&state->user_root, __ATOMIC_RELAXED);
    if (root != 0 && va >= state->phys_base) {
        const uint64_t i = (va - state->phys_base) / kPageSize;
        if (i < state->pages) {
            const uint64_t user_va = state->user_va_base + i * kPageSize;
            if (phys == 0 || paging_map_4k_in_root(root, user_va, phys, flags) != 0) {
                (void)paging_unmap_4k_in_root(root, user_va);
            }
        }
    }
    ksync_spinlock_unlock_noirq(&state->lock);
}
#endif /* WASMOS_WASM_RUNTIME_WARP */

/* Kernel implementation of the vb::MemUtils interface declared by libs/warp; the
 * contracts are upstream's, and the notes below record only where this implementation
 * deviates.
 *
 * setPermissionRWX / setPermissionRX / setPermissionRW are not defined (see below).
 * uncommitVirtualMemory is a no-op: nothing is ever decommitted, so
 * committed memory is only reclaimed when the whole allocation is freed.
 * clearInstructionCache is paging_sync_instruction_cache, which does what the
 * architecture needs before freshly written code runs.  getStackInfo returns a
 * zero-filled struct — the kernel hands WARP its stack bounds directly instead.
 * allocAlignedMemory ignores the requested alignment and returns page-aligned memory,
 * which satisfies every alignment WARP asks for; it and reallocAlignedMemory throw std::bad_alloc
 * on exhaustion, which the driver's exception checkpoint turns into a longjmp rather than an
 * unwind. */

/* -----------------------------------------------------------------------
 * vb::MemUtils implementation
 * ----------------------------------------------------------------------- */

namespace {

/* Allocate `size` bytes, rounded up to whole pages, from the physical zone `type`
 * selects, and track the allocation.  JIT allocations come from WARP_JIT_PHYS_MIN
 * upward and everything else from WASMOS_BUFFER_PHYS_LIMIT upward, so a linear-memory
 * commit's zero-fill cannot land on JIT code.  The zone is an argument because
 * vb::MemUtils' own signatures carry none.  The tracking entry is claimed and filled in
 * one g_mmap_lock section BEFORE the direct-map alias is split into 4 KiB pages, so an
 * entry that cannot be allocated fails the allocation without splitting large pages or
 * spending page-table frames; a failed split releases the entry again.  Returns the
 * kernel alias, or nullptr when no frames, no mapping or no tracking entry is available;
 * nothing stays allocated on failure. */
uint8_t* alloc_paged_in_zone(size_t size, MmapType type) {
    uint64_t pages = round_up_page(static_cast<uint64_t>(size)) / kPageSize;
#ifdef WASMOS_WASM_RUNTIME_WARP
    uint64_t phys_min = (type == MMAP_JIT) ? WARP_JIT_PHYS_MIN : WASMOS_BUFFER_PHYS_LIMIT;
#else
    uint64_t phys_min = WASMOS_BUFFER_PHYS_LIMIT;
#endif
    uint64_t phys = pfa_alloc_pages_between(pages, phys_min, KERNEL_HIGHER_HALF_WINDOW_BYTES);
    if (!phys)
        return nullptr;

    uint8_t* virt = reinterpret_cast<uint8_t*>(phys | kHalfBase);
    /* Charged before g_mmap_lock is taken: the charge takes the shim's config lock,
     * and no path nests the two. */
    uint32_t owner = warp_mem_charge_bound(pages * kPageSize);
    ksync_spinlock_lock_noirq(&g_mmap_lock);
    auto* slot = alloc_entry();
    if (slot) {
        slot->virt = virt;
        slot->phys = phys;
        slot->pages = pages;
        slot->type = type;
        slot->data_offset = 0;
        slot->owner_pid = owner;
    }
    ksync_spinlock_unlock_noirq(&g_mmap_lock);
    if (!slot) {
        warp_mem_discharge(owner, pages * kPageSize);
        pfa_free_pages(phys, pages);
        return nullptr;
    }

    if (remap_direct_alias_pages(virt, pages) != 0) {
        klog_write("[warp-mem] remap_direct_alias_pages failed\n");
        ksync_spinlock_lock_noirq(&g_mmap_lock);
        clear_entry(slot);
        ksync_spinlock_unlock_noirq(&g_mmap_lock);
        warp_mem_discharge(owner, pages * kPageSize);
        pfa_free_pages(phys, pages);
        return nullptr;
    }
    return virt;
}

/* alloc_paged_in_zone for callers whose contract is to throw on exhaustion. */
uint8_t* alloc_paged_in_zone_or_throw(size_t size, MmapType type) {
    uint8_t* p = alloc_paged_in_zone(size, type);
    if (!p)
        throw std::bad_alloc();
    return p;
}

} // namespace

namespace vb {
namespace MemUtils {

size_t getOSMemoryPageSize() noexcept {
    return kPageSize;
}

size_t roundUpToOSMemoryPageSize(size_t n) noexcept {
    return static_cast<size_t>(round_up_page(static_cast<uint64_t>(n)));
}

size_t roundDownToOSMemoryPageSize(size_t n) noexcept {
    return n & ~(kPageSize - 1ULL);
}

MmapMemory allocPagedMemory(size_t size) {
    return MmapMemory{alloc_paged_in_zone(size, MMAP_OTHER), -1};
}

void freePagedMemory(uint8_t* ptr, size_t) noexcept {
    if (!ptr)
        return;
    uint64_t phys = 0;
    uint64_t pages = 0;
    uint32_t owner = 0;
    ksync_spinlock_lock_noirq(&g_mmap_lock);
    auto* e = find_entry(ptr);
    if (e) {
        phys = e->phys;
        pages = e->pages;
        owner = e->owner_pid;
        clear_entry(e);
    }
    ksync_spinlock_unlock_noirq(&g_mmap_lock);
    if (pages != 0) {
        warp_mem_discharge(owner, pages * kPageSize);
        pfa_free_pages(phys, pages);
    }
}

/* setPermissionRWX / setPermissionRX / setPermissionRW are not defined: every page
 * this allocator hands out is RWX and stays RWX, so a permission change cannot be
 * honoured, and a reference to one fails the kernel link instead of reporting a W^X
 * change that did not happen.  Nothing compiled into the kernel calls them; the
 * caller upstream, utils/ExecutableMemory.cpp, is replaced by the ExecutableMemory
 * below.
 * TODO: flip JIT pages to RX/RW through paging_map_4k (splitting the large page that
 * covers them) and define these; until then a code page stays writable and an
 * overwrite of JIT code is not caught. */

void memcpyAndClearInstrCache(uint8_t* dest, uint8_t const* src, size_t n) noexcept {
    __builtin_memcpy(dest, src, n);
    paging_sync_instruction_cache(dest, n);
}

void clearInstructionCache(uint8_t* addr, size_t n) noexcept {
    paging_sync_instruction_cache(addr, n);
}

uint8_t* allocAlignedMemory(size_t size, size_t) {
    return alloc_paged_in_zone_or_throw(size, MMAP_OTHER);
}

uint8_t* reallocAlignedMemory(uint8_t* old, size_t oldSz, size_t newSz, size_t alignment) {
    newSz = roundUpToOSMemoryPageSize(newSz);
    if (oldSz == newSz)
        return old;
    uint8_t* n = allocAlignedMemory(newSz, alignment);
    if (old) {
        size_t copy = oldSz < newSz ? oldSz : newSz;
        __builtin_memcpy(n, old, copy);
        freePagedMemory(old, oldSz);
    }
    return n;
}

void freeAlignedMemory(void* ptr) noexcept {
    if (ptr)
        freePagedMemory(static_cast<uint8_t*>(ptr), 0);
}

void* allocVirtualMemory(size_t size) {
    /* Linear memory + basedata, from the linmem zone. */
    return alloc_paged_in_zone_or_throw(size, MMAP_LINMEM);
}

void freeVirtualMemory(void* ptr, size_t size) noexcept {
    freePagedMemory(static_cast<uint8_t*>(ptr), size);
}

void commitVirtualMemory(void* ptr, size_t size) {
    if (!ptr || size == 0) {
        return;
    }
    uint64_t pages = round_up_page(static_cast<uint64_t>(size)) / kPageSize;
    (void)remap_direct_alias_pages(static_cast<uint8_t*>(ptr), pages);
}

void uncommitVirtualMemory(void* ptr, size_t size) {
    /* No-op: pages are never decommitted. */
    (void)ptr;
    (void)size;
}

uint8_t* mapRXMemory(size_t size, int32_t) {
    /* JIT working memory, from the JIT zone. */
    return alloc_paged_in_zone_or_throw(size, MMAP_JIT);
}

StackInfo getStackInfo() {
    /* Not used in the kernel — WARP's start() receives the stack top
     * directly.  Return a zero-filled struct. */
    return StackInfo{};
}

} // namespace MemUtils

/* -----------------------------------------------------------------------
 * vb::ExecutableMemory implementation
 * ----------------------------------------------------------------------- */

ExecutableMemory::ExecutableMemory(uint8_t const* data, size_t size)
    : ExecutableMemory(nullptr, size, -1) {
    if (size == 0)
        return;
    /* The compiled binary is JIT code; allocate from the JIT physical zone. */
    data_ = alloc_paged_in_zone_or_throw(size, MMAP_JIT);
    size_ = size;
    MemUtils::memcpyAndClearInstrCache(data_, data, size);
}

ExecutableMemory::ExecutableMemory(ExecutableMemory&& o) noexcept
    : data_(o.data_), size_(o.size_), fd_(o.fd_) {
    o.data_ = nullptr;
    o.size_ = 0;
    o.fd_ = -1;
}

ExecutableMemory& ExecutableMemory::operator=(ExecutableMemory&& o) & noexcept {
    swap(*this, std::move(o));
    return *this;
}

ExecutableMemory::~ExecutableMemory() noexcept {
    if (data_)
        freeExecutableMemory();
}

void ExecutableMemory::init(uint8_t const* data) {
    if (size_ == 0)
        return;
    data_ = alloc_paged_in_zone_or_throw(size_, MMAP_JIT);
    fd_ = -1;
    MemUtils::memcpyAndClearInstrCache(data_, data, size_);
}

void ExecutableMemory::freeExecutableMemory() const noexcept {
    MemUtils::freePagedMemory(data_, size_);
}

} // namespace vb
