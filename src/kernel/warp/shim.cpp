/* warp/shim.cpp - Freestanding C++ ABI shim and kernel allocator bindings for WARP.
 *
 * Provides three things:
 *   1. C++ ABI (operator new/delete, __cxa_* stubs) so WARP's C++14 library
 *      links against the bare-metal kernel without libc++.
 *   2. Kernel allocator wrappers for WasmModule::initEnvironment.
 *   3. Per-PID configuration tracking and CPU-local runtime serialization,
 *      mirroring the wasm3/shim.c interface so wasm_driver.c can switch
 *      backends via WASMOS_WASM_RUNTIME without changing call sites.
 *
 * kalloc_small has no size query, so every block carries a prepended alloc
 * header and warp_krealloc reads the length from it.
 */

#include <cstddef>
#include <cstdint>

extern "C" {
#include "klog.h"
#include "slab.h"
#include "physmem.h"
#include "paging.h"
#include "memory.h"
#include "process.h"
#include "hashmap.h"
#include "list.h"
#include "linmem_slots.h"
#include "cpu_local.h"
#include "sync/spinlock.h"
}

#ifdef WASMOS_WASM_RUNTIME_WARP
/* Forward declarations: implemented in mem_utils_kernel.cpp.
 * Track large warp_kmalloc allocations so ring-3 phys-range queries work. */
extern "C" void warp_mem_kmalloc_register(uint64_t phys, uint64_t pages, uint64_t data_offset);
extern "C" void warp_mem_kmalloc_unregister(uint64_t phys);
extern "C" void warp_mem_ring3_linmem_slot_forget(uint64_t slot_va_base);
extern "C" void warp_mem_ring3_slot_page_follow(uint64_t slot_va_base, uint64_t slot_page,
                                                uint64_t phys, int writable);
#endif

/* Physical base of a page-backed allocation's kernel-alias pointer.  Routes
 * through the mem_utils tracking table / PT-walk so linmem VA-slot pointers
 * resolve correctly (identical to `virt - kHalfBase` for direct-mapped ones). */
extern "C" uint64_t warp_mem_alias_phys(uint64_t virt);

#include "src/WasmModule/WasmModule.hpp"
#include "src/core/common/Span.hpp"
#include "shim.h"

// ---------------------------------------------------------------------------
// 1. operator new/delete — backed by the kernel slab allocator.
//    __cxa_* ABI stubs live in warp/cxx_abi.cpp to avoid duplicate symbols.
// ---------------------------------------------------------------------------

/* Forward declarations — defined after the two-tier allocator below. */
static void* warp_kmalloc(size_t);
static void warp_kfree(void*);

/* Dedicated-VA linmem slot helpers (defined after the per-pid config table).
 * warp_linmem_move: relocate the just-identified linmem block into a per-app VA
 *   slot (reserve VA, commit+zero scattered phys on demand, base pinned).
 * warp_linmem_grow: commit more scattered zeroed pages into the slot in place.
 * warp_linmem_slot_free_pid: idempotent free (walk-unmap + pfa_free + release
 *   the slot), routed from BOTH warp_kfree(is_pages==2) and the reap hook. */
static void* warp_linmem_move(uint32_t pid, void* old_ptr, size_t old_bytes, size_t size);
/* Per-pid accounting of the allocator's blocks (defined after the per-pid config
 * table).  warp_charge records `pid` as the block's owner and adds the block's
 * footprint to that pid's total; warp_discharge takes it off again.  A block
 * charged to pid 0, or to a pid with no config, is charged to nobody
 * (owner_pid 0). */
namespace {
struct AllocHeader;
}
static void warp_charge(AllocHeader* hdr, uint32_t pid);
static void warp_discharge(AllocHeader* hdr);
static void* warp_kmalloc_for(size_t size, uint32_t pid);
static void* warp_linmem_grow(void* ptr, size_t size);
static void warp_linmem_slot_free_pid(uint32_t pid);
static void* warp_linmem_member_grow(void* ptr, size_t size);
static void warp_linmem_member_free(void* ptr);
/* The VA-slot pool itself (reserve/commit/decommit) lives in the shared
 * linmem_slots primitive; WARP layers its AllocHeader + per-pid config on top. */
/* Takes the pid's armed linmem reservation (warp_linmem_reserve_hint), leaving it
 * disarmed: returns the reserved bytes, or 0 when nothing is armed for `pid`. */
static uint64_t warp_linmem_reserve_claim(uint32_t pid);

/* operator new/delete use the two-tier allocator so that C++ objects of
 * any size (e.g., vb::WasmModule itself) are allocated correctly. */
void* operator new(size_t size) {
    return warp_kmalloc(size);
}
void* operator new[](size_t size) {
    return warp_kmalloc(size);
}
void operator delete(void* p) noexcept {
    warp_kfree(p);
}
void operator delete[](void* p) noexcept {
    warp_kfree(p);
}
void operator delete(void* p, size_t) noexcept {
    warp_kfree(p);
}
void operator delete[](void* p, size_t) noexcept {
    warp_kfree(p);
}

// ---------------------------------------------------------------------------
// 2. Kernel allocator — two-tier: slab for small, page allocator for large.
//    AllocHeader.is_pages == 1: page-backed, size = page count.
//    AllocHeader.is_pages == 3: dynamically grown WARP compiler small pool.
//    This allows WARP to allocate the large blocks it needs for compiler
//    scratch, JIT output code, and WASM linear memory.
// ---------------------------------------------------------------------------

