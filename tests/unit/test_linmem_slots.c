/* test_linmem_slots.c — the frames linmem_slot_commit (src/kernel/linmem_slots.c)
 * backs a linear-memory slot with.
 *
 * Linear memory, under either backend, lives at or above WASMOS_BUFFER_PHYS_LIMIT
 * and transfer-buffer backing below it (memory.h): WARP's ensureLinearSize
 * zero-fills linear memory through the physmap, and the floor is what
 * keeps that fill off a live transfer buffer.
 *
 * Regression: 2026-11-27-linmem-commit-floor. linmem_slot_commit took its frames
 * from pfa_alloc_pages, which carves the lowest free extent, so on a machine
 * with free RAM under 64 MiB slot-backed linear memory came out of the buffer
 * zone, where a linear-memory zero-fill can land on a transfer buffer another
 * process is reading.
 *
 * The fake allocator below is first-fit like the kernel's: it hands out its
 * lowest free frame, and its free RAM starts under the floor. The fake
 * paging_map_4k records the frame it was offered and refuses the mapping, so
 * commit returns before it zero-fills a higher-half VA the host cannot map; the
 * frame offered is the one the slot would have been backed with.
 */

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "linmem_slots.h"
#include "memory.h"
#include "paging.h"
#include "physmem.h"

static int g_failures;
static int g_checks;

#define CHECK(cond, msg)                                                                           \
    do {                                                                                           \
        g_checks++;                                                                                \
        if (!(cond)) {                                                                             \
            g_failures++;                                                                          \
            printf("  [FAIL] %s (%s:%d)\n", (msg), __FILE__, __LINE__);                            \
        }                                                                                          \
    } while (0)

#define PAGE 4096ull
/* Free RAM of the fake: [RAM_BASE, RAM_END), straddling the floor. */
#define RAM_BASE 0x200000ull
static uint64_t g_ram_end;
/* Next free frame from the bottom, and from the floor up (first-fit within the
 * range a caller allows). */
static uint64_t g_next_low;
static uint64_t g_next_high;

static uint64_t g_offered_phys;
static unsigned g_map_calls;
static unsigned g_frees;
static uint64_t g_freed_phys;

static void reset(uint64_t ram_end) {
    g_ram_end = ram_end;
    g_next_low = RAM_BASE;
    g_next_high = WASMOS_BUFFER_PHYS_LIMIT;
    g_offered_phys = 0;
    g_map_calls = 0;
    g_frees = 0;
    g_freed_phys = 0;
}

static uint64_t take_from(uint64_t* next, uint64_t limit, uint64_t pages) {
    uint64_t base = *next;
    if (base + pages * PAGE > limit) {
        return 0;
    }
    *next = base + pages * PAGE;
    return base;
}

uint64_t pfa_alloc_pages(uint64_t pages) {
    uint64_t phys = take_from(&g_next_low, WASMOS_BUFFER_PHYS_LIMIT, pages);
    return phys ? phys : take_from(&g_next_high, g_ram_end, pages);
}

uint64_t pfa_alloc_pages_below(uint64_t pages, uint64_t max_addr) {
    return take_from(&g_next_low, max_addr, pages);
}

uint64_t pfa_alloc_pages_above(uint64_t pages, uint64_t min_addr) {
    if (min_addr > g_next_high) {
        g_next_high = min_addr;
    }
    return take_from(&g_next_high, g_ram_end, pages);
}

/* Decommit fixture: pages [0, DECOMMIT_PAGES) of the slot resolve to frames
 * DECOMMIT_PHYS + i * PAGE until unmapped. g_invalidated[i] is set once a
 * paging_invalidate_range_all covering page i has returned; a frame freed
 * while its page is not yet invalidated is counted in g_freed_early. */
#define DECOMMIT_PAGES 3u
#define DECOMMIT_PHYS 0x9000000ull
static uint64_t g_decommit_va;
static uint8_t g_mapped[DECOMMIT_PAGES];
static uint8_t g_invalidated[DECOMMIT_PAGES];
static unsigned g_freed_early;

static int decommit_page(uint64_t virt, unsigned* out) {
    if (g_decommit_va == 0u || virt < g_decommit_va ||
        (virt - g_decommit_va) / PAGE >= DECOMMIT_PAGES) {
        return 0;
    }
    *out = (unsigned)((virt - g_decommit_va) / PAGE);
    return 1;
}

