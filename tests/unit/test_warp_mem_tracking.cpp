/* test_warp_mem_tracking.cpp - the WARP allocation tracking table
 * (src/kernel/warp/mem_utils_kernel.cpp) under concurrent callers.
 *
 * Host threads stand in for CPUs that are inside WARP at the same time, which an
 * SMP build allows: warp_runtime_enter does not serialize them. The physical
 * frame allocator and the page-table writers are stubbed. The frame allocator
 * hands out distinct ranges and records the zone floor it was asked for, and
 * paging_map_4k yields the thread, standing in for the page-table work that
 * separates claiming a tracking slot from filling it on target. Pointers are
 * never dereferenced: the cases allocate, resolve and free, and assert on what
 * the table answers. */

#include <atomic>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <new>
#include <pthread.h>
#include <sched.h>
#include <thread>
#include <vector>

#include "test_shuffle.h"

extern "C" {
#include "memory.h"
#include "paging.h"
#include "physmap.h"
#include "warp_ring3.h"
}

#include "src/utils/MemUtils.hpp"

extern "C" int warp_mem_ring3_map_linmem(uint64_t user_root, uint8_t const* linmem_kernel_ptr);
extern "C" void warp_mem_kmalloc_register(uint64_t phys, uint64_t pages, uint64_t data_offset);
extern "C" void warp_mem_kmalloc_unregister(uint64_t phys);
extern "C" void warp_mem_ring3_release_root(uint64_t user_root);
extern "C" void warp_mem_ring3_linmem_slot_forget(uint64_t slot_va_base);

namespace {

constexpr int kThreads = 4;
constexpr int kIterations = 20000;
constexpr uint64_t kPage = 4096u;

/* Frames come from a bump pointer above both zone floors that wraps inside a
 * 1 GiB window, so no two allocations alive at once share a range. */
constexpr uint64_t kPhysBase = 1ULL << 28;
constexpr uint64_t kPhysWindow = 1ULL << 30;
std::atomic<uint64_t> g_next_phys{0};
thread_local uint64_t t_last_floor = 0;
std::atomic<int> g_untracked_logs{0};
std::atomic<int> g_frees{0};

/* Called from paging_map_4k_in_root when set: the hook a case uses to act at
 * the moment a publication is writing user page tables. */
void (*volatile g_map_in_root_hook)(uint64_t root) = nullptr;

/* User page-table writes, counted for the cases that assert how much of a
 * publication was redone. */
std::atomic<int> g_maps_in_root{0};
std::atomic<int> g_unmaps_in_root{0};

/* The tracking table's and the publication states' container allocator: malloc,
 * unless a case makes it fail. */
std::atomic<bool> g_container_alloc_fails{false};
std::atomic<int> g_untracked_registers{0};

} // namespace

extern "C" void* container_alloc(size_t size) {
    return g_container_alloc_fails.load() ? nullptr : std::malloc(size);
}

extern "C" void container_free(void* ptr) {
    std::free(ptr);
}

/* A second, non-wrapping range above the window, for a case that frees by address
 * and must not meet an entry an earlier case left at a wrapped-around address (the
 * kernel's allocator never hands out a range that is still tracked). */
constexpr uint64_t kFreshBase = kPhysBase + kPhysWindow;
std::atomic<bool> g_fresh_range{false};
std::atomic<uint64_t> g_next_fresh{0};

extern "C" uint64_t pfa_alloc_pages_above(uint64_t pages, uint64_t min_addr) {
    t_last_floor = min_addr;
    if (g_fresh_range.load()) {
        return kFreshBase + g_next_fresh.fetch_add(pages * kPage);
    }
    return kPhysBase + (g_next_phys.fetch_add(pages * kPage) % kPhysWindow);
}

extern "C" void pfa_free_pages(uint64_t, uint64_t) {
    g_frees.fetch_add(1);
}

extern "C" int paging_map_4k(uint64_t, uint64_t, uint64_t) {
    sched_yield();
    return 0;
}

extern "C" int paging_map_4k_in_root(uint64_t root, uint64_t, uint64_t, uint64_t) {
    g_maps_in_root.fetch_add(1);
    if (g_map_in_root_hook) {
        g_map_in_root_hook(root);
    }
    return 0;
}