namespace {

/* Header prepended to every block this allocator returns; the pointer handed out is
 * hdr + 1.  `is_pages` selects which free path applies and which of the other fields
 * mean anything: 1 = one contiguous physical run of `pages` frames in the kernel direct
 * map, 2 = the process's dedicated-VA linear-memory slot (scattered frames, `pages` is
 * how many are COMMITTED so far and `capacity` is the whole reserved slot), 3 = a
 * 256-byte block from the WARP small pool.  `size` is the last requested byte count and
 * `capacity` the usable bytes; a realloc within `capacity` only rewrites `size`.
 * `owner_pid` is the pid the block is charged to (warp_charge), 0 for none; for
 * is_pages == 2 it is also what routes a free to the right slot. */
struct AllocHeader {
    size_t size;        /* requested byte count */
    size_t capacity;    /* usable byte capacity */
    size_t pages;       /* page count for page-backed allocations */
    uint32_t is_pages;  /* 1 = contiguous page-alloc, 2 = linmem VA slot, 3 = WARP small pool,
                           4 = member linmem VA slot of a dylink.0 link set */
    uint32_t owner_pid; /* charged pid (0 = none); is_pages==2: the slot's owner */
};

/* kLargeThreshold: header + payload at or below this goes to the small pool; above it
 *   to whole physical pages.  112 is the largest usable slab block.
 * kHalfBase: kernel direct-map base — a frame inside KERNEL_HIGHER_HALF_WINDOW_BYTES is
 *   reachable at phys | kHalfBase.
 * kWarpSmallBlockSize: small-pool block stride; one page yields
 *   kWarpSmallBlocksPerPage blocks because block 0 holds the page's own metadata. */
static constexpr size_t kLargeThreshold = 112; /* slab max usable */
static constexpr uint64_t kHalfBase = KERNEL_HIGHER_HALF_BASE;
static constexpr size_t kPageSize = 4096UL;
static constexpr size_t kWarpSmallBlockSize = 256UL;

/* WARP's compiler makes many tiny, independently freed allocations.  They
 * must not consume the kernel-wide fixed slab classes: service metadata also
 * uses those classes, and the net TX queue made the former coupling visible.
 * These blocks grow one physical page at a time and return an empty page to
 * the PFA, so compiler capacity follows available physical memory. */
struct WarpSmallPage {
    WarpSmallPage* next;
    uint64_t phys;
    uint32_t free_blocks;
};
struct WarpSmallFreeBlock {
    WarpSmallFreeBlock* next;
};
static_assert(sizeof(WarpSmallPage) <= kWarpSmallBlockSize, "small-pool metadata fits first block");
static constexpr uint32_t kWarpSmallBlocksPerPage =
    static_cast<uint32_t>(kPageSize / kWarpSmallBlockSize) - 1U;
static WarpSmallPage* g_warp_small_pages = nullptr;
static WarpSmallFreeBlock* g_warp_small_free = nullptr;
static ksync_spinlock_t g_warp_small_lock;

static inline AllocHeader* header_of(void* p) {
    return reinterpret_cast<AllocHeader*>(static_cast<uint8_t*>(p) - sizeof(AllocHeader));
}

static inline uint64_t phys_of_pages_ptr(void* p) {
    return warp_mem_alias_phys(reinterpret_cast<uint64_t>(p));
}

static int warp_map_page_alias(uint64_t phys, uint64_t pages) {
    if (!phys || pages == 0) {
        return -1;
    }
    for (uint64_t i = 0; i < pages; ++i) {
        uint64_t page_phys = phys + (i * kPageSize);
        uint64_t page_virt = page_phys + kHalfBase;
        if (paging_map_4k(page_virt,
                          page_phys,
                          MEM_REGION_FLAG_READ | MEM_REGION_FLAG_WRITE | MEM_REGION_FLAG_EXEC) !=
            0) {
            return -1;
        }
    }
    return 0;
}

static WarpSmallPage* warp_small_page_for(void* raw) {
    return reinterpret_cast<WarpSmallPage*>(reinterpret_cast<uintptr_t>(raw) & ~(kPageSize - 1U));
}

static void* warp_small_alloc(void) {
    ksync_spinlock_lock(&g_warp_small_lock);
    if (g_warp_small_free == nullptr) {
        uint64_t phys =
            pfa_alloc_pages_between(1U, WASMOS_BUFFER_PHYS_LIMIT, KERNEL_HIGHER_HALF_WINDOW_BYTES);
        if (!phys || warp_map_page_alias(phys, 1U) != 0) {
            if (phys) {
                pfa_free_pages(phys, 1U);
            }
            ksync_spinlock_unlock(&g_warp_small_lock);
            return nullptr;
        }
        auto* page = reinterpret_cast<WarpSmallPage*>(phys | kHalfBase);
        page->next = g_warp_small_pages;
        page->phys = phys;
        page->free_blocks = kWarpSmallBlocksPerPage;
        g_warp_small_pages = page;
        for (uint32_t i = 1U; i <= kWarpSmallBlocksPerPage; ++i) {
            auto* block = reinterpret_cast<WarpSmallFreeBlock*>(reinterpret_cast<uint8_t*>(page) +
                                                                i * kWarpSmallBlockSize);
            block->next = g_warp_small_free;
            g_warp_small_free = block;
        }
    }
    WarpSmallFreeBlock* block = g_warp_small_free;
    g_warp_small_free = block->next;
    WarpSmallPage* page = warp_small_page_for(block);
    --page->free_blocks;
    ksync_spinlock_unlock(&g_warp_small_lock);
    return block;
}

static void warp_small_free(void* raw) {
    WarpSmallPage* page = warp_small_page_for(raw);
    ksync_spinlock_lock(&g_warp_small_lock);
    auto* block = static_cast<WarpSmallFreeBlock*>(raw);
    block->next = g_warp_small_free;
    g_warp_small_free = block;
    ++page->free_blocks;
    if (page->free_blocks != kWarpSmallBlocksPerPage) {
        ksync_spinlock_unlock(&g_warp_small_lock);
        return;
    }

    WarpSmallFreeBlock** link = &g_warp_small_free;
    while (*link != nullptr) {
        uintptr_t addr = reinterpret_cast<uintptr_t>(*link);
        if ((addr & ~(kPageSize - 1U)) == reinterpret_cast<uintptr_t>(page)) {
            *link = (*link)->next;
        } else {
            link = &(*link)->next;
        }
    }
    WarpSmallPage** page_link = &g_warp_small_pages;
    while (*page_link != nullptr && *page_link != page) {
        page_link = &(*page_link)->next;
    }
    if (*page_link == page) {
        *page_link = page->next;
        pfa_free_pages(page->phys, 1U);
    }
    ksync_spinlock_unlock(&g_warp_small_lock);
}

} // namespace

/* A block charged to the pid bound to this CPU (warp_runtime_enter). */
static void* warp_kmalloc(size_t const size) {
    return warp_kmalloc_for(size, cpu_local()->wasm3_heap_bound_pid);
}

static void* warp_kmalloc_for(size_t const size, uint32_t const pid) {
    size_t total = sizeof(AllocHeader) + size;

    if (total <= kLargeThreshold) {
        /* Small path: WARP-private, dynamically backed pool. */
        void* raw = warp_small_alloc();
        if (!raw) {
            klog_printf("[warp-mem] small pool alloc failed size=%llu total=%llu\n",
                        (unsigned long long)size,
                        (unsigned long long)total);
            return nullptr;
        }
        auto* hdr = static_cast<AllocHeader*>(raw);
        hdr->size = size;
        hdr->capacity = kWarpSmallBlockSize - sizeof(AllocHeader);
        hdr->pages = 0;
        hdr->is_pages = 3;
        warp_charge(hdr, pid);
        return hdr + 1;
    } else {
        /* Large path: physical page allocator */
        uint64_t pages = (static_cast<uint64_t>(total) + kPageSize - 1) / kPageSize;
        uint64_t phys = pfa_alloc_pages_between(
            pages, WASMOS_BUFFER_PHYS_LIMIT, KERNEL_HIGHER_HALF_WINDOW_BYTES);
        if (!phys) {
            return nullptr;
        }
        if (warp_map_page_alias(phys, pages) != 0) {
            pfa_free_pages(phys, pages);
            return nullptr;
        }
#ifdef WASMOS_WASM_RUNTIME_WARP
        warp_mem_kmalloc_register(phys, pages, sizeof(AllocHeader));
#endif
        auto* hdr = reinterpret_cast<AllocHeader*>(phys | kHalfBase);
        hdr->size = size;
        hdr->capacity = pages * kPageSize - sizeof(AllocHeader);
        hdr->pages = pages;
        hdr->is_pages = 1;
        warp_charge(hdr, pid);
        return hdr + 1;
    }
}