/* Reference counts of the frames the fake allocator owns for the alias tests:
 * OWNED_FRAMES frames from OWNED_PHYS. Every other frame is one the allocator
 * never handed out (a firmware frame, to the alias layer). */
#define OWNED_FRAMES 4u
#define OWNED_PHYS 0xC800000ull
static unsigned g_refs[OWNED_FRAMES];

static int owned_index(uint64_t phys, unsigned* out) {
    phys &= ~(PAGE - 1u);
    if (phys < OWNED_PHYS || (phys - OWNED_PHYS) / PAGE >= OWNED_FRAMES) {
        return 0;
    }
    *out = (unsigned)((phys - OWNED_PHYS) / PAGE);
    return 1;
}

int pfa_page_in_use(uint64_t phys) {
    unsigned i = 0;
    return owned_index(phys, &i) && g_refs[i] != 0u;
}

void pfa_pin_pages(uint64_t base, uint64_t pages) {
    unsigned i = 0;
    for (uint64_t p = 0; p < pages; ++p) {
        if (owned_index(base + p * PAGE, &i)) {
            g_refs[i]++;
        }
    }
}

void pfa_free_pages(uint64_t base, uint64_t pages) {
    unsigned owned = 0;
    if (pages != 0u && owned_index(base, &owned) && g_refs[owned] != 0u) {
        g_refs[owned]--;
    }
    g_frees++;
    g_freed_phys = base;
    if (base >= DECOMMIT_PHYS && base < DECOMMIT_PHYS + DECOMMIT_PAGES * PAGE &&
        !g_invalidated[(base - DECOMMIT_PHYS) / PAGE]) {
        g_freed_early++;
    }
}

void paging_invalidate_range_all(uint64_t virt, uint64_t len) {
    for (uint64_t va = virt & ~(PAGE - 1u); va < virt + len; va += PAGE) {
        unsigned i = 0;
        if (decommit_page(va, &i)) {
            g_invalidated[i] = 1;
        }
    }
}

/* Alias fixture: a page table of ALIAS_ENTRIES mappings that paging_map_4k
 * fills while g_alias_mode is set (commit is not used then: it would zero a
 * higher-half VA through the host). */
#define ALIAS_ENTRIES 16u
static int g_alias_mode;
static uint64_t g_alias_va[ALIAS_ENTRIES];
static uint64_t g_alias_phys[ALIAS_ENTRIES];
/* The MEM_REGION_FLAG_READ / _WRITE access each entry grants. */
static uint64_t g_alias_flags[ALIAS_ENTRIES];

static int alias_find(uint64_t virt) {
    for (unsigned i = 0; i < ALIAS_ENTRIES; ++i) {
        if (g_alias_phys[i] != 0 && g_alias_va[i] == (virt & ~(PAGE - 1u))) {
            return (int)i;
        }
    }
    return -1;
}

static int alias_put_access(uint64_t virt, uint64_t phys, uint64_t flags) {
    for (unsigned i = 0; i < ALIAS_ENTRIES; ++i) {
        if (g_alias_phys[i] == 0) {
            g_alias_va[i] = virt & ~(PAGE - 1u);
            g_alias_phys[i] = phys;
            g_alias_flags[i] = flags & (MEM_REGION_FLAG_READ | MEM_REGION_FLAG_WRITE);
            return 0;
        }
    }
    return -1;
}

static int alias_put(uint64_t virt, uint64_t phys) {
    return alias_put_access(virt, phys, MEM_REGION_FLAG_READ | MEM_REGION_FLAG_WRITE);
}

int paging_map_4k(uint64_t virt, uint64_t phys, uint64_t flags) {
    g_map_calls++;
    g_offered_phys = phys;
    if (g_alias_mode) {
        /* Like the real primitive, a present page is remapped in place. */
        int a = alias_find(virt);
        if (a >= 0) {
            g_alias_phys[a] = phys;
            g_alias_flags[a] = flags & (MEM_REGION_FLAG_READ | MEM_REGION_FLAG_WRITE);
            return 0;
        }
        return alias_put_access(virt, phys, flags);
    }
    return -1;
}