extern "C" int paging_unmap_4k_in_root(uint64_t, uint64_t) {
    g_unmaps_in_root.fetch_add(1);
    return 0;
}

/* Every page of a dedicated linear-memory slot reads as committed. */
extern "C" uint64_t paging_virt_to_phys(uint64_t virt) {
    return kPhysBase + (virt & 0x3FFFF000ULL);
}

/* ... and read/write. */
extern "C" uint64_t paging_virt_to_phys_access(uint64_t virt, uint32_t* out_access) {
    *out_access = MEM_REGION_FLAG_READ | MEM_REGION_FLAG_WRITE;
    return paging_virt_to_phys(virt);
}

extern "C" void paging_sync_instruction_cache(const void*, uint64_t) {}

/* The host has no kernel image: only a physmap address translates. */
extern "C" uint64_t kernel_virt_to_phys(uint64_t virt) {
    return kernel_virt_to_phys_in(virt, 1u, 0u);
}

extern "C" void klog_write(const char* s) {
    if (s && std::strstr(s, "no tracked allocation")) {
        g_untracked_logs.fetch_add(1);
    }
    if (s && std::strstr(s, "kmalloc not tracked")) {
        g_untracked_registers.fetch_add(1);
    }
}

/* The per-pid books of warp/shim.cpp: a thread stands in for a CPU bound to
 * pid t_bound_pid (0 = none), and each pid's charged bytes are a counter. */
constexpr uint32_t kPids = kThreads + 1;
thread_local uint32_t t_bound_pid = 0;
std::atomic<int64_t> g_charged[kPids];

extern "C" uint32_t warp_mem_charge_bound(uint64_t bytes) {
    if (t_bound_pid == 0) {
        return 0;
    }
    g_charged[t_bound_pid].fetch_add((int64_t)bytes);
    return t_bound_pid;
}

extern "C" void warp_mem_discharge(uint32_t pid, uint64_t bytes) {
    if (pid != 0) {
        g_charged[pid].fetch_sub((int64_t)bytes);
    }
}

/* A pointer into the dedicated-slot window resolves to its slot, with a 0x20-byte
 * header and four committed pages, as warp/shim.cpp reports a moved block. */
extern "C" int warp_linmem_kernel_window_query(const uint8_t* p, uint64_t* slot_va_base,
                                               uint64_t* basedata_length,
                                               uint64_t* committed_pages) {
    const uint64_t v = reinterpret_cast<uint64_t>(p);
    if (v < WARP_LINMEM_VA_BASE) {
        return -1;
    }
    const uint64_t base =
        WARP_LINMEM_VA_BASE +
        ((v - WARP_LINMEM_VA_BASE) / WARP_LINMEM_VA_STRIDE) * WARP_LINMEM_VA_STRIDE;
    *slot_va_base = base;
    *basedata_length = v - base - 0x20;
    *committed_pages = 4;
    return 0;
}

static void run_threads(void (*body)(int, std::atomic<int>*), std::atomic<int>* failures) {
    std::vector<std::thread> threads;
    for (int t = 0; t < kThreads; ++t) {
        threads.emplace_back(body, t, failures);
    }
    for (auto& th : threads) {
        th.join();
    }
}

static void linmem_publisher(int index, std::atomic<int>* failures) {
    const uint64_t root = 0x1000u * (uint64_t)(index + 1);
    for (int i = 0; i < kIterations; ++i) {
        auto* base = static_cast<uint8_t*>(vb::MemUtils::allocVirtualMemory(2 * kPage));
        if (!base) {
            failures->fetch_add(1);
            continue;
        }
        if (warp_mem_ring3_map_linmem(root, base + 16) != 0) {
            failures->fetch_add(1);
        }
        vb::MemUtils::freeVirtualMemory(base, 2 * kPage);
    }
}

/* Regression: 2026-11-27-warp-mmap-table-race -- the tracking table was claimed
 * by a scan for the first empty slot and filled afterwards, with no lock, so two
 * CPUs allocating at once could claim the same slot and the second fill erased
 * the first. The lost allocation then had no entry: publishing its linear memory
 * to ring 3 failed with "r3 linmem: no tracked allocation for the base" and the
 * module never started, which is the intermittent WARP SMP CI failure. */