static void* warp_krealloc(void* const ptr, size_t const size) {
    if (!ptr)
        return warp_kmalloc(size);
    AllocHeader* old_hdr = header_of(ptr);
    size_t old_bytes = old_hdr->size;

    /* Dedicated-VA linmem slot (is_pages==2): dispatch FIRST — its VA base is
     * NOT in the direct map, so phys_of_pages_ptr() on it would be garbage. */
    if (old_hdr->is_pages == 4) {
        if (!size) {
            warp_linmem_member_free(ptr);
            return nullptr;
        }
        return size <= old_hdr->capacity ? warp_linmem_member_grow(ptr, size) : nullptr;
    }
    if (old_hdr->is_pages == 2) {
        if (!size) {
            warp_linmem_slot_free_pid(old_hdr->owner_pid); /* idempotent */
            return nullptr;
        }
        if (size <= old_hdr->capacity) {
            /* Commit-on-demand: unlike a contiguous block, [committed, size) is
             * not yet backed — warp_linmem_grow maps+zeroes the new pages and
             * returns the SAME base (no relocation). */
            return warp_linmem_grow(ptr, size);
        }
        return nullptr; /* exceeds the reserved VA slot */
    }

    if (!size) {
        /* Free only (contiguous page block or slab). */
        warp_discharge(old_hdr);
        if (old_hdr->is_pages == 3) {
            warp_small_free(old_hdr);
        } else if (old_hdr->is_pages == 1) {
#ifdef WASMOS_WASM_RUNTIME_WARP
            warp_mem_kmalloc_unregister(phys_of_pages_ptr(old_hdr));
#endif
            pfa_free_pages(phys_of_pages_ptr(old_hdr), old_hdr->pages);
        }
        return nullptr;
    }

    if (size <= old_hdr->capacity) {
        old_hdr->size = size;
        return ptr;
    }

    /* Grow.  The first growth of a page-backed block identifies the WARP
     * linmem/job-memory block (the only page-backed block that grows).  If a
     * reservation is pending, MOVE it into a dedicated per-app VA slot: reserve
     * the VA once, commit scattered physical pages on demand, base pinned for
     * the app's lifetime (no relocation → buffer/DMA maps stay valid). */
    /* The hint is per pid and claimed only for the pid bound to this CPU, so a
     * spawn arming its own hint on another CPU can neither steal this one nor
     * overwrite it; the exchange inside the claim makes one arming move one
     * block. */
    uint32_t bound_pid = cpu_local()->wasm3_heap_bound_pid;
    uint64_t reserve =
        (old_hdr->is_pages == 1 && bound_pid != 0) ? warp_linmem_reserve_claim(bound_pid) : 0;
    if (reserve != 0) {
        uint32_t pid = bound_pid;
#if WASMOS_TRACE
        klog_printf("[trace-linmem] hint claim pid=%u size=%llx reserve=%llx oldpages=%llx\n",
                    (unsigned)pid,
                    (unsigned long long)size,
                    (unsigned long long)reserve,
                    (unsigned long long)old_hdr->pages);
#endif
        void* moved = warp_linmem_move(pid, ptr, old_bytes, size);
        if (moved) {
            return moved; /* old contiguous block freed inside warp_linmem_move */
        }
        /* Linear memory never relocates: buffer overlays remap pages of its
         * kernel alias, so a moving block would carry those holes into the copy
         * (and hand its frames back without an alias). Failing the grow fails
         * the module's load (wasm_driver_start). */
        klog_printf("[warp] linear memory of pid %u has no slot (none free, or commit "
                    "failed); refusing the module\n",
                    (unsigned)pid);
        return nullptr;
    }

    size_t target = size;
    if (old_hdr->is_pages && old_hdr->capacity < (SIZE_MAX / 2)) {
        size_t grown = old_hdr->capacity * 2;
        if (grown > target) {
            target = grown;
        }
    }

    /* The grown block stays on the books of the pid the old one was charged to,
     * whichever pid this CPU is bound to now. */
    void* n = warp_kmalloc_for(
        target, old_hdr->owner_pid != 0 ? old_hdr->owner_pid : cpu_local()->wasm3_heap_bound_pid);
    if (!n) {
        return nullptr;
    }
    header_of(n)->size = size;
    size_t copy = old_bytes < size ? old_bytes : size;
    __builtin_memcpy(n, ptr, copy);

    warp_discharge(old_hdr);
    if (old_hdr->is_pages == 1) {
#ifdef WASMOS_WASM_RUNTIME_WARP
        warp_mem_kmalloc_unregister(phys_of_pages_ptr(old_hdr));
#endif
        pfa_free_pages(phys_of_pages_ptr(old_hdr), old_hdr->pages);
    } else if (old_hdr->is_pages == 3) {
        warp_small_free(old_hdr);
    }
    return n;
}

static void warp_kfree(void* const ptr) {
    if (!ptr)
        return;
    AllocHeader* hdr = header_of(ptr);
    if (hdr->is_pages == 4) {
        warp_linmem_member_free(ptr);
        return;
    }
    if (hdr->is_pages == 2) {
        /* Dedicated-VA linmem slot — dispatch BEFORE phys_of_pages_ptr (its VA
         * base is not in the direct map).  Idempotent with the reap-path free. */
        warp_linmem_slot_free_pid(hdr->owner_pid);
        return;
    }
    warp_discharge(hdr);
    if (hdr->is_pages == 3) {
        warp_small_free(hdr);
    } else if (hdr->is_pages == 1) {
#ifdef WASMOS_WASM_RUNTIME_WARP
        warp_mem_kmalloc_unregister(phys_of_pages_ptr(hdr));
#endif
        pfa_free_pages(phys_of_pages_ptr(hdr), hdr->pages);
    }
}

// ---------------------------------------------------------------------------
// 3. Kernel ILogger — routes WARP diagnostics through klog_write
// ---------------------------------------------------------------------------

namespace {

class KernelLogger final : public vb::ILogger {
  public:
    KernelLogger& operator<<(char const* const msg) override {
        if (msg)
            klog_write(msg);
        return *this;
    }
    KernelLogger& operator<<(const vb::Span<char const>& msg) override {
        if (msg.data() && msg.size() > 0) {
            char buf[128];
            size_t n = msg.size() < 127 ? msg.size() : 127;
            __builtin_memcpy(buf, msg.data(), n);
            buf[n] = '\0';
            klog_write(buf);
        }
        return *this;
    }
    KernelLogger& operator<<(uint32_t const) override {
        return *this;
    }
};

static KernelLogger g_kernel_logger;

} // namespace