int paging_unmap_4k(uint64_t virt) {
    unsigned i = 0;
    if (decommit_page(virt, &i)) {
        g_mapped[i] = 0;
    }
    int a = alias_find(virt);
    if (a >= 0) {
        g_alias_phys[a] = 0;
    }
    return 0;
}

/* The contract of the real primitive: every page is unmapped, then the range is
 * invalidated on every CPU, before it returns. */
uint64_t paging_get_current_root_table(void) {
    return 0x1000u;
}

int paging_unmap_range_in_root(uint64_t root_table, uint64_t virt, uint64_t len) {
    int unmapped = 0;
    (void)root_table;
    for (uint64_t va = virt & ~0xFFFull; va < virt + len; va += 0x1000ull) {
        unmapped += paging_unmap_4k(va) == 0;
    }
    paging_invalidate_range_all(virt, len);
    return unmapped;
}

uint64_t paging_virt_to_phys(uint64_t virt) {
    unsigned i = 0;
    if (decommit_page(virt, &i) && g_mapped[i]) {
        return DECOMMIT_PHYS + i * PAGE;
    }
    int a = alias_find(virt);
    return a >= 0 ? g_alias_phys[a] + (virt & (PAGE - 1u)) : 0;
}

uint64_t paging_virt_to_phys_access(uint64_t virt, uint32_t* out_access) {
    int a = alias_find(virt);
    uint64_t phys = paging_virt_to_phys(virt);
    *out_access = phys == 0 ? 0u
                  : a >= 0  ? (uint32_t)g_alias_flags[a]
                            : MEM_REGION_FLAG_READ | MEM_REGION_FLAG_WRITE;
    return phys;
}

static uint32_t access_of(uint64_t virt) {
    uint32_t access = 0;
    (void)paging_virt_to_phys_access(virt, &access);
    return access;
}

static void alias_reset(void) {
    reset(WASMOS_BUFFER_PHYS_LIMIT + 16 * PAGE);
    memset(g_alias_phys, 0, sizeof(g_alias_phys));
    g_alias_mode = 1;
}

/* The instances of a dylink.0 link set see one linear memory through their own
 * slots, at different page offsets (each slot's basedata pages come first). */
static void test_alias_maps_the_source_frames_at_the_destination(void) {
    alias_reset();
    uint64_t src = linmem_slot_va(2);
    uint64_t dst = linmem_slot_va(3);
    alias_put(src + 2 * PAGE, 0xA000000ull);
    alias_put(src + 3 * PAGE, 0xB000000ull);
    CHECK(linmem_slot_alias(dst, 5, 7, src, 2) == 0, "two source pages are aliased");
    CHECK(paging_virt_to_phys(dst + 5 * PAGE + 8) == 0xA000008ull &&
              paging_virt_to_phys(dst + 6 * PAGE) == 0xB000000ull,
          "destination pages 5 and 6 resolve to source pages 2 and 3");
    unsigned maps = g_map_calls;
    CHECK(linmem_slot_alias(dst, 5, 7, src, 2) == 0 && g_map_calls == maps,
          "aliasing pages already aliased to the same frames maps nothing");
    CHECK(linmem_slot_alias(dst, 6, 8, src, 3) == -1,
          "a source page that is not committed is refused");
    CHECK(linmem_slot_alias(dst, 5, 6, src, 3) == -1,
          "a destination page holding another frame is refused");
    linmem_slot_unmap(dst, 5, 7);
    CHECK(paging_virt_to_phys(dst + 5 * PAGE) == 0 && paging_virt_to_phys(dst + 6 * PAGE) == 0,
          "unmap drops the aliases");
    CHECK(g_frees == 0 && paging_virt_to_phys(src + 2 * PAGE) == 0xA000000ull,
          "unmap frees no frame and leaves the source mapped");
    g_alias_mode = 0;
}

/* A library instance's alias of a link set's linear memory holds a reference of
 * its own on every frame the allocator handed out, so the frame stays allocated
 * while the alias maps it, whoever else frees it: the main slot replacing it
 * under a transfer-buffer window, or a buffer's release. A frame the allocator
 * never handed out (firmware under a phys_map window) is aliased without one,
 * and the alias's unmap never puts it in the free pool. Without the reference,
 * an alias left on a frame the main slot gave up reached it after the allocator
 * handed it out again, and a library's write landed in kernel memory.
 * Regression: #694 */