static void test_concurrent_allocations_stay_resolvable(void) {
    std::atomic<int> failures{0};
    g_untracked_logs.store(0);
    run_threads(linmem_publisher, &failures);
    if (failures.load() != 0) {
        std::fprintf(stderr,
                     "concurrent linmem: %d of %d publications failed (%d untracked)\n",
                     failures.load(),
                     kThreads * kIterations,
                     g_untracked_logs.load());
        std::abort();
    }
}

static void zone_allocator(int index, std::atomic<int>* failures) {
    const bool jit = (index & 1) != 0;
    const uint64_t want = jit ? WARP_JIT_PHYS_MIN : WASMOS_BUFFER_PHYS_LIMIT;
    for (int i = 0; i < kIterations; ++i) {
        uint8_t* p = nullptr;
        if (jit) {
            p = vb::MemUtils::mapRXMemory(kPage, -1);
        } else {
            p = static_cast<uint8_t*>(vb::MemUtils::allocVirtualMemory(kPage));
        }
        if (t_last_floor != want) {
            failures->fetch_add(1);
        }
        vb::MemUtils::freePagedMemory(p, kPage);
    }
}

/* Regression: 2026-11-27-warp-alloc-zone-hint-race -- the zone of the next
 * allocation travelled in one global that each caller set, allocated through and
 * reset. A CPU allocating JIT code while another allocated linear memory could
 * read the other's value, placing JIT pages in the linear-memory zone, where a
 * linear-memory commit's zero-fill can overwrite compiled code, or linear memory
 * in the JIT zone. */
static void test_concurrent_allocations_keep_their_zone(void) {
    std::atomic<int> failures{0};
    run_threads(zone_allocator, &failures);
    if (failures.load() != 0) {
        std::fprintf(stderr,
                     "zone hint: %d of %d allocations used another caller's zone\n",
                     failures.load(),
                     kThreads * kIterations);
        std::abort();
    }
}

/* Review of PR #93 -- an allocation finding no tracking entry did its page-table work
 * before discovering there was none, then failed anyway. A JIT allocation does no
 * page-table work: its physmap alias stays as it is, read/write and not executable.
 * What its failure must still do is give its frames back. The table has no capacity,
 * so the case runs out of the allocator behind it: registrations fill every free
 * entry until one needs a new chunk the allocator refuses, and the JIT allocation
 * after them must fail, throwing, with its frames freed. */
static void test_an_untrackable_allocation_fails_and_frees_its_frames(void) {
    const uint64_t base = 0x7000000ULL;
    g_container_alloc_fails.store(true);
    g_untracked_registers.store(0);
    uint64_t registered = 0;
    while (g_untracked_registers.load() == 0 && registered < 100000u) {
        warp_mem_kmalloc_register(base + registered * kPage, 1, 0);
        ++registered;
    }
    const int frees_before = g_frees.load();
    bool threw = false;
    try {
        (void)vb::MemUtils::mapRXMemory(4 * kPage, 0);
    } catch (const std::bad_alloc&) {
        threw = true;
    }
    const int frees = g_frees.load() - frees_before;
    g_container_alloc_fails.store(false);
    for (uint64_t i = 0; i < registered; ++i) {
        warp_mem_kmalloc_unregister(base + i * kPage);
    }
    if (g_untracked_registers.load() == 0 || !threw || frees != 1) {
        std::fprintf(stderr,
                     "untrackable allocation: refused=%d threw=%d, %d frees of its frames\n",
                     g_untracked_registers.load(),
                     threw,
                     frees);
        std::abort();
    }
}

std::atomic<int> g_free_state{0}; /* 0 idle, 1 requested, 2 done */
uint8_t* volatile g_publish_base = nullptr;
std::atomic<int> g_freed_while_mapping{0};

void free_on_first_map(uint64_t) {
    if (g_free_state.load() != 0) {
        return;
    }
    g_free_state.store(1);
    /* Give the freeing thread every chance to run to completion. */
    for (int i = 0; i < 2000 && g_free_state.load() != 2; ++i) {
        sched_yield();
    }
    if (g_free_state.load() == 2) {
        g_freed_while_mapping.fetch_add(1);
    }
}

void* freeing_thread(void*) {
    while (g_free_state.load() != 1) {
        sched_yield();
    }
    vb::MemUtils::freeVirtualMemory(g_publish_base, 4 * kPage);
    g_free_state.store(2);
    return nullptr;
}