// ILogger accessor.
/* The ILogger that routes WARP diagnostics to klog.  Currently unreferenced —
 * warp_driver.cpp constructs its own logger — so the returned object is a live but
 * unused singleton.  The reference stays valid for the life of the kernel. */
vb::ILogger& warp_kernel_logger() {
    return g_kernel_logger;
}

// ---------------------------------------------------------------------------
// 4. Per-PID configuration table
// ---------------------------------------------------------------------------

namespace {

/* Per-pid WARP heap state.  `heap_size` / `heap_max` are the bytes passed to
 * warp_heap_configure, stored unmodified.  The remaining fields describe the dedicated
 * linear-memory VA slot and are only populated once the block has moved into one:
 * `linmem_slot` is LINMEM_SLOT_NONE until then, `linmem_reserved` is the slot's
 * capacity (the ceiling the overlay mapper places windows below), and
 * `linmem_committed_pages` tracks how much of the slot is backed so teardown knows what
 * to decommit. */
struct WarpPidConfig {
    uint64_t heap_size;
    uint64_t heap_max;
    uint64_t linmem_reserved;        /* slot capacity (bytes): the overlay ceiling */
    uint32_t linmem_slot;            /* dedicated-VA slot index, or LINMEM_SLOT_NONE */
    uint64_t linmem_va_base;         /* VA slot base (linmem_slot_header) */
    uint64_t linmem_committed_pages; /* pages committed into the slot so far */
    /* Armed reservation (bytes) for the block's first grow, 0 when not armed;
     * written by warp_linmem_reserve_hint, taken by warp_linmem_reserve_claim. */
    uint64_t linmem_reserve_pending;
    /* dylink.0 link set (warp_linmem_link_set_hint). `linmem_page0`: the slot page
     * where the main block's linear memory starts, 0 outside a link set.
     * `pending_page0`/`pending_member`: what the armed move makes of the next
     * block. `members`: the member slots (WarpMemberSlot), made with the first
     * one; guarded by g_pid_config_lock. */
    uint64_t linmem_page0;
    uint64_t pending_page0;
    uint8_t pending_member;
    uint8_t members_ready;
    list_t members;
    /* Bytes charged to the pid: allocator blocks (warp_charge; page-backed blocks
     * at whole pages, small-pool blocks at their 256-byte stride) and paged
     * runtime memory such as executable code (warp_mem_charge_bound).  Read and
     * written only under g_pid_config_lock. */
    uint64_t charged_bytes;
    uint8_t configured;
};

/* LINMEM_SLOT_NONE comes from linmem_slots.h (shared with the slot primitive). */

/* Per-pid heap configuration, keyed by pid in a growable hashmap (no fixed
 * process-count bound).  Created on configure and removed on exit via
 * warp_heap_release (driven from warp_release_pid in warp/link.cpp).  Lazily
 * initialized on first configure since shim.cpp has no init entry point. */
static hashmap_t g_pid_config_map;
/* Guards g_pid_config_map's lazy init and its bucket array: processes on
 * different CPUs configure, look up and release their own pids concurrently,
 * and an insert that rehashes frees the array a concurrent lookup walks. A
 * returned WarpPidConfig stays valid without the lock -- nodes never move and a
 * pid's entry is removed only by its own reap (warp_heap_release). */
static ksync_spinlock_t g_pid_config_lock;
static uint8_t g_env_initialized = 0;

static WarpPidConfig* pid_config_get(uint32_t pid) {
    WarpPidConfig* cfg = nullptr;
    ksync_spinlock_lock(&g_pid_config_lock);
    if (g_pid_config_map.bucket_count != 0) {
        cfg = static_cast<WarpPidConfig*>(hashmap_get(&g_pid_config_map, pid));
    }
    ksync_spinlock_unlock(&g_pid_config_lock);
    return cfg;
}

} // namespace

/* Footprint of an allocator block: what it takes out of physical memory. */
static uint64_t warp_block_bytes(const AllocHeader* hdr) {
    if (hdr->is_pages == 1) {
        return static_cast<uint64_t>(hdr->pages) * kPageSize;
    }
    if (hdr->is_pages == 3) {
        return kWarpSmallBlockSize;
    }
    return 0;
}

/* Add `bytes` to `pid`'s charged total; returns `pid`, or 0 when the pid has no
 * config (the bytes are then charged to nobody).  The lookup and the update are
 * one g_pid_config_lock section: the config node is freed by the pid's reap
 * (warp_heap_release), which may run on another CPU while this one charges. */
static uint32_t warp_charge_pid(uint32_t pid, uint64_t bytes) {
    if (pid == 0) {
        return 0;
    }
    ksync_spinlock_lock(&g_pid_config_lock);
    WarpPidConfig* cfg = g_pid_config_map.bucket_count != 0
                             ? static_cast<WarpPidConfig*>(hashmap_get(&g_pid_config_map, pid))
                             : nullptr;
    if (cfg) {
        cfg->charged_bytes += bytes;
    }
    ksync_spinlock_unlock(&g_pid_config_lock);
    return cfg ? pid : 0;
}

/* Take `bytes` off `pid`'s charged total, under the same lock.  A pid whose config
 * is gone (the block outlived its process) is ignored.  Saturating:
 * warp_heap_configure zeroes the total, so a block charged before a re-configure
 * of the same pid must not wrap it below zero. */
static void warp_discharge_pid(uint32_t pid, uint64_t bytes) {
    if (pid == 0) {
        return;
    }
    ksync_spinlock_lock(&g_pid_config_lock);
    WarpPidConfig* cfg = g_pid_config_map.bucket_count != 0
                             ? static_cast<WarpPidConfig*>(hashmap_get(&g_pid_config_map, pid))
                             : nullptr;
    if (cfg) {
        cfg->charged_bytes = cfg->charged_bytes > bytes ? cfg->charged_bytes - bytes : 0;
    }
    ksync_spinlock_unlock(&g_pid_config_lock);
}

static void warp_charge(AllocHeader* hdr, uint32_t pid) {
    hdr->owner_pid = warp_charge_pid(pid, warp_block_bytes(hdr));
}

static void warp_discharge(AllocHeader* hdr) {
    if (hdr->is_pages == 2 || hdr->is_pages == 4 || hdr->owner_pid == 0) {
        return;
    }
    warp_discharge_pid(hdr->owner_pid, warp_block_bytes(hdr));
    hdr->owner_pid = 0;
}