static void test_an_alias_holds_a_reference_on_an_allocated_frame(void) {
    alias_reset();
    memset(g_refs, 0, sizeof(g_refs));
    uint64_t src = linmem_slot_va(2);
    uint64_t dst = linmem_slot_va(3);
    const uint64_t owned = OWNED_PHYS + PAGE;
    const uint64_t firmware = 0xFE000000ull;
    g_refs[1] = 1u; /* the main slot's own reference */
    alias_put(src + 2 * PAGE, owned);
    alias_put(src + 3 * PAGE, firmware);
    CHECK(linmem_slot_alias(dst, 5, 7, src, 2) == 0, "both pages are aliased");
    CHECK(g_refs[1] == 2u, "the alias takes a reference on the allocated frame");

    pfa_free_pages(owned, 1);
    CHECK(pfa_page_in_use(owned), "the frame stays allocated when the main slot gives it up");

    unsigned frees = g_frees;
    linmem_slot_unmap(dst, 5, 7);
    CHECK(paging_virt_to_phys(dst + 5 * PAGE) == 0 && paging_virt_to_phys(dst + 6 * PAGE) == 0,
          "unmap drops both aliases");
    CHECK(!pfa_page_in_use(owned), "unmap drops the alias's reference");
    CHECK(g_frees == frees + 1u && g_freed_phys == owned,
          "the firmware frame is not freed, only the allocated one");
    g_alias_mode = 0;
}

/* Re-pointing an alias at the frame its source slot holds now moves the alias's
 * reference: the new frame gains one before the page reaches it, and the old
 * frame keeps it until the caller has dropped every other mapping of it (a
 * ring-3 window) and puts it.
 * Regression: #694 */
static void test_repointing_an_alias_moves_its_reference(void) {
    alias_reset();
    memset(g_refs, 0, sizeof(g_refs));
    uint64_t dst = linmem_slot_va(3);
    const uint64_t first = OWNED_PHYS;
    const uint64_t second = OWNED_PHYS + 2 * PAGE;
    g_refs[0] = 1u;
    g_refs[2] = 1u;
    CHECK(linmem_slot_alias_set(dst, 4, first, 1) == 0, "an empty page held no frame");
    CHECK(g_refs[0] == 2u && paging_virt_to_phys(dst + 4 * PAGE) == first,
          "the alias maps the first frame and holds a reference on it");

    uint64_t old = linmem_slot_alias_set(dst, 4, second, 1);
    CHECK(old == first && paging_virt_to_phys(dst + 4 * PAGE) == second,
          "re-pointing returns the frame the page held and maps the new one");
    CHECK(g_refs[2] == 2u && g_refs[0] == 2u,
          "the new frame gains a reference; the old one keeps its until put");
    linmem_slot_alias_put(old);
    CHECK(g_refs[0] == 1u, "put drops the old frame's reference");

    CHECK(linmem_slot_alias_set(dst, 4, second, 1) == 0 && g_refs[2] == 2u,
          "re-pointing at the frame already held changes nothing");
    linmem_slot_alias_put(linmem_slot_alias_set(dst, 4, 0, 1));
    CHECK(paging_virt_to_phys(dst + 4 * PAGE) == 0 && g_refs[2] == 1u,
          "re-pointing at no frame unmaps the page and drops its reference");
    g_alias_mode = 0;
}

/* An alias grants what its source page grants: a page the main module's slot
 * maps read-only, under a read-only transfer-buffer window, is aliased
 * read-only into a library instance's slot, and its neighbours stay writable.
 * Regression: #1054 -- every alias was mapped read/write, so a library
 * instance whose view reached a read-only window after it was placed (the
 * facade's wasmos_nlib_touch over a pointer parameter) stored into a buffer
 * another process lent read-only. */