/* Review of PR #93 -- publication copied a legacy block's frames out of the
 * tracking table and released the lock before writing them into the user page
 * tables. A free in that window returned the frames to the allocator while they
 * were being mapped user-writable, handing a later owner's memory to the guest. */
static void test_a_block_is_not_freed_while_it_is_published(void) {
    g_free_state.store(0);
    g_freed_while_mapping.store(0);
    g_publish_base = static_cast<uint8_t*>(vb::MemUtils::allocVirtualMemory(4 * kPage));
    pthread_t t;
    pthread_create(&t, nullptr, freeing_thread, nullptr);
    g_map_in_root_hook = free_on_first_map;
    (void)warp_mem_ring3_map_linmem(0xA000, g_publish_base + 16);
    g_map_in_root_hook = nullptr;
    if (g_free_state.load() == 1) {
        /* The free was held off until publication finished; let it complete. */
        g_free_state.store(1);
    }
    pthread_join(t, nullptr);
    if (g_freed_while_mapping.load() != 0) {
        std::fprintf(stderr, "publish: the block was freed while its frames were being mapped\n");
        std::abort();
    }
}

std::atomic<int> g_roots_inside{0};
std::atomic<int> g_saw_other_root{0};

void wait_for_other_root(uint64_t) {
    static thread_local bool done = false;
    if (done) {
        return;
    }
    done = true;
    g_roots_inside.fetch_add(1);
    for (int i = 0; i < 20000 && g_roots_inside.load() < 2; ++i) {
        sched_yield();
    }
    if (g_roots_inside.load() >= 2) {
        g_saw_other_root.fetch_add(1);
    }
}

void* publish_own_root(void* arg) {
    const uint64_t slot = reinterpret_cast<uint64_t>(arg);
    const auto* base = reinterpret_cast<const uint8_t*>(WARP_LINMEM_VA_BASE +
                                                        slot * WARP_LINMEM_VA_STRIDE + 0x120);
    (void)warp_mem_ring3_map_linmem(0x10000 * slot, base);
    return nullptr;
}

/* Review of PR #93 -- one lock serialised the publication of every root, held
 * across the whole unmap and map walk, so a large republish of one module's
 * slot-backed linear memory stalled every other module's publication on every
 * CPU. Slot-backed publications for different roots must be able to run at the
 * same time. */
static void test_different_roots_publish_concurrently(void) {
    g_roots_inside.store(0);
    g_saw_other_root.store(0);
    g_map_in_root_hook = wait_for_other_root;
    pthread_t a;
    pthread_t b;
    pthread_create(&a, nullptr, publish_own_root, reinterpret_cast<void*>(1));
    pthread_create(&b, nullptr, publish_own_root, reinterpret_cast<void*>(2));
    pthread_join(a, nullptr);
    pthread_join(b, nullptr);
    g_map_in_root_hook = nullptr;
    if (g_saw_other_root.load() != 2) {
        std::fprintf(stderr,
                     "publish: roots were serialised (%d of 2 saw the other)\n",
                     g_saw_other_root.load());
        std::abort();
    }
}

/* A slot-backed linear memory in dedicated window `window`: four committed pages
 * (warp_linmem_kernel_window_query above). */
static const uint8_t* slot_linmem(uint64_t window) {
    return reinterpret_cast<const uint8_t*>(WARP_LINMEM_VA_BASE + window * WARP_LINMEM_VA_STRIDE +
                                            0x120);
}

/* A linear memory still in the legacy contiguous layout: block `index` of four
 * tracked allocations of two pages each, allocated on first use and kept for the
 * process.  Its publication state is keyed by root. */
static const uint8_t* legacy_linmem(uint64_t index) {
    static uint8_t* blocks[4];
    if (!blocks[index]) {
        blocks[index] = static_cast<uint8_t*>(vb::MemUtils::allocVirtualMemory(2 * kPage));
    }
    return blocks[index] + 16;
}

/* More roots than the publication-state table had slots, each published once and
 * then released as its driver is torn down. */
static void churn_released_roots(void) {
    for (uint64_t k = 0; k < 40u; ++k) {
        const uint64_t root = 0x100000u + k * 0x1000u;
        (void)warp_mem_ring3_map_linmem(root, legacy_linmem(0));
        warp_mem_ring3_release_root(root);
    }
}