/* ---- Dedicated-VA linmem slots ------------------------------------------- *
 * Each app's WARP linmem block lives in a VA slot from the shared linmem_slots
 * pool (paging.h WARP_LINMEM_* window): the VA is reserved once, scattered
 * physical pages are committed on demand as the block grows, so the base is
 * pinned for the app's lifetime (no relocation).  The functions below are the
 * WARP glue — AllocHeader tagging and per-pid config — over that primitive.
 *
 * The block's data (WARP's job memory: basedata, then linear memory) starts
 * kLinmemSlotDataOffset into the slot, a page boundary, with the AllocHeader
 * at the end of the page before it. WARP pads the basedata to whole pages
 * (Basedata::length), so linear memory starts on a page boundary too: the
 * header page is never mapped for ring 3, and the instances of a dylink.0
 * link set can map the same linear-memory frames into their own slots
 * (docs/architecture/41-dynamic-libraries.md). */
static constexpr uint64_t kLinmemSlotDataOffset = kPageSize;

static AllocHeader* linmem_slot_header(uint64_t va_base) {
    return reinterpret_cast<AllocHeader*>(
        static_cast<uintptr_t>(va_base + kLinmemSlotDataOffset - sizeof(AllocHeader)));
}

/* Move the just-identified linmem block into a dedicated per-app VA slot.
 * Returns the new memoryBase (va_base + AllocHeader), or nullptr on failure
 * (caller falls back to the legacy contiguous realloc). */
static uint64_t warp_linmem_reserve_claim(uint32_t pid) {
    WarpPidConfig* cfg = pid_config_get(pid);
    if (!cfg) {
        return 0;
    }
    return __atomic_exchange_n(&cfg->linmem_reserve_pending, 0ULL, __ATOMIC_ACQ_REL);
}

static void* warp_linmem_member_move(uint32_t pid, WarpPidConfig* cfg, uint64_t page0,
                                     void* old_ptr, size_t old_bytes, size_t size);

static void* warp_linmem_move(uint32_t pid, void* old_ptr, size_t old_bytes, size_t size) {
    WarpPidConfig* cfg = pid_config_get(pid);
    if (!cfg) {
        return nullptr;
    }
    uint64_t page0 = cfg->pending_page0;
    cfg->pending_page0 = 0;
    if (cfg->pending_member) {
        cfg->pending_member = 0;
        return warp_linmem_member_move(pid, cfg, page0, old_ptr, old_bytes, size);
    }
    int slot = linmem_slot_alloc();
    if (slot < 0) {
        return nullptr;
    }
    uint64_t va_base = linmem_slot_va((uint32_t)slot);
    uint64_t need_pages = (kLinmemSlotDataOffset + (uint64_t)size + kPageSize - 1) / kPageSize;
    if (linmem_slot_commit(va_base, 0, need_pages) != 0) {
        linmem_slot_release((uint32_t)slot);
        return nullptr;
    }
    AllocHeader* nh = linmem_slot_header(va_base);
    nh->size = size;
    /* Logical capacity = the whole reserved slot past the header page; grows
     * commit on demand up to it without ever relocating. */
    nh->capacity = WARP_LINMEM_VA_STRIDE - kLinmemSlotDataOffset;
    nh->pages = need_pages; /* committed pages so far */
    nh->is_pages = 2;
    nh->owner_pid = pid;
    void* nmem = reinterpret_cast<void*>(static_cast<uintptr_t>(va_base + kLinmemSlotDataOffset));
    __builtin_memcpy(nmem, old_ptr, old_bytes < size ? old_bytes : size);

    cfg->linmem_slot = (uint32_t)slot;
    cfg->linmem_va_base = va_base;
    cfg->linmem_committed_pages = need_pages;
    cfg->linmem_page0 = page0;
    linmem_slot_set_owner((uint32_t)slot, pid);
    cfg->linmem_reserved = nh->capacity;
#if WASMOS_TRACE
    klog_printf("[trace-linmem] move pid=%u va=%llx committed_pages=%llx reserved=%llx\n",
                (unsigned)pid,
                (unsigned long long)va_base,
                (unsigned long long)need_pages,
                (unsigned long long)cfg->heap_size);
#endif

    /* Free the old contiguous direct-map block; from here the linear memory is
     * counted through linmem_committed_pages instead. */
    AllocHeader* old_hdr = header_of(old_ptr);
    warp_discharge(old_hdr);
#ifdef WASMOS_WASM_RUNTIME_WARP
    warp_mem_kmalloc_unregister(phys_of_pages_ptr(old_hdr));
#endif
    pfa_free_pages(phys_of_pages_ptr(old_hdr), old_hdr->pages);
    return nmem;
}

/* A member slot of a dylink.0 link set: a library instance's block, whose
 * linear-memory pages [page0, ...) are the main block's frames at
 * [main page0, ...); its pages below page0 (header and basedata) are its own. */
struct WarpMemberSlot {
    uint32_t slot;
    uint32_t pid;
    uint64_t va_base;
    uint64_t page0;
    uint64_t committed_pages;
};

/* Serialises every change to a member slot's aliases of the main block's frames:
 * the aliasing of member growth (member_commit), a member slot's creation and
 * release, and warp_linmem_members_follow. Under it the member list of a link set
 * is stable and a member's committed_pages is the range its aliases cover, so a
 * follow neither misses an alias being made from a frame it replaces nor maps
 * into a member slot that is being released. Taken before g_pid_config_lock;
 * the page tables are changed under it, never under g_pid_config_lock. */
static ksync_spinlock_t g_member_alias_lock;

/* The member record of the slot at `va_base`, or nullptr. A record is removed
 * only by its own instance's free or by its pid's teardown, neither of which
 * runs while that instance's block is used, so the pointer outlives the lock. */
static WarpMemberSlot* member_slot_find(WarpPidConfig* cfg, uint64_t va_base) {
    WarpMemberSlot* found = nullptr;
    ksync_spinlock_lock(&g_pid_config_lock);
    if (cfg->members_ready) {
        list_iter_t it;
        for (void* p = list_first(&cfg->members, &it); p; p = list_next(&it)) {
            auto* m = static_cast<WarpMemberSlot*>(p);
            if (m->va_base == va_base) {
                found = m;
                break;
            }
        }
    }
    ksync_spinlock_unlock(&g_pid_config_lock);
    return found;
}

/* Back member pages [from, to) of `m`: its own pages below page0 are committed
 * in its slot; its linear-memory pages are committed in the main block's slot
 * (pages already there keep their frames) and aliased into the member's.
 * Caller holds g_member_alias_lock. */