static void test_an_alias_keeps_a_read_only_page_read_only(void) {
    alias_reset();
    uint64_t src = linmem_slot_va(2);
    uint64_t dst = linmem_slot_va(3);
    const uint32_t rw = MEM_REGION_FLAG_READ | MEM_REGION_FLAG_WRITE;
    alias_put_access(src + 2 * PAGE, 0xA000000ull, rw);
    alias_put_access(src + 3 * PAGE, 0xB000000ull, MEM_REGION_FLAG_READ);
    alias_put_access(src + 4 * PAGE, 0xC000000ull, rw);
    CHECK(linmem_slot_alias(dst, 5, 8, src, 2) == 0, "three source pages are aliased");
    CHECK(access_of(dst + 6 * PAGE) == MEM_REGION_FLAG_READ,
          "the page under the read-only window is aliased read-only");
    CHECK(access_of(dst + 5 * PAGE) == rw && access_of(dst + 7 * PAGE) == rw,
          "the pages on either side stay writable");
    linmem_slot_unmap(dst, 5, 8);
    g_alias_mode = 0;
}

/* An alias already on the right frame still takes the access its source grants
 * now: aliasing again, or re-pointing at the same frame, maps the page anew with
 * that access, and the frame's reference count stays as it was. A same-frame
 * skip that compared only the frame would leave a page writable after its
 * source turned read-only.
 * Regression: #1054 */
static void test_an_alias_on_the_same_frame_takes_the_new_access(void) {
    alias_reset();
    memset(g_refs, 0, sizeof(g_refs));
    uint64_t src = linmem_slot_va(2);
    uint64_t dst = linmem_slot_va(3);
    const uint32_t rw = MEM_REGION_FLAG_READ | MEM_REGION_FLAG_WRITE;
    const uint64_t owned = OWNED_PHYS + 3 * PAGE;
    g_refs[3] = 1u;
    alias_put_access(src + 2 * PAGE, owned, rw);
    CHECK(linmem_slot_alias(dst, 5, 6, src, 2) == 0 && access_of(dst + 5 * PAGE) == rw &&
              g_refs[3] == 2u,
          "a writable source page is aliased writable, with a reference");
    g_alias_flags[alias_find(src + 2 * PAGE)] = MEM_REGION_FLAG_READ;
    CHECK(linmem_slot_alias(dst, 5, 6, src, 2) == 0, "the page is aliased again");
    CHECK(access_of(dst + 5 * PAGE) == MEM_REGION_FLAG_READ,
          "the alias of the same frame turns read-only with its source");
    CHECK(g_refs[3] == 2u, "aliasing the same frame again takes no second reference");

    linmem_slot_alias_put(linmem_slot_alias_set(dst, 5, owned, 1));
    CHECK(access_of(dst + 5 * PAGE) == rw && g_refs[3] == 2u,
          "re-pointing at the same frame writable makes it writable, references unchanged");
    linmem_slot_alias_put(linmem_slot_alias_set(dst, 5, owned, 0));
    CHECK(access_of(dst + 5 * PAGE) == MEM_REGION_FLAG_READ && g_refs[3] == 2u,
          "re-pointing at the same frame read-only makes it read-only, references unchanged");
    unsigned maps = g_map_calls;
    CHECK(linmem_slot_alias_set(dst, 5, owned, 0) == 0 && g_map_calls == maps,
          "re-pointing at the same frame with the same access maps nothing");
    linmem_slot_unmap(dst, 5, 6);
    CHECK(g_refs[3] == 1u, "unmap drops the alias's one reference");
    g_alias_mode = 0;
}

/* The main module's slot of a link set has pages committed through another
 * instance's slot before its own grow reaches them. */
static void test_commit_keeps_a_page_that_is_already_mapped(void) {
    alias_reset();
    uint64_t slot = linmem_slot_va(4);
    alias_put(slot + PAGE, 0xC000000ull);
    CHECK(linmem_slot_commit(slot, 1, 2) == 0, "committing a mapped page succeeds");
    CHECK(g_map_calls == 0 && paging_virt_to_phys(slot + PAGE) == 0xC000000ull,
          "the page keeps its frame: nothing is allocated or mapped");
    g_alias_mode = 0;
}