/* Regression: 2026-11-30-ring3-linmem-state-never-released -- the per-root
 * publication state kept its slot after the root's process was reaped. After 32
 * WARP roots every later root shared the slot-0 fallback and overwrote the
 * previous one's state, so each dispatch of a live process republished its whole
 * linear memory -- unmap and map of every committed page, a cross-CPU TLB
 * shootdown per page -- whenever another overflow root had published since. */
static void test_released_roots_leave_live_roots_their_state(void) {
    churn_released_roots();
    const uint64_t a = 0x200000u;
    const uint64_t b = 0x201000u;
    (void)warp_mem_ring3_map_linmem(a, legacy_linmem(0));
    (void)warp_mem_ring3_map_linmem(b, legacy_linmem(1));
    g_maps_in_root.store(0);
    g_unmaps_in_root.store(0);
    (void)warp_mem_ring3_map_linmem(a, legacy_linmem(0));
    if (g_maps_in_root.load() != 0 || g_unmaps_in_root.load() != 0) {
        std::fprintf(stderr,
                     "publish: an unchanged republish redid %d maps and %d unmaps "
                     "after released roots\n",
                     g_maps_in_root.load(),
                     g_unmaps_in_root.load());
        std::abort();
    }
    warp_mem_ring3_release_root(a);
    warp_mem_ring3_release_root(b);
}

/* Regression: 2026-11-30-ring3-linmem-state-never-released -- a root value is a
 * root frame's address, and a reaped process's frame is reused by a later
 * spawn. The later root found the dead root's state, and a publication with the
 * same layout was taken for an incremental one with nothing to add: its fresh
 * page tables got no linear memory at all. */
static void test_a_reused_root_value_is_published_in_full(void) {
    const uint64_t root = 0x300000u;
    (void)warp_mem_ring3_map_linmem(root, legacy_linmem(2));
    warp_mem_ring3_release_root(root);
    g_maps_in_root.store(0);
    (void)warp_mem_ring3_map_linmem(root, legacy_linmem(2));
    if (g_maps_in_root.load() != 2) {
        std::fprintf(stderr,
                     "publish: a reused root value mapped %d of 2 block pages\n",
                     g_maps_in_root.load());
        std::abort();
    }
    warp_mem_ring3_release_root(root);
}

/* A dedicated slot has one owner at a time, and the next owner's root may be a
 * recycled frame of the old one's.  Once the slot is released its next publication
 * must map every committed page, not pass for an up-to-date one. */
static void test_a_released_slot_is_published_in_full(void) {
    const uint64_t root = 0x380000u;
    (void)warp_mem_ring3_map_linmem(root, slot_linmem(5));
    warp_mem_ring3_linmem_slot_forget(WARP_LINMEM_VA_BASE + 5u * WARP_LINMEM_VA_STRIDE);
    g_maps_in_root.store(0);
    (void)warp_mem_ring3_map_linmem(root, slot_linmem(5));
    if (g_maps_in_root.load() != 4) {
        std::fprintf(stderr,
                     "publish: a released slot republished %d of 4 committed pages\n",
                     g_maps_in_root.load());
        std::abort();
    }
    warp_mem_ring3_linmem_slot_forget(WARP_LINMEM_VA_BASE + 5u * WARP_LINMEM_VA_STRIDE);
}

/* Regression: 2026-11-30-ring3-linmem-state-slots-short -- the publication-state
 * table had 32 slots and every root past them shared slot 0, the state of a live
 * root. A full boot with the test battery's supervisor units runs more WARP
 * processes than that at once, so the shared slot's state named whichever root
 * published last, and each dispatch of another root republished its whole linear
 * memory: an unmap and a map of every committed page, one cross-CPU TLB shootdown
 * per page. Dispatches took seconds and the x86 WARP SMP boot-and-init battery
 * timed out on CLI echoes. The number of live roots has no ceiling, so the case
 * holds far more of them than any fixed table sized to today's boot would. */