static int member_commit(WarpPidConfig* cfg, WarpMemberSlot* m, uint64_t from, uint64_t to) {
    uint64_t own_to = to < m->page0 ? to : m->page0;
    if (from < own_to && linmem_slot_commit(m->va_base, from, own_to) != 0) {
        return -1;
    }
    uint64_t shared_from = from > m->page0 ? from : m->page0;
    if (shared_from >= to) {
        return 0;
    }
    uint64_t main_from = shared_from - m->page0 + cfg->linmem_page0;
    uint64_t main_to = to - m->page0 + cfg->linmem_page0;
    if (linmem_slot_commit(cfg->linmem_va_base, main_from, main_to) != 0) {
        return -1;
    }
    if (main_to > cfg->linmem_committed_pages) {
        cfg->linmem_committed_pages = main_to;
        linmem_slot_header(cfg->linmem_va_base)->pages = main_to;
    }
    return linmem_slot_alias(m->va_base, shared_from, to, cfg->linmem_va_base, main_from);
}

/* Move a link-set library instance's just-identified block into a member slot
 * (warp_linmem_link_set_hint). The old block holds only the basedata, which is
 * all that is copied: the linear memory is the link set's already. */
static void* warp_linmem_member_move(uint32_t pid, WarpPidConfig* cfg, uint64_t page0,
                                     void* old_ptr, size_t old_bytes, size_t size) {
    if (cfg->linmem_slot == LINMEM_SLOT_NONE || cfg->linmem_page0 == 0 || page0 == 0) {
        klog_printf("[warp] link-set library of pid %u has no main linear memory\n", (unsigned)pid);
        return nullptr;
    }
    int slot = linmem_slot_alloc();
    if (slot < 0) {
        return nullptr;
    }
    ksync_spinlock_lock(&g_member_alias_lock);
    ksync_spinlock_lock(&g_pid_config_lock);
    if (!cfg->members_ready) {
        cfg->members_ready =
            list_init(&cfg->members, sizeof(WarpMemberSlot), LIST_IMPL_LINKED, 0) == 0 ? 1 : 0;
    }
    auto* m =
        cfg->members_ready ? static_cast<WarpMemberSlot*>(list_alloc(&cfg->members)) : nullptr;
    ksync_spinlock_unlock(&g_pid_config_lock);
    if (!m) {
        ksync_spinlock_unlock(&g_member_alias_lock);
        linmem_slot_release((uint32_t)slot);
        return nullptr;
    }
    m->slot = (uint32_t)slot;
    m->pid = pid;
    m->va_base = linmem_slot_va((uint32_t)slot);
    m->page0 = page0;
    uint64_t need_pages = (kLinmemSlotDataOffset + (uint64_t)size + kPageSize - 1) / kPageSize;
    if (member_commit(cfg, m, 0, need_pages) != 0) {
        linmem_slot_unmap(m->va_base, page0, need_pages);
        linmem_slot_decommit(m->va_base, page0);
        linmem_slot_release((uint32_t)slot);
        ksync_spinlock_lock(&g_pid_config_lock);
        list_remove(&cfg->members, m);
        ksync_spinlock_unlock(&g_pid_config_lock);
        ksync_spinlock_unlock(&g_member_alias_lock);
        return nullptr;
    }
    m->committed_pages = need_pages;
    ksync_spinlock_unlock(&g_member_alias_lock);
    AllocHeader* nh = linmem_slot_header(m->va_base);
    nh->size = size;
    nh->capacity = WARP_LINMEM_VA_STRIDE - kLinmemSlotDataOffset;
    nh->pages = need_pages;
    nh->is_pages = 4;
    nh->owner_pid = pid;
    linmem_slot_set_owner((uint32_t)slot, pid);
    void* nmem =
        reinterpret_cast<void*>(static_cast<uintptr_t>(m->va_base + kLinmemSlotDataOffset));
    uint64_t basedata = page0 * kPageSize - kLinmemSlotDataOffset;
    uint64_t copy = old_bytes < size ? old_bytes : size;
    __builtin_memcpy(nmem, old_ptr, copy < basedata ? copy : basedata);

    AllocHeader* old_hdr = header_of(old_ptr);
    warp_discharge(old_hdr);
#ifdef WASMOS_WASM_RUNTIME_WARP
    warp_mem_kmalloc_unregister(phys_of_pages_ptr(old_hdr));
#endif
    pfa_free_pages(phys_of_pages_ptr(old_hdr), old_hdr->pages);
    return nmem;
}

static void* warp_linmem_member_grow(void* ptr, size_t size) {
    AllocHeader* hdr = header_of(ptr);
    uint64_t va_base = reinterpret_cast<uint64_t>(ptr) - kLinmemSlotDataOffset;
    WarpPidConfig* cfg = pid_config_get(hdr->owner_pid);
    WarpMemberSlot* m = cfg ? member_slot_find(cfg, va_base) : nullptr;
    if (!m) {
        return nullptr;
    }
    uint64_t need_pages = (kLinmemSlotDataOffset + (uint64_t)size + kPageSize - 1) / kPageSize;
    if (need_pages > m->committed_pages) {
        ksync_spinlock_lock(&g_member_alias_lock);
        int rc = member_commit(cfg, m, m->committed_pages, need_pages);
        if (rc == 0) {
            m->committed_pages = need_pages;
        }
        ksync_spinlock_unlock(&g_member_alias_lock);
        if (rc != 0) {
            return nullptr;
        }
        hdr->pages = need_pages;
    }
    hdr->size = size;
    return ptr;
}

/* Release a member slot: its aliases of the link set's frames are unmapped, its
 * own pages freed. Runs before the main block's slot goes (wasm_driver_stop
 * frees the library instances first; warp_linmem_slot_free_pid frees any member
 * left), so no frame is freed while a member still maps it. */
static void member_release(WarpPidConfig* cfg, WarpMemberSlot* m) {
    ksync_spinlock_lock(&g_member_alias_lock);
#ifdef WASMOS_WASM_RUNTIME_WARP
    warp_mem_ring3_linmem_slot_forget(m->va_base);
#endif
    linmem_slot_unmap(m->va_base, m->page0, m->committed_pages);
    linmem_slot_decommit(m->va_base, m->page0);
    linmem_slot_release(m->slot);
    ksync_spinlock_lock(&g_pid_config_lock);
    list_remove(&cfg->members, m);
    ksync_spinlock_unlock(&g_pid_config_lock);
    ksync_spinlock_unlock(&g_member_alias_lock);
}

static void warp_linmem_member_free(void* ptr) {
    AllocHeader* hdr = header_of(ptr);
    uint64_t va_base = reinterpret_cast<uint64_t>(ptr) - kLinmemSlotDataOffset;
    WarpPidConfig* cfg = pid_config_get(hdr->owner_pid);
    WarpMemberSlot* m = cfg ? member_slot_find(cfg, va_base) : nullptr;
    if (m) {
        member_release(cfg, m);
    }
}