static void test_commit_backs_linear_memory_above_the_floor(void) {
    reset(WASMOS_BUFFER_PHYS_LIMIT + 16 * PAGE);
    int rc = linmem_slot_commit(linmem_slot_va(0), 0, 1);
    CHECK(rc == -1, "the refused mapping is reported");
    CHECK(g_map_calls == 1, "one frame is offered for the page");
    CHECK(g_offered_phys >= WASMOS_BUFFER_PHYS_LIMIT,
          "the frame offered lies at or above WASMOS_BUFFER_PHYS_LIMIT");
    CHECK(g_frees == 1 && g_freed_phys == g_offered_phys,
          "the frame of the refused mapping is returned");
}

static void test_commit_fails_when_no_frame_lies_above_the_floor(void) {
    /* Free RAM ends at the floor: every free frame is in the buffer zone. */
    reset(WASMOS_BUFFER_PHYS_LIMIT);
    int rc = linmem_slot_commit(linmem_slot_va(0), 0, 1);
    CHECK(rc == -1, "a commit with no frame above the floor fails");
    CHECK(g_map_calls == 0, "no buffer-zone frame is mapped as linear memory");
}

/* Regression: 2026-11-29-linmem-decommit-frees-cached-frames -- decommit freed
 * each frame as soon as it had unmapped the page, with the translation removed
 * from the calling CPU's TLB only. Another CPU that had touched the slot kept
 * resolving the page to the freed frame, so once the allocator handed that
 * frame to someone else, a host call on that CPU read or wrote the new owner's
 * memory. */
static void test_decommit_frees_a_frame_only_after_every_cpu_dropped_it(void) {
    reset(WASMOS_BUFFER_PHYS_LIMIT + 16 * PAGE);
    g_decommit_va = linmem_slot_va(1);
    memset(g_mapped, 1, sizeof(g_mapped));
    memset(g_invalidated, 0, sizeof(g_invalidated));
    g_freed_early = 0;
    linmem_slot_decommit(g_decommit_va, DECOMMIT_PAGES);
    CHECK(g_frees == DECOMMIT_PAGES, "every committed frame is freed");
    CHECK(g_freed_early == 0, "no frame is freed before its page is invalidated on every CPU");
    g_decommit_va = 0;
}

/* The pool's state grows through container_alloc; a case can make it fail. */
static int g_container_fail;
static unsigned g_container_allocs;

void* container_alloc(size_t size) {
    if (g_container_fail) {
        return 0;
    }
    g_container_allocs++;
    return malloc(size);
}

void container_free(void* ptr) {
    free(ptr);
}

/* Holds slots [0, n) and returns how many were granted, in index order. */
static uint32_t hold_slots(int* held, uint32_t n) {
    uint32_t got = 0;
    for (uint32_t i = 0; i < n; ++i) {
        held[i] = linmem_slot_alloc();
        if (held[i] != (int)i) {
            break;
        }
        got++;
    }
    return got;
}

static void release_slots(const int* held, uint32_t n) {
    for (uint32_t i = 0; i < n; ++i) {
        if (held[i] >= 0) {
            linmem_slot_release((uint32_t)held[i]);
        }
    }
}

/* Regression: #182 -- the pool was a 64-bit bitmap over a window of 48 slots,
 * so the 49th concurrent WASM process was refused however much memory was
 * free: a boot with a graphical session and a battery of open windows ran out
 * (test_explorer on aarch64). The pool now grows with the slots held. */
static void test_the_pool_grows_past_the_old_ceilings(void) {
    enum { N = 200 };
    static int held[N];
    uint32_t used = 0;
    uint32_t limit = 0;
    uint32_t total = 0;
    CHECK(hold_slots(held, N) == N, "200 slots are held at once, in index order");
    linmem_slot_stats(&used, &limit, &total);
    CHECK(used == N, "the pool counts every slot it holds");
    CHECK(total == linmem_slot_count() && total >= 60000u,
          "the window, not a table, bounds the slot indices");
    CHECK(limit == total, "with no boot option the limit is the whole window");
    CHECK(linmem_slot_va(N - 1) == WARP_LINMEM_VA_BASE + (uint64_t)(N - 1) * WARP_LINMEM_VA_STRIDE,
          "a slot's VA is its index in the window");
    release_slots(held, N);
    linmem_slot_stats(&used, 0, 0);
    CHECK(used == 0, "released slots are counted free again");
}