static void test_every_live_root_keeps_its_own_state(void) {
    constexpr uint64_t kLiveRoots = 200u;
    const uint64_t first = 0x400000u;
    for (uint64_t k = 0; k < kLiveRoots; ++k) {
        (void)warp_mem_ring3_map_linmem(first + k * 0x1000u, legacy_linmem(k % 4u));
    }
    g_maps_in_root.store(0);
    g_unmaps_in_root.store(0);
    for (uint64_t k = 0; k < kLiveRoots; ++k) {
        (void)warp_mem_ring3_map_linmem(first + k * 0x1000u, legacy_linmem(k % 4u));
    }
    if (g_maps_in_root.load() != 0 || g_unmaps_in_root.load() != 0) {
        std::fprintf(stderr,
                     "publish: unchanged republishes of %d live roots redid %d maps and %d "
                     "unmaps\n",
                     (int)kLiveRoots,
                     g_maps_in_root.load(),
                     g_unmaps_in_root.load());
        std::abort();
    }
    for (uint64_t k = 0; k < kLiveRoots; ++k) {
        warp_mem_ring3_release_root(first + k * 0x1000u);
    }
}

static void charging_allocator(int index, std::atomic<int>* failures) {
    const uint32_t pid = (uint32_t)index + 1u;
    t_bound_pid = pid;
    for (int i = 0; i < kIterations / 8; ++i) {
        const uint64_t pages = 1u + (uint64_t)(i % 3);
        uint8_t* code = vb::MemUtils::mapRXMemory(pages * kPage - 100u, -1);
        void* data = vb::MemUtils::allocVirtualMemory(kPage);
        /* Only this thread charges its pid, so the books are exact mid-life. */
        if (g_charged[pid].load() != (int64_t)((pages + 1u) * kPage)) {
            failures->fetch_add(1);
        }
        t_bound_pid = 0; /* freed while bound to nobody: still the owner's */
        vb::MemUtils::freePagedMemory(code, pages * kPage);
        vb::MemUtils::freeVirtualMemory(data, kPage);
        t_bound_pid = pid;
    }
    t_bound_pid = 0;
}

/* Regression: #508 (review of #510) -- WARP's executable code is copied into
 * memory from alloc_paged_in_zone, which never passed the allocator that charges
 * a pid, so `ps` left a module's code -- often its largest allocation -- off its
 * books. Every paged allocation must be charged to the pid bound when it was made,
 * at whole pages, and its free must discharge that same pid whichever CPU, bound
 * to whatever, frees it; otherwise the totals drift with every alloc/free. */
static void test_paged_memory_is_charged_to_the_bound_pid(void) {
    std::atomic<int> failures{0};
    for (auto& c : g_charged) {
        c.store(0);
    }
    g_fresh_range.store(true);
    run_threads(charging_allocator, &failures);
    g_fresh_range.store(false);
    for (uint32_t pid = 0; pid < kPids; ++pid) {
        if (g_charged[pid].load() != 0) {
            std::fprintf(stderr,
                         "paged charge: pid %u left %lld bytes on its books\n",
                         (unsigned)pid,
                         (long long)g_charged[pid].load());
            std::abort();
        }
    }
    if (failures.load() != 0) {
        std::fprintf(stderr,
                     "paged charge: %d of %d live checks saw the wrong total\n",
                     failures.load(),
                     kThreads * (kIterations / 8));
        std::abort();
    }
}

int main(void) {
    static const wasmos_test_void_case_t cases[] = {
        WASMOS_TEST_CASE(test_concurrent_allocations_stay_resolvable),
        WASMOS_TEST_CASE(test_concurrent_allocations_keep_their_zone),
        WASMOS_TEST_CASE(test_an_untrackable_allocation_fails_and_frees_its_frames),
        WASMOS_TEST_CASE(test_a_block_is_not_freed_while_it_is_published),
        WASMOS_TEST_CASE(test_different_roots_publish_concurrently),
        WASMOS_TEST_CASE(test_released_roots_leave_live_roots_their_state),
        WASMOS_TEST_CASE(test_a_reused_root_value_is_published_in_full),
        WASMOS_TEST_CASE(test_a_released_slot_is_published_in_full),
        WASMOS_TEST_CASE(test_every_live_root_keeps_its_own_state),
        WASMOS_TEST_CASE(test_paged_memory_is_charged_to_the_bound_pid),
    };
    (void)wasmos_test_run_all_void(cases, (int)(sizeof(cases) / sizeof(cases[0])));
    std::printf("test_warp_mem_tracking: ok\n");
    return 0;
}