/* Commit-on-demand growth of a VA-slot block; returns the SAME base. */
static void* warp_linmem_grow(void* ptr, size_t size) {
    AllocHeader* hdr = header_of(ptr);
    uint64_t va_base = reinterpret_cast<uint64_t>(ptr) - kLinmemSlotDataOffset;
    uint64_t need_pages = (kLinmemSlotDataOffset + (uint64_t)size + kPageSize - 1) / kPageSize;
    if (need_pages > hdr->pages) {
        if (linmem_slot_commit(va_base, hdr->pages, need_pages) != 0) {
            return nullptr;
        }
        hdr->pages = need_pages;
        WarpPidConfig* cfg = pid_config_get(hdr->owner_pid);
        if (cfg) {
            cfg->linmem_committed_pages = need_pages;
        }
    }
    hdr->size = size;
    return ptr;
}

/* Idempotent free: walk-unmap + pfa_free the committed pages and release the
 * slot.  Routed from BOTH warp_kfree(is_pages==2) and the reap hook
 * (warp_heap_release); the linmem_slot==NONE guard makes the second a no-op,
 * mirroring the ZOMBIE->REAPING idempotency. */
static void warp_linmem_slot_free_pid(uint32_t pid) {
    WarpPidConfig* cfg = pid_config_get(pid);
    if (!cfg) {
        return;
    }
    if (cfg->members_ready) {
        list_iter_t it;
        for (void* p = list_first(&cfg->members, &it); p; p = list_first(&cfg->members, &it)) {
            member_release(cfg, static_cast<WarpMemberSlot*>(p));
        }
    }
    if (cfg->linmem_slot == LINMEM_SLOT_NONE) {
        return;
    }
#ifdef WASMOS_WASM_RUNTIME_WARP
    warp_mem_ring3_linmem_slot_forget(cfg->linmem_va_base);
#endif
    linmem_slot_decommit(cfg->linmem_va_base, cfg->linmem_committed_pages);
    linmem_slot_release(cfg->linmem_slot);
    cfg->linmem_slot = LINMEM_SLOT_NONE;
    cfg->linmem_va_base = 0;
    cfg->linmem_committed_pages = 0;
}

// ---------------------------------------------------------------------------
// 5. Public C API
// ---------------------------------------------------------------------------