static void test_the_lowest_free_slot_is_reused_first(void) {
    enum { N = 130 };
    static int held[N];
    CHECK(hold_slots(held, N) == N, "130 slots are held");
    linmem_slot_release(70);
    linmem_slot_release(3);
    CHECK(linmem_slot_alloc() == 3, "the lowest free slot comes back first");
    CHECK(linmem_slot_alloc() == 70, "then the next lowest, in a later chunk");
    CHECK(linmem_slot_alloc() == N, "then the first never held");
    linmem_slot_release(N);
    release_slots(held, N);
}

static void test_a_high_slot_is_reported_with_its_owner(void) {
    enum { N = 100 };
    static int held[N];
    uint32_t slot = 0;
    uint32_t owner = 0;
    uint64_t off = 0;
    int reserved = 0;
    int present = 1;
    CHECK(hold_slots(held, N) == N, "100 slots are held");
    linmem_slot_set_owner(99, 4242);
    uint64_t va = linmem_slot_va(99) + 0x5123;
    CHECK(linmem_slot_contains(va) == 1, "a high slot's VA is inside the window");
    CHECK(linmem_slot_fault_info(va, &slot, &owner, &off, &reserved, &present) == 0,
          "a fault in a high slot is decoded");
    CHECK(slot == 99 && owner == 4242 && off == 0x5123 && reserved == 1 && present == 0,
          "slot, owner, offset and reservation are those of slot 99");
    linmem_slot_release(99);
    CHECK(linmem_slot_fault_info(va, 0, &owner, 0, &reserved, 0) == 0 && owner == 0 &&
              reserved == 0,
          "a released slot reports no owner and no reservation");
    uint32_t never = linmem_slot_count() - 1u;
    CHECK(linmem_slot_fault_info(linmem_slot_va(never), &slot, &owner, 0, &reserved, 0) == 0 &&
              slot == never && owner == 0 && reserved == 0,
          "a slot whose state was never made reads as free");
    CHECK(linmem_slot_contains(WARP_LINMEM_VA_BASE + WARP_LINMEM_VA_BYTES) == 0,
          "the window ends where its top-level entries do");
    held[99] = -1;
    release_slots(held, N);
}

static void test_the_pool_refuses_only_when_it_cannot_grow_or_is_limited(void) {
    /* Chunks are never freed, so earlier cases left some made: with allocation
     * failing, the pool hands out every slot of the made chunks and refuses
     * exactly where the next chunk would begin. */
    enum { N = 1024 };
    static int held[N];
    uint32_t n = 0;
    g_container_fail = 1;
    while (n < N && (held[n] = linmem_slot_alloc()) >= 0) {
        n++;
    }
    CHECK(n > 0 && n < N, "slots of the chunks already made are handed out");
    CHECK(n % 64u == 0, "the refusal comes where a chunk would have to be allocated");
    g_container_fail = 0;
    int next = linmem_slot_alloc();
    CHECK(next == (int)n, "the same request succeeds once memory is there");
    if (next >= 0) {
        linmem_slot_release((uint32_t)next);
    }
    CHECK(linmem_slot_set_limit(n) == n, "the boot option lowers the limit");
    CHECK(linmem_slot_alloc() == -1, "no slot is handed out at or above the limit");
    linmem_slot_set_limit(linmem_slot_count());
    release_slots(held, n);
}

int main(void) {
    test_the_pool_grows_past_the_old_ceilings();
    test_the_lowest_free_slot_is_reused_first();
    test_a_high_slot_is_reported_with_its_owner();
    test_the_pool_refuses_only_when_it_cannot_grow_or_is_limited();
    test_commit_backs_linear_memory_above_the_floor();
    test_commit_fails_when_no_frame_lies_above_the_floor();
    test_decommit_frees_a_frame_only_after_every_cpu_dropped_it();
    test_alias_maps_the_source_frames_at_the_destination();
    test_an_alias_holds_a_reference_on_an_allocated_frame();
    test_an_alias_keeps_a_read_only_page_read_only();
    test_an_alias_on_the_same_frame_takes_the_new_access();
    test_repointing_an_alias_moves_its_reference();
    test_commit_keeps_a_page_that_is_already_mapped();
    printf("test_linmem_slots: %d checks, %d failures\n", g_checks, g_failures);
    return g_failures ? 1 : 0;
}