extern "C" {

void warp_heap_configure(uint32_t pid, uint64_t initial_size, uint64_t max_size) {
    if (pid == 0)
        return;
    ksync_spinlock_lock(&g_pid_config_lock);
    if (!g_env_initialized) {
        vb::WasmModule::initEnvironment(warp_kmalloc, warp_krealloc, warp_kfree);
        g_env_initialized = 1;
    }
    if (g_pid_config_map.bucket_count == 0) {
        hashmap_init(&g_pid_config_map, sizeof(WarpPidConfig), 64);
    }
    WarpPidConfig* cfg = static_cast<WarpPidConfig*>(hashmap_put(&g_pid_config_map, pid));
    ksync_spinlock_unlock(&g_pid_config_lock);
    if (!cfg)
        return;
    cfg->heap_size = initial_size;
    cfg->heap_max = max_size;
    cfg->linmem_reserved = 0;
    cfg->linmem_slot = LINMEM_SLOT_NONE; /* no VA slot until first grow */
    cfg->linmem_va_base = 0;
    cfg->linmem_committed_pages = 0;
    cfg->linmem_reserve_pending = 0;
    cfg->linmem_page0 = 0;
    cfg->pending_page0 = 0;
    cfg->pending_member = 0;
    ksync_spinlock_lock(&g_member_alias_lock);
    if (cfg->members_ready) {
        list_destroy(&cfg->members);
        cfg->members_ready = 0;
    }
    ksync_spinlock_unlock(&g_member_alias_lock);
    cfg->charged_bytes = 0;
    cfg->configured = 1;
}

uint32_t warp_heap_bind_pid(uint32_t pid) {
    uint32_t prev = cpu_local()->wasm3_heap_bound_pid;
    cpu_local()->wasm3_heap_bound_pid = pid;
    return prev;
}

void warp_heap_restore_pid(uint32_t previous_pid) {
    cpu_local()->wasm3_heap_bound_pid = previous_pid;
}

uint32_t warp_runtime_enter(uint32_t pid) {
    /* Several CPUs can be inside WARP at once: this pair only rebinds the
     * per-CPU heap PID and takes no lock, and a lock around the whole span
     * would bracket blocking IPC waits and deadlock.  Each piece of state
     * shared across modules therefore carries its own synchronisation instead:
     * the allocation tracking table and ring-3 publication state
     * (mem_utils_kernel.cpp), the small-block pool and per-pid config (this
     * file), std::mutex and the static-initialisation guards (compat/mutex,
     * cxa_guard.h), and the exception checkpoint, which belongs to the thread
     * (warp_exception.h).  One WasmModule is driven by one thread at a time,
     * under its driver's lock (warp_driver.cpp).
     *
     * FIXME(smp-warp): libs/warp has not been audited for mutable state
     * shared between modules beyond its file-scope statics (the allocator
     * hooks, set once under g_pid_config_lock, and the signal-handler state
     * the kernel build does not link).  Such state in the compiler or the
     * runtime would be corrupted by two modules compiling or running on
     * different CPUs at the same time. */
    return warp_heap_bind_pid(pid);
}

void warp_runtime_leave(uint32_t previous_pid) {
    warp_heap_restore_pid(previous_pid);
}

void warp_heap_release(uint32_t pid) {
    if (pid == 0)
        return;
    /* Reap-path free of the dedicated-VA linmem slot (idempotent; a no-op if the
     * sync teardown already freed it).  Must run BEFORE the cfg is removed — it
     * reads va_base/committed_pages from the cfg to walk-unmap + pfa_free. */
    warp_linmem_slot_free_pid(pid);
    ksync_spinlock_lock(&g_member_alias_lock);
    ksync_spinlock_lock(&g_pid_config_lock);
    WarpPidConfig* cfg = g_pid_config_map.bucket_count != 0
                             ? static_cast<WarpPidConfig*>(hashmap_get(&g_pid_config_map, pid))
                             : nullptr;
    if (cfg && cfg->members_ready) {
        list_destroy(&cfg->members);
        cfg->members_ready = 0;
    }
    (void)hashmap_remove(&g_pid_config_map, pid);
    ksync_spinlock_unlock(&g_pid_config_lock);
    ksync_spinlock_unlock(&g_member_alias_lock);
}

/* process.h: the WARP answer is the pages committed into the pid's linear-memory
 * slot, and every allocator block charged to the pid -- compiled code, module and
 * instance state, compiler scratch, and the linear memory itself while it is
 * still a contiguous block (before its first grow moves it into the slot, or for
 * good when the module runs without one). */
void wasm_runtime_mem_usage(uint32_t pid, uint64_t* out_linmem_bytes, uint64_t* out_runtime_bytes) {
    uint64_t linmem = 0;
    uint64_t runtime = 0;
    /* Under the lock: `ps` asks about any pid, and that pid's reap frees its
     * config node (warp_heap_release) on whichever CPU reaps it. */
    ksync_spinlock_lock(&g_pid_config_lock);
    WarpPidConfig* cfg = (pid != 0 && g_pid_config_map.bucket_count != 0)
                             ? static_cast<WarpPidConfig*>(hashmap_get(&g_pid_config_map, pid))
                             : nullptr;
    if (cfg && cfg->configured) {
        if (cfg->linmem_slot != LINMEM_SLOT_NONE) {
            linmem = cfg->linmem_committed_pages * kPageSize;
        }
        runtime = cfg->charged_bytes;
    }
    ksync_spinlock_unlock(&g_pid_config_lock);
    *out_linmem_bytes = linmem;
    *out_runtime_bytes = runtime;
}

/* Charge `bytes` of paged runtime memory (warp/mem_utils_kernel.cpp: executable
 * code, aligned and paged allocations) to the pid bound to this CPU.  Returns the
 * pid charged, 0 for none; the caller records it and hands it back to
 * warp_mem_discharge with the same byte count when the memory is freed.  Declared
 * locally by warp/mem_utils_kernel.cpp; there is no shared header. */
uint32_t warp_mem_charge_bound(uint64_t bytes) {
    return warp_charge_pid(cpu_local()->wasm3_heap_bound_pid, bytes);
}

void warp_mem_discharge(uint32_t pid, uint64_t bytes) {
    warp_discharge_pid(pid, bytes);
}

uint64_t warp_linmem_reserved_bytes(uint32_t pid) {
    WarpPidConfig* cfg = pid_config_get(pid);
    if (!cfg || !cfg->configured)
        return 0;
    if (cfg->linmem_slot != LINMEM_SLOT_NONE)
        return cfg->linmem_reserved;
    if (__atomic_load_n(&cfg->linmem_reserve_pending, __ATOMIC_ACQUIRE) != 0)
        return WARP_LINMEM_VA_STRIDE - kLinmemSlotDataOffset;
    return 0;
}

/* One-shot, per pid: arm the linmem block about to be identified at the pid's
 * first page-backed warp_krealloc grow.  Called just before the module's first
 * linmem-allocating probe, after warp_heap_configure; a pid with no heap config
 * is not armed.  Consumed by warp_krealloc's move-to-slot path. */
void warp_linmem_reserve_hint(uint32_t pid, uint64_t reserve_bytes) {
    WarpPidConfig* cfg = pid_config_get(pid);
    if (!cfg) {
        return;
    }
    __atomic_store_n(&cfg->linmem_reserve_pending, reserve_bytes, __ATOMIC_RELEASE);
}

/* shim.h. The main block's owner is read from its slot header; the config is
 * looked up under g_pid_config_lock, which the pid's reap holds to remove it. */
void warp_linmem_members_follow(uint64_t main_va, uint64_t pages, int writable) {
    uint32_t slot = 0;
    if (pages == 0 || linmem_slot_of(main_va, &slot) != 0) {
        return;
    }
    const uint64_t base = linmem_slot_va(slot);
    const AllocHeader* hdr = linmem_slot_header(base);
    if (hdr->is_pages != 2) {
        return;
    }
    const uint64_t flags = MEM_REGION_FLAG_READ | (writable ? MEM_REGION_FLAG_WRITE : 0u);
    ksync_spinlock_lock(&g_member_alias_lock);
    WarpPidConfig* cfg = pid_config_get(hdr->owner_pid);
    const uint64_t first = (main_va - base) / kPageSize;
    if (cfg && cfg->members_ready && cfg->linmem_va_base == base && first >= cfg->linmem_page0) {
        list_iter_t it;
        for (void* e = list_first(&cfg->members, &it); e; e = list_next(&it)) {
            const auto* m = static_cast<const WarpMemberSlot*>(e);
            for (uint64_t i = 0; i < pages; ++i) {
                const uint64_t mp = first + i - cfg->linmem_page0 + m->page0;
                if (mp >= m->committed_pages) {
                    continue;
                }
                const uint64_t member_va = m->va_base + mp * kPageSize;
                uint64_t phys = paging_virt_to_phys(main_va + i * kPageSize) & ~(kPageSize - 1ULL);
                if (phys == 0 || paging_map_4k(member_va, phys, flags) != 0) {
                    phys = 0;
                    (void)paging_unmap_range_in_root(
                        paging_get_current_root_table(), member_va, kPageSize);
                }
#ifdef WASMOS_WASM_RUNTIME_WARP
                warp_mem_ring3_slot_page_follow(m->va_base, mp, phys, writable);
#endif
            }
        }
    }
    ksync_spinlock_unlock(&g_member_alias_lock);
}

void warp_linmem_link_set_hint(uint32_t pid, uint32_t basedata_length, int member) {
    WarpPidConfig* cfg = pid_config_get(pid);
    if (!cfg) {
        return;
    }
    cfg->pending_page0 = (kLinmemSlotDataOffset + basedata_length) / kPageSize;
    cfg->pending_member = member ? 1 : 0;
}

/* Describe the dedicated-VA linmem slot that contains `linmem_kernel_ptr`, which must
 * be a KERNEL address inside the WARP_LINMEM_* window (the module's linear-memory base
 * alias), not a user VA and not a guest offset.  On success writes the slot's VA base,
 * the basedata length — the byte distance from the block's data start to
 * `linmem_kernel_ptr` — and the number of pages currently committed, and returns 0.
 * Returns -1 for a null argument, an address outside the window, a slot whose header
 * is not a linmem block, or an address below the block's data
 * start.  Declared locally by warp/mem_utils_kernel.cpp; there is no shared header. */
int warp_linmem_kernel_window_query(const uint8_t* linmem_kernel_ptr, uint64_t* out_slot_va_base,
                                    uint64_t* out_basedata_length, uint64_t* out_committed_pages) {
    if (!linmem_kernel_ptr || !out_slot_va_base || !out_basedata_length || !out_committed_pages) {
        return -1;
    }
    uint64_t linmem_virt = reinterpret_cast<uint64_t>(linmem_kernel_ptr);
    uint32_t slot = 0;
    if (linmem_slot_of(linmem_virt, &slot) != 0) {
        return -1;
    }
    uint64_t slot_va_base = linmem_slot_va(slot);
    AllocHeader* hdr = linmem_slot_header(slot_va_base);
    if (hdr->is_pages != 2 && hdr->is_pages != 4) {
        return -1;
    }
    uint64_t memory_base = slot_va_base + kLinmemSlotDataOffset;
    if (linmem_virt < memory_base) {
        return -1;
    }
    *out_slot_va_base = slot_va_base;
    *out_basedata_length = linmem_virt - memory_base;
    *out_committed_pages = hdr->pages;
    return 0;
}

int warp_heap_probe_growth(size_t size) {
    void* p = warp_kmalloc(size);
    if (!p)
        return -1;
    warp_kfree(p);
    return 0;
}

} // extern "C"
