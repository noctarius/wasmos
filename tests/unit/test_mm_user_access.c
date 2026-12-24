/* test_mm_user_access.c — kernel access to user memory through the physmap
 * (mm_user_access, mm_user_read, mm_user_write; src/kernel/memory.c, contract
 * in src/kernel/include/memory.h).
 *
 * The accessor turns (context, user range, access) into kernel pointers, one
 * per page, without running on the context's root. The cases pin its contract:
 *   - a permitted range is reached, and the bytes land in the frames the
 *     context's page tables name;
 *   - a refused range (the kernel's context, an unknown context, a kernel
 *     address, another context's range, a region without the flags, a range
 *     past its region, a wrap, a zero or NULL argument) reaches no callback;
 *   - a permitted page with no translation yet is demand-mapped;
 *   - a range crossing pages arrives as one piece per page, each in its own
 *     frame;
 *   - a page a sibling thread unmaps and frees during the access stays
 *     allocated, unpoisoned, until the access is over, and is freed then;
 *   - a page mapped read-only inside a writable region is not written;
 *   - device memory is refused, not dereferenced;
 *   - no root switch is ever made;
 *   - a region placed in a window (mm_user_region_place) is reached like any
 *     other, and is gone, unmapped and its owned frames freed, once removed
 *     (mm_user_region_remove).
 *   - an anonymous region (mm_user_region_reserve) takes a frame per touched
 *     page and nothing else, and its removal and teardown find the touched
 *     pages by a page-table walk whose cost follows the tables present, not
 *     the size of the reservation.
 *
 * memory.c, physmem.c and user_mutex.c are linked in whole. The frame allocator
 * is the real one, poisoning included (WASMOS_PHYSMEM_TEST_SEAMS), over a fake
 * memory map backed by host memory; memory.c reaches frames through the same
 * host memory (WASMOS_MM_TEST_SEAMS) where the kernel uses the physmap. Paging
 * is a model: a table of (root, page) -> (frame, flags) under one lock, with
 * paging_pin_user_page_in_root resolving and pinning under that lock as the
 * architecture implementations do under theirs. The table walks of the
 * architectures are exercised by the QEMU boots; the decision each takes from
 * a leaf entry, and the walk that collects the present 4 KiB leaves of a range
 * (arch/<arch>/paging_leaf.h), are exercised here on real entry encodings.
 */

#include <pthread.h>
#include <stdatomic.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

#include "arch/aarch64/paging_leaf.h"
#include "arch/x86_64/paging_leaf.h"
#include "boot.h"
#include "cpu_local.h"
#include "frame_violation.h"
#include "container_alloc.h"
#include "klog.h"
#include "kmem.h"
#include "memory.h"
#include "paging.h"
#include "physmem.h"
#include "user_mutex.h"
#include "wasmos_status.h"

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
#define RW_USER (MEM_REGION_FLAG_READ | MEM_REGION_FLAG_WRITE | MEM_REGION_FLAG_USER)

_Thread_local cpu_local_t* g_host_cpu_local;
cpu_local_t g_cpus[WASMOS_MAX_CPUS];

/* --- The fake machine: RAM, and what stands in for the physmap. ------------ */

/* One conventional-memory extent inside the allocator's static refcount window
 * (as tests/unit/test_physmem.c). */
#define MAP_BASE 0x100000ull
#define MAP_PAGES 4096ull
#define WINDOW_BYTES (64ull * 1024 * 1024)
/* A physical address the allocator does not track: device memory. */
#define DEVICE_PHYS 0x30000000ull

uint8_t __kernel_start;
uint8_t __kernel_end;

static uint8_t* g_ram;
static atomic_int g_touched_outside_ram;

static void* ram_ptr(uint64_t phys) {
    if (phys >= WINDOW_BYTES) {
        /* The kernel would fault here; the test reports it instead. */
        atomic_store(&g_touched_outside_ram, 1);
        static uint8_t sink[PAGE];
        return sink;
    }
    return g_ram + phys;
}

void* physmem_test_phys_ptr(uint64_t phys) {
    return ram_ptr(phys);
}

void* mm_test_phys_ptr(uint64_t phys) {
    return ram_ptr(phys);
}

/* frame_violation.h stand-ins: g_culprit is the pid the CPU serves (0 for the
 * kernel, whose violations panic and abort the test); kill requests are
 * counted. */
static uint32_t g_culprit;
static uint32_t g_kill_requests;

uint32_t process_frame_violation_culprit(void) {
    return g_culprit;
}

void process_frame_violation_kill(uint32_t pid) {
    (void)pid;
    g_kill_requests++;
}

void klog_write(const char* s) {
    (void)s;
}

void klog_printf(const char* fmt, ...) {
    (void)fmt;
}

/* --- The paging model. ------------------------------------------------------ */

typedef struct {
    uint64_t root;
    uint64_t page;
    uint64_t frame;
    uint64_t flags;
    int present;
} model_pte_t;

#define MODEL_PTES 512
static model_pte_t g_ptes[MODEL_PTES];
static pthread_mutex_t g_paging_lock = PTHREAD_MUTEX_INITIALIZER;
static atomic_int g_map_count;
static atomic_int g_root_switches;

/* The entry for (root, page), or a free one when `make` is set; the caller
 * holds g_paging_lock. */
static model_pte_t* model_pte(uint64_t root, uint64_t page, int make) {
    model_pte_t* spare = 0;
    for (int i = 0; i < MODEL_PTES; ++i) {
        if (g_ptes[i].present && g_ptes[i].root == root && g_ptes[i].page == page) {
            return &g_ptes[i];
        }
        if (!g_ptes[i].present && !spare) {
            spare = &g_ptes[i];
        }
    }
    return make ? spare : 0;
}

static int virt_is_user_slot(uint64_t virt) {
    return ((virt >> 39) & 0x1FFull) == 1 && (virt >> 48) == 0;
}

int paging_init(const boot_info_t* boot_info) {
    (void)boot_info;
    return 0;
}

uint64_t paging_get_root_table(void) {
    return 0x1000;
}

uint64_t paging_get_current_root_table(void) {
    return 0x1000;
}

uint64_t paging_get_higher_half_base(void) {
    return 0xFFFFFFFF80000000ull;
}

int paging_switch_root(uint64_t root_table) {
    (void)root_table;
    atomic_fetch_add(&g_root_switches, 1);
    return -1;
}

int paging_create_address_space(uint64_t* out_root_table) {
    *out_root_table = pfa_alloc_pages(1);
    return *out_root_table ? 0 : -1;
}

void paging_destroy_address_space(uint64_t root_table) {
    pthread_mutex_lock(&g_paging_lock);
    for (int i = 0; i < MODEL_PTES; ++i) {
        if (g_ptes[i].present && g_ptes[i].root == root_table) {
            g_ptes[i].present = 0;
        }
    }
    pthread_mutex_unlock(&g_paging_lock);
    pfa_free_pages(root_table, 1);
}

int paging_verify_user_root(uint64_t root_table, int log_failures) {
    (void)root_table;
    (void)log_failures;
    return 0;
}

void paging_dump_user_root_kernel_mappings(uint64_t root_table) {
    (void)root_table;
}

int paging_map_4k_in_root(uint64_t root_table, uint64_t virt, uint64_t phys, uint64_t flags) {
    if (virt_is_user_slot(virt) != ((flags & MEM_REGION_FLAG_USER) != 0)) {
        return -1;
    }
    pthread_mutex_lock(&g_paging_lock);
    model_pte_t* pte = model_pte(root_table, virt & ~(PAGE - 1), 1);
    int rc = -1;
    if (pte) {
        pte->root = root_table;
        pte->page = virt & ~(PAGE - 1);
        pte->frame = phys & ~(PAGE - 1);
        pte->flags = flags;
        pte->present = 1;
        atomic_fetch_add(&g_map_count, 1);
        rc = 0;
    }
    pthread_mutex_unlock(&g_paging_lock);
    return rc;
}

int paging_unmap_4k_in_root(uint64_t root_table, uint64_t virt) {
    pthread_mutex_lock(&g_paging_lock);
    model_pte_t* pte = model_pte(root_table, virt & ~(PAGE - 1), 0);
    if (pte) {
        pte->present = 0;
    }
    pthread_mutex_unlock(&g_paging_lock);
    return pte ? 0 : -1;
}

/* What the removal of a region cost, for the cases that bound it: pages a
 * range unmap stepped over, sparse-unmap calls and the pages they named, and
 * translations asked for. */
static _Atomic uint64_t g_range_unmap_steps;
static _Atomic uint64_t g_unmap_pages_calls;
static _Atomic uint64_t g_unmap_pages_named;
static _Atomic uint64_t g_translations;
/* Set when a sparse unmap names a page whose frame is already free: the frame
 * was freed before its page was unmapped. */
static atomic_int g_unmapped_a_freed_frame;

int paging_unmap_range_in_root(uint64_t root_table, uint64_t virt, uint64_t len) {
    int unmapped = 0;
    for (uint64_t page = virt & ~(PAGE - 1); page < virt + len; page += PAGE) {
        atomic_fetch_add(&g_range_unmap_steps, 1);
        if (paging_unmap_4k_in_root(root_table, page) == 0) {
            unmapped++;
        }
    }
    return unmapped;
}

int paging_unmap_pages_in_root(uint64_t root_table, const uint64_t* virts, uint32_t count) {
    int unmapped = 0;
    atomic_fetch_add(&g_unmap_pages_calls, 1);
    atomic_fetch_add(&g_unmap_pages_named, count);
    for (uint32_t i = 0; i < count; ++i) {
        uint64_t frame = paging_virt_to_phys_in_root(root_table, virts[i]) & ~(PAGE - 1);
        if (frame != 0 && !pfa_page_in_use(frame)) {
            atomic_store(&g_unmapped_a_freed_frame, 1);
        }
        if (paging_unmap_4k_in_root(root_table, virts[i]) == 0) {
            unmapped++;
        }
    }
    return unmapped;
}

/* The model's present pages of `root_table` in [*cursor, end), lowest first,
 * as paging_collect_4k_in_root (paging.h) reports them; the table walks of the
 * architectures behind that contract are the cases
 * s_the_x86_64_walk_reads_only_present_tables and its aarch64 twin. */
static _Atomic uint64_t g_collect_calls;
static _Atomic uint64_t g_collected;
/* When non-zero, a call looks at no more than this many bytes of the range,
 * as a walk whose step budget runs out does: it may return 0 with *cursor
 * below `end`.  The calls that did are counted. */
static _Atomic uint64_t g_collect_window;
static _Atomic uint64_t g_collect_empty_early;

uint32_t paging_collect_4k_in_root(uint64_t root_table, uint64_t* cursor, uint64_t end,
                                   uint64_t* virts, uint64_t* frames, uint32_t max) {
    const uint64_t end_of_range = end;
    atomic_fetch_add(&g_collect_calls, 1);
    uint64_t from = *cursor & ~(PAGE - 1);
    const uint64_t window = atomic_load(&g_collect_window);
    if (window != 0 && from < end && end - from > window) {
        end = from + window;
    }
    uint32_t n = 0;
    pthread_mutex_lock(&g_paging_lock);
    while (n < max) {
        model_pte_t* lowest = 0;
        for (int i = 0; i < MODEL_PTES; ++i) {
            model_pte_t* pte = &g_ptes[i];
            if (pte->present && pte->root == root_table && pte->page >= from && pte->page < end &&
                (!lowest || pte->page < lowest->page)) {
                lowest = pte;
            }
        }
        if (!lowest) {
            from = end;
            break;
        }
        virts[n] = lowest->page;
        frames[n] = lowest->frame;
        n++;
        from = lowest->page + PAGE;
    }
    pthread_mutex_unlock(&g_paging_lock);
    *cursor = from;
    atomic_fetch_add(&g_collected, n);
    if (n == 0 && from < end_of_range) {
        atomic_fetch_add(&g_collect_empty_early, 1);
    }
    return n;
}

int paging_map_4k(uint64_t virt, uint64_t phys, uint64_t flags) {
    return paging_map_4k_in_root(paging_get_current_root_table(), virt, phys, flags);
}

int paging_unmap_4k(uint64_t virt) {
    return paging_unmap_4k_in_root(paging_get_current_root_table(), virt);
}

uint64_t paging_virt_to_phys_in_root(uint64_t root_table, uint64_t virt) {
    atomic_fetch_add(&g_translations, 1);
    pthread_mutex_lock(&g_paging_lock);
    model_pte_t* pte = model_pte(root_table, virt & ~(PAGE - 1), 0);
    uint64_t phys = pte ? (pte->frame | (virt & (PAGE - 1))) : 0;
    pthread_mutex_unlock(&g_paging_lock);
    return phys;
}

uint64_t paging_virt_to_phys(uint64_t virt) {
    return paging_virt_to_phys_in_root(paging_get_current_root_table(), virt);
}

/* The walk and the pin are one step under the page-table lock, as in
 * arch/x86_64/paging.c and arch/aarch64/paging.c. */
paging_pin_result_t paging_pin_user_page_in_root(uint64_t root_table, uint64_t virt,
                                                 uint32_t needed_flags, uint64_t* out_frame) {
    if (!root_table || !out_frame || !virt_is_user_slot(virt)) {
        return PAGING_PIN_DENIED;
    }
    paging_pin_result_t result = PAGING_PIN_UNMAPPED;
    pthread_mutex_lock(&g_paging_lock);
    model_pte_t* pte = model_pte(root_table, virt & ~(PAGE - 1), 0);
    if (pte) {
        if (!(pte->flags & MEM_REGION_FLAG_USER) ||
            ((needed_flags & MEM_REGION_FLAG_WRITE) && !(pte->flags & MEM_REGION_FLAG_WRITE))) {
            result = PAGING_PIN_DENIED;
        } else if (!pfa_try_pin_page(pte->frame)) {
            result = PAGING_PIN_NOT_RAM;
        } else {
            *out_frame = pte->frame;
            result = PAGING_PIN_OK;
        }
    }
    pthread_mutex_unlock(&g_paging_lock);
    return result;
}

/* --- Helpers. ---------------------------------------------------------------- */

#define CTX_A 21u
#define CTX_B 22u
/* Bases of regions the cases add, clear of the fixed linear/stack/heap bases. */
#define EXTRA_BASE 0x0000008040000000ull
#define RO_BASE 0x0000008050000000ull
#define KERNEL_ONLY_BASE 0x0000008060000000ull
#define NO_BACKING_BASE 0x0000008070000000ull
#define B_ONLY_BASE 0x0000008090000000ull

static mm_context_t* g_a;
static mm_context_t* g_b;
static mem_region_t g_a_heap; /* 4 pages, READ|WRITE|USER, contiguous backing */

/* A region of `pages` pages at `base` in ctx whose pages are frames the test
 * owns and has mapped (the shape of a transfer-buffer window: a region record
 * without backing, plus explicit mappings). Fills frames[] with them. */
static void add_mapped_region(mm_context_t* ctx, uint64_t base, uint32_t pages, uint32_t flags,
                              uint64_t* frames) {
    CHECK(mm_context_add_region(ctx, base, pages * PAGE, flags, MEM_REGION_HEAP) == 0,
          "a region was added");
    for (uint32_t i = 0; i < pages; ++i) {
        frames[i] = pfa_alloc_pages(1);
        CHECK(frames[i] != 0, "a frame was allocated");
        CHECK(paging_map_4k_in_root(ctx->root_table, base + i * PAGE, frames[i], flags) == 0,
              "the frame was mapped");
    }
}

static int g_calls;

static int32_t count_calls(void* arg, void* piece, uint64_t offset, uint64_t len) {
    (void)arg;
    (void)piece;
    (void)offset;
    (void)len;
    g_calls++;
    return 0;
}

/* An access expected to be refused before any callback. */
static void check_refused(uint32_t context_id, uint64_t addr, uint64_t size, uint32_t flags,
                          const char* what) {
    g_calls = 0;
    int maps = atomic_load(&g_map_count);
    int32_t rc = mm_user_access(context_id, addr, size, flags, count_calls, 0);
    CHECK(rc == WASMOS_ERR_KERNEL_BAD_POINTER, what);
    CHECK(g_calls == 0, "a refused range reaches no callback");
    CHECK(atomic_load(&g_map_count) == maps, "a refused range maps nothing");
}

/* --- Cases. ------------------------------------------------------------------ */

static void s_a_permitted_range_is_read_and_written_in_its_frame(void) {
    const char msg[] = "through the physmap";
    uint64_t addr = g_a_heap.base + 100;
    CHECK(mm_user_write(CTX_A, addr, msg, sizeof(msg)) == 0, "a write to the heap succeeds");
    /* The heap's backing is contiguous: page 0 is phys_base. */
    CHECK(memcmp(g_ram + g_a_heap.phys_base + 100, msg, sizeof(msg)) == 0,
          "the bytes are in the frame the region maps");
    char back[sizeof(msg)] = {0};
    CHECK(mm_user_read(CTX_A, back, addr, sizeof(back)) == 0, "a read of the heap succeeds");
    CHECK(memcmp(back, msg, sizeof(msg)) == 0, "and returns the bytes written");
}

static void s_refused_ranges_reach_no_callback(void) {
    uint64_t heap = g_a_heap.base;
    uint32_t rd = MEM_REGION_FLAG_READ;
    uint32_t wr = MEM_REGION_FLAG_WRITE;

    check_refused(0, heap, 16, rd, "the kernel's own context is refused");
    check_refused(999, heap, 16, rd, "an unknown context is refused");
    check_refused(CTX_A, 0, 16, rd, "a NULL address is refused");
    check_refused(CTX_A, heap, 0, rd, "a zero size is refused");
    check_refused(CTX_A, heap, 16, 0, "an access asking for nothing is refused");
    check_refused(CTX_A, heap, 16, MEM_REGION_FLAG_EXEC, "an EXEC access is refused");
    check_refused(CTX_A, 0xFFFFFFFF80001000ull, 16, rd, "a kernel image address is refused");
    check_refused(CTX_A, 0xFFFFFF0000100000ull, 16, wr, "a physmap address is refused");
    check_refused(CTX_A, 0x0000008700000000ull, 16, rd, "an address in no region is refused");
    check_refused(CTX_A, heap + 4 * PAGE - 8, 16, rd, "a range running past its region is refused");
    check_refused(CTX_A, heap + 8, UINT64_MAX - 4, rd, "a range that wraps is refused");
    check_refused(CTX_A, UINT64_MAX - 8, 16, wr, "a range wrapping past the top is refused");
    g_calls = 0;
    CHECK(mm_user_access(CTX_A, heap, 16, rd, 0, 0) == WASMOS_ERR_KERNEL_BAD_POINTER,
          "a NULL callback is refused");
    uint8_t byte = 0;
    CHECK(mm_user_read(CTX_A, 0, heap, 1) == WASMOS_ERR_KERNEL_BAD_POINTER,
          "a read into a NULL kernel buffer is refused");
    CHECK(mm_user_write(CTX_A, heap, 0, 1) == WASMOS_ERR_KERNEL_BAD_POINTER,
          "a write from a NULL kernel buffer is refused");
    (void)byte;
}

static void s_another_contexts_range_is_refused(void) {
    uint64_t frame = 0;
    add_mapped_region(g_b, B_ONLY_BASE, 1, RW_USER, &frame);
    memset(g_ram + frame, 0x5A, PAGE);

    uint8_t probe[8] = {0};
    CHECK(mm_user_read(CTX_B, probe, B_ONLY_BASE, sizeof(probe)) == 0,
          "the owner reads its own range");
    CHECK(probe[0] == 0x5A, "and sees its bytes");
    check_refused(CTX_A,
                  B_ONLY_BASE,
                  8,
                  MEM_REGION_FLAG_READ,
                  "another context's range is refused for reading");
    check_refused(CTX_A,
                  B_ONLY_BASE,
                  8,
                  MEM_REGION_FLAG_WRITE,
                  "another context's range is refused for writing");
    CHECK(g_ram[frame] == 0x5A, "and its bytes are untouched");

    /* Any context can be named, not only one the CPU runs on: nothing here
     * ever switched roots to reach B. */
    const uint8_t reply[4] = {1, 2, 3, 4};
    CHECK(mm_user_write(CTX_B, B_ONLY_BASE + 16, reply, sizeof(reply)) == 0,
          "a write into another process's buffer by its context id succeeds");
    CHECK(memcmp(g_ram + frame + 16, reply, sizeof(reply)) == 0, "and lands in its frame");
}

static void s_region_flags_gate_the_access(void) {
    uint64_t ro_frame = 0;
    add_mapped_region(g_a, RO_BASE, 1, MEM_REGION_FLAG_READ | MEM_REGION_FLAG_USER, &ro_frame);
    memset(g_ram + ro_frame, 0x11, PAGE);
    uint8_t byte = 0;
    CHECK(mm_user_read(CTX_A, &byte, RO_BASE, 1) == 0 && byte == 0x11,
          "a read-only region is readable");
    check_refused(CTX_A, RO_BASE, 1, MEM_REGION_FLAG_WRITE, "a read-only region is not writable");
    check_refused(CTX_A,
                  RO_BASE,
                  1,
                  MEM_REGION_FLAG_READ | MEM_REGION_FLAG_WRITE,
                  "nor accessible read-write");
    CHECK(g_ram[ro_frame] == 0x11, "its bytes are untouched");

    /* A supervisor region inside the user slot's range of the table: no USER. */
    CHECK(mm_context_add_region(g_a,
                                KERNEL_ONLY_BASE,
                                PAGE,
                                MEM_REGION_FLAG_READ | MEM_REGION_FLAG_WRITE,
                                MEM_REGION_HEAP) == 0,
          "a supervisor region was added");
    check_refused(
        CTX_A, KERNEL_ONLY_BASE, 8, MEM_REGION_FLAG_READ, "a region without USER is refused");
}

static void s_an_unmapped_permitted_page_is_demand_mapped(void) {
    /* Page 2 of the heap has never been touched. */
    uint64_t addr = g_a_heap.base + 2 * PAGE + 7;
    CHECK(paging_virt_to_phys_in_root(g_a->root_table, addr) == 0, "the page starts unmapped");
    int maps = atomic_load(&g_map_count);
    const uint8_t bytes[3] = {9, 8, 7};
    CHECK(mm_user_write(CTX_A, addr, bytes, sizeof(bytes)) == 0,
          "a write to a not-yet-mapped page succeeds");
    CHECK(atomic_load(&g_map_count) == maps + 1, "one page was mapped for it");
    CHECK(paging_virt_to_phys_in_root(g_a->root_table, addr) == g_a_heap.phys_base + 2 * PAGE + 7,
          "to the frame its region backs it with");
    CHECK(memcmp(g_ram + g_a_heap.phys_base + 2 * PAGE + 7, bytes, sizeof(bytes)) == 0,
          "and the bytes are there");
    uint8_t back[3] = {0};
    CHECK(mm_user_read(CTX_A, back, addr, sizeof(back)) == 0 &&
              atomic_load(&g_map_count) == maps + 1,
          "a second access maps nothing more");
}

static void s_a_region_without_backing_is_unavailable(void) {
    CHECK(mm_context_add_region(g_a, NO_BACKING_BASE, 2 * PAGE, RW_USER, MEM_REGION_HEAP) == 0,
          "a region without backing was added");
    g_calls = 0;
    int maps = atomic_load(&g_map_count);
    CHECK(mm_user_access(CTX_A, NO_BACKING_BASE, 16, MEM_REGION_FLAG_READ, count_calls, 0) ==
              WASMOS_ERR_KERNEL_USER_PAGE_UNAVAILABLE,
          "a page with nothing to map is unavailable, not a bad pointer");
    CHECK(g_calls == 0 && atomic_load(&g_map_count) == maps, "and nothing is mapped or visited");
}

typedef struct {
    int pieces;
    uint64_t offset[4];
    uint64_t len[4];
    void* ptr[4];
} piece_log_t;

static int32_t log_and_fill(void* arg, void* piece, uint64_t offset, uint64_t len) {
    piece_log_t* log = (piece_log_t*)arg;
    if (log->pieces < 4) {
        log->offset[log->pieces] = offset;
        log->len[log->pieces] = len;
        log->ptr[log->pieces] = piece;
    }
    log->pieces++;
    for (uint64_t i = 0; i < len; ++i) {
        ((uint8_t*)piece)[i] = (uint8_t)(offset + i);
    }
    return 0;
}

static void s_a_page_crossing_range_arrives_one_piece_per_frame(void) {
    /* Three pages on frames that are not adjacent, in reverse physical order. */
    uint64_t frames[3];
    uint64_t spare[3];
    CHECK(mm_context_add_region(g_a, EXTRA_BASE, 3 * PAGE, RW_USER, MEM_REGION_HEAP) == 0,
          "a three-page region was added");
    for (int i = 0; i < 3; ++i) {
        frames[2 - i] = pfa_alloc_pages(1);
        spare[i] = pfa_alloc_pages(1); /* keeps the three apart */
    }
    for (int i = 0; i < 3; ++i) {
        CHECK(paging_map_4k_in_root(g_a->root_table, EXTRA_BASE + i * PAGE, frames[i], RW_USER) ==
                  0,
              "a page was mapped");
    }
    CHECK(frames[1] != frames[0] + PAGE && frames[2] != frames[1] + PAGE,
          "the frames are not physically contiguous");

    /* From 16 bytes before the end of page 0 to 32 bytes into page 2. */
    uint64_t start = EXTRA_BASE + PAGE - 16;
    uint64_t size = 16 + PAGE + 32;
    piece_log_t log = {0};
    CHECK(mm_user_access(CTX_A, start, size, MEM_REGION_FLAG_WRITE, log_and_fill, &log) == 0,
          "the access succeeds");
    CHECK(log.pieces == 3, "one callback per page");
    CHECK(log.offset[0] == 0 && log.len[0] == 16, "the first piece ends at the page boundary");
    CHECK(log.offset[1] == 16 && log.len[1] == PAGE, "the second is a whole page");
    CHECK(log.offset[2] == 16 + PAGE && log.len[2] == 32, "the third is the tail");
    CHECK(log.ptr[0] == g_ram + frames[0] + PAGE - 16, "piece 0 points into page 0's frame");
    CHECK(log.ptr[1] == g_ram + frames[1], "piece 1 points at page 1's frame");
    CHECK(log.ptr[2] == g_ram + frames[2], "piece 2 points at page 2's frame");

    /* The copy helpers over the same range see one linear run of bytes. */
    static uint8_t back[16 + PAGE + 32];
    CHECK(mm_user_read(CTX_A, back, start, size) == 0, "a read across the pages succeeds");
    int linear = 1;
    for (uint64_t i = 0; i < size; ++i) {
        if (back[i] != (uint8_t)i) {
            linear = 0;
        }
    }
    CHECK(linear, "and returns the bytes in range order");
    for (int i = 0; i < 3; ++i) {
        pfa_free_pages(spare[i], 1);
    }
}

static int32_t stop_at_second(void* arg, void* piece, uint64_t offset, uint64_t len) {
    (void)piece;
    (void)offset;
    (void)len;
    int* calls = (int*)arg;
    return ++*calls == 2 ? -77 : 0;
}

static void s_a_callbacks_value_stops_the_walk(void) {
    int calls = 0;
    CHECK(mm_user_access(
              CTX_A, EXTRA_BASE, 3 * PAGE, MEM_REGION_FLAG_READ, stop_at_second, &calls) == -77,
          "the callback's non-zero value is the result");
    CHECK(calls == 2, "and no page after it is visited");
}

static void s_a_read_only_page_in_a_writable_region_is_not_written(void) {
    /* The shape of a read-only transfer-buffer window placed in a guest's
     * writable linear memory: the region says WRITE, the page does not. */
    uint64_t page = g_a_heap.base + 3 * PAGE;
    uint64_t frame = pfa_alloc_pages(1);
    memset(g_ram + frame, 0x33, PAGE);
    CHECK(paging_map_4k_in_root(
              g_a->root_table, page, frame, MEM_REGION_FLAG_READ | MEM_REGION_FLAG_USER) == 0,
          "a read-only page was mapped in the heap");
    const uint8_t bytes[4] = {0xEE, 0xEE, 0xEE, 0xEE};
    CHECK(mm_user_write(CTX_A, page + 8, bytes, sizeof(bytes)) == WASMOS_ERR_KERNEL_BAD_POINTER,
          "a write to it is refused");
    CHECK(g_ram[frame + 8] == 0x33, "and the frame is untouched");
    uint8_t byte = 0;
    CHECK(mm_user_read(CTX_A, &byte, page + 8, 1) == 0 && byte == 0x33, "a read still succeeds");
    (void)paging_unmap_4k_in_root(g_a->root_table, page);
    pfa_free_pages(frame, 1);
}

static void s_device_memory_is_refused_not_dereferenced(void) {
    /* A device page (a framebuffer window) in the guest's writable memory. */
    uint64_t page = g_a_heap.base + 3 * PAGE;
    CHECK(paging_map_4k_in_root(g_a->root_table, page, DEVICE_PHYS, RW_USER) == 0,
          "a device page was mapped in the heap");
    g_calls = 0;
    atomic_store(&g_touched_outside_ram, 0);
    CHECK(mm_user_access(CTX_A, page, 64, MEM_REGION_FLAG_WRITE, count_calls, 0) ==
              WASMOS_ERR_KERNEL_USER_PAGE_UNAVAILABLE,
          "an access to device memory is unavailable");
    CHECK(g_calls == 0, "no callback saw a pointer to it");
    CHECK(!atomic_load(&g_touched_outside_ram), "and nothing outside RAM was dereferenced");
    (void)paging_unmap_4k_in_root(g_a->root_table, page);
}

/* Regression: #768 review -- the pin checked "in use" and then took the
 * reference in two separate allocator critical sections, through pfa_pin_pages,
 * which treats a count already at its maximum as a frame violation. A guest
 * pointer into a frame that legitimately holds the maximum number of
 * references therefore quarantined the frame and killed the calling process
 * (or panicked the kernel), reported with the page-table and region locks
 * held. */
static void s_a_frame_at_the_reference_limit_is_unavailable_not_a_violation(void) {
    uint64_t page = g_a_heap.base + 3 * PAGE;
    uint64_t frame = pfa_alloc_pages(1);
    CHECK(frame != 0, "a frame was allocated");
    /* 253 more owners: the count is at its maximum, 254. */
    for (int i = 0; i < 253; ++i) {
        pfa_pin_pages(frame, 1);
    }
    CHECK(paging_map_4k_in_root(g_a->root_table, page, frame, RW_USER) == 0,
          "the frame was mapped in the heap");
    g_calls = 0;
    g_culprit = 77; /* the CPU serves a process: a violation would kill it */
    g_kill_requests = 0;
    int32_t rc = mm_user_access(CTX_A, page, 16, MEM_REGION_FLAG_READ, count_calls, 0);
    g_culprit = 0;
    CHECK(rc == WASMOS_ERR_KERNEL_USER_PAGE_UNAVAILABLE,
          "a frame that can take no further reference is unavailable");
    CHECK(g_calls == 0, "no callback ran without a reference");
    CHECK(g_kill_requests == 0, "the caller is not killed for it");
    CHECK(pfa_quarantined_pages() == 0, "and the frame is not quarantined");

    (void)paging_unmap_4k_in_root(g_a->root_table, page);
    uint64_t free_before = pfa_free_bytes();
    for (int i = 0; i < 254; ++i) {
        pfa_free_pages(frame, 1);
    }
    CHECK(pfa_free_bytes() == free_before + PAGE, "its 254 references all still count");
}

/* Kernel buffers handed to mm_user_read / mm_user_write may be the physmap
 * alias of the very frame the user range resolves to (a transfer buffer the
 * caller also has mapped in its linear memory), so the copy has memmove
 * semantics. */
static void s_a_copy_whose_kernel_buffer_aliases_the_user_frame_is_overlap_safe(void) {
    uint64_t page = g_a_heap.base + 3 * PAGE;
    uint64_t frame = pfa_alloc_pages(1);
    CHECK(frame != 0, "a frame was allocated");
    CHECK(paging_map_4k_in_root(g_a->root_table, page, frame, RW_USER) == 0, "and mapped");
    uint8_t* alias = (uint8_t*)mm_test_phys_ptr(frame);
    uint8_t expect[256];
    for (int i = 0; i < 256; ++i) {
        alias[i] = (uint8_t)i;
        expect[i] = (uint8_t)i;
    }
    /* Read user bytes [0, 200) into the same frame 8 bytes further on. */
    CHECK(mm_user_read(CTX_A, alias + 8, page, 200) == 0, "an overlapping read succeeds");
    CHECK(memcmp(alias + 8, expect, 200) == 0, "and delivers the bytes as they were");
    for (int i = 0; i < 256; ++i) {
        alias[i] = (uint8_t)i;
    }
    /* Write kernel bytes [8, 208) of the frame to user offset 0. */
    CHECK(mm_user_write(CTX_A, page, alias + 8, 200) == 0, "an overlapping write succeeds");
    CHECK(memcmp(alias, expect + 8, 200) == 0, "and delivers the bytes as they were");
    (void)paging_unmap_4k_in_root(g_a->root_table, page);
    pfa_free_pages(frame, 1);
}

/* The decision each architecture's pin walk takes from the leaf entry it
 * found, on the encodings the page-table code writes and the ones it must
 * not mistake for them. */
static void s_the_x86_64_leaf_entry_decides_the_access(void) {
    const uint32_t rd = MEM_REGION_FLAG_READ;
    const uint32_t wr = MEM_REGION_FLAG_WRITE;
    const uint64_t pa = 0x0000000123456000ull;
    uint64_t frame = 0;

    CHECK(paging_x86_64_user_leaf_access(0, rd, &frame) == PAGING_PIN_UNMAPPED,
          "an empty entry is unmapped");
    CHECK(paging_x86_64_user_leaf_access(pa | PT_FLAG_WRITE | PT_FLAG_USER, rd, &frame) ==
              PAGING_PIN_UNMAPPED,
          "a not-present entry is unmapped whatever else it holds");
    CHECK(frame == 0, "and names no frame");

    uint64_t user_rw = pa | PT_FLAG_PRESENT | PT_FLAG_WRITE | PT_FLAG_USER | PT_FLAG_NX;
    CHECK(paging_x86_64_user_leaf_access(user_rw, rd, &frame) == PAGING_PIN_OK && frame == pa,
          "a user read-write page is readable, and NX is not part of its frame");
    frame = 0;
    CHECK(paging_x86_64_user_leaf_access(user_rw, rd | wr, &frame) == PAGING_PIN_OK && frame == pa,
          "and writable");

    uint64_t user_ro = pa | PT_FLAG_PRESENT | PT_FLAG_USER | PT_FLAG_NX | PT_FLAG_ACCESSED;
    frame = 0;
    CHECK(paging_x86_64_user_leaf_access(user_ro, rd, &frame) == PAGING_PIN_OK && frame == pa,
          "a user read-only page is readable");
    frame = 0;
    CHECK(paging_x86_64_user_leaf_access(user_ro, wr, &frame) == PAGING_PIN_DENIED && frame == 0,
          "and not writable");

    uint64_t kernel_rw = pa | PT_FLAG_PRESENT | PT_FLAG_WRITE;
    CHECK(paging_x86_64_user_leaf_access(kernel_rw, rd, &frame) == PAGING_PIN_DENIED,
          "a supervisor page is not readable for a user");
    CHECK(paging_x86_64_user_leaf_access(kernel_rw, wr, &frame) == PAGING_PIN_DENIED,
          "nor writable");

    /* Bit 7 of a 4 KiB PTE is PAT; bits 52..62 are ignored or protection keys. */
    uint64_t odd = user_rw | (1ull << 7) | (0x7ffull << 52);
    frame = 0;
    CHECK(paging_x86_64_user_leaf_access(odd, wr, &frame) == PAGING_PIN_OK && frame == pa,
          "PAT and the high ignored bits change neither the decision nor the frame");
}

static void s_the_aarch64_leaf_descriptor_decides_the_access(void) {
    const uint32_t rd = MEM_REGION_FLAG_READ;
    const uint32_t wr = MEM_REGION_FLAG_WRITE;
    const uint64_t pa = 0x0000000123456000ull;
    const uint64_t page = DESC_VALID | DESC_PAGE | DESC_AF | DESC_SH_INNER | DESC_ATTR_NORMAL;
    uint64_t frame = 0;

    CHECK(paging_aarch64_user_leaf_access(0, rd, &frame) == PAGING_PIN_UNMAPPED,
          "an empty descriptor is unmapped");
    CHECK(paging_aarch64_user_leaf_access(pa | DESC_PAGE | DESC_AP_EL0, rd, &frame) ==
              PAGING_PIN_UNMAPPED,
          "an invalid descriptor is unmapped whatever else it holds");
    CHECK(paging_aarch64_user_leaf_access(pa | DESC_VALID | DESC_AF | DESC_AP_EL0, rd, &frame) ==
              PAGING_PIN_UNMAPPED,
          "the reserved level-3 encoding 0b01 is not a page");
    CHECK(frame == 0, "and none of them names a frame");

    uint64_t user_rw = pa | page | DESC_AP_EL0 | DESC_NG | DESC_UXN | DESC_PXN;
    CHECK(paging_aarch64_user_leaf_access(user_rw, rd, &frame) == PAGING_PIN_OK && frame == pa,
          "an EL0 read-write page is readable, and UXN/PXN are not part of its frame");
    frame = 0;
    CHECK(paging_aarch64_user_leaf_access(user_rw, rd | wr, &frame) == PAGING_PIN_OK && frame == pa,
          "and writable");

    uint64_t user_ro = user_rw | DESC_AP_RDONLY;
    frame = 0;
    CHECK(paging_aarch64_user_leaf_access(user_ro, rd, &frame) == PAGING_PIN_OK && frame == pa,
          "an EL0 read-only page is readable");
    frame = 0;
    CHECK(paging_aarch64_user_leaf_access(user_ro, wr, &frame) == PAGING_PIN_DENIED && frame == 0,
          "and not writable");

    uint64_t kernel_rw = pa | page | DESC_UXN | DESC_PXN;
    CHECK(paging_aarch64_user_leaf_access(kernel_rw, rd, &frame) == PAGING_PIN_DENIED,
          "an EL1-only page is not readable for EL0");
    CHECK(paging_aarch64_user_leaf_access(kernel_rw | DESC_AP_RDONLY, rd, &frame) ==
              PAGING_PIN_DENIED,
          "read-only or not");
    CHECK(paging_aarch64_user_leaf_access(kernel_rw, wr, &frame) == PAGING_PIN_DENIED,
          "nor writable");
}

/* paging_x86_64_collect_4k and paging_aarch64_collect_4k (paging_leaf.h), the
 * walks behind paging_collect_4k_in_root, run through paging_collect_4k_run
 * (paging.h) as the architectures run them, on real entry encodings in tables
 * built in the fake RAM.  The range is three top-level slots, 1.5 TiB: slot 1
 * holds six pages across four page directories (the last one at the slot's
 * last page), a 1 GiB and a 2 MiB large leaf, an entry that is not a 4 KiB
 * leaf, and a gigabyte of empty page tables; slot 2 is absent; slot 3 holds
 * one page; a page past the range is not reported.  The walk reports exactly
 * the seven pages, in order, with their frames; each absent entry costs one
 * read per level above it; the empty tables make calls that return nothing
 * before the range ends; and the number of tables read is bounded by the
 * entries of the tables present, not by the 3 * 2^27 pages of the range. */
#define WALK_SLOT(n) ((uint64_t)(n) << 39)
#define WALK_GIB 0x40000000ull
#define WALK_2MIB 0x200000ull

static uint64_t g_walk_table_reads;

static volatile uint64_t* walk_table(uint64_t phys) {
    g_walk_table_reads++;
    return (volatile uint64_t*)(void*)(g_ram + phys);
}

typedef struct {
    uint64_t table;     /* bits of a table entry (x86_64) or descriptor (aarch64) */
    uint64_t page;      /* bits of a 4 KiB leaf */
    uint64_t large;     /* bits of a 1 GiB / 2 MiB leaf */
    uint64_t not_page;  /* bits of a leaf-level entry that maps nothing */
    uint64_t addr_mask; /* the entry's address field */
    paging_collect_walk_fn collect;
} walk_arch_t;

/* A zeroed frame for a table; every one the case takes is listed for its end. */
static uint64_t g_walk_frames[64];
static uint32_t g_walk_frame_count;

static uint64_t walk_new_table(void) {
    uint64_t frame = pfa_alloc_pages(1);
    memset(g_ram + frame, 0, PAGE);
    g_walk_frames[g_walk_frame_count++] = frame;
    return frame;
}

/* The table below entry `index` of `table`, made when absent. */
static uint64_t walk_next_table(const walk_arch_t* arch, uint64_t table, uint32_t index) {
    uint64_t* e = (uint64_t*)(void*)(g_ram + table) + index;
    if (!*e) {
        *e = walk_new_table() | arch->table;
    }
    return *e & arch->addr_mask;
}

/* The table holding the entry of `va` at the level `shift` names (12: a PT,
 * 21: a PD, 30: a PDPT), made when absent. */
static uint64_t walk_table_for(const walk_arch_t* arch, uint64_t root, uint64_t va,
                               uint32_t shift) {
    uint64_t table = root;
    for (uint32_t level = 39; level > shift; level -= 9) {
        table = walk_next_table(arch, table, (uint32_t)((va >> level) & 0x1FFu));
    }
    return table;
}

static void walk_set(const walk_arch_t* arch, uint64_t root, uint64_t va, uint32_t shift,
                     uint64_t value) {
    uint64_t table = walk_table_for(arch, root, va, shift);
    ((uint64_t*)(void*)(g_ram + table))[(va >> shift) & 0x1FFu] = value;
}

/* paging_collect_4k_run from `from` to `end` with batches of `max`; the
 * pages it reports, in order, go to virts. */
static uint32_t walk_all(const walk_arch_t* arch, uint64_t root, uint64_t from, uint64_t end,
                         uint32_t max, uint64_t* virts, uint64_t* frames, uint32_t room,
                         uint32_t* empty_calls) {
    uint64_t cursor = from;
    uint32_t found = 0;
    uint64_t v[8];
    uint64_t f[8];
    *empty_calls = 0;
    while (cursor < end) {
        uint32_t n =
            paging_collect_4k_run(arch->collect, walk_table, root, &cursor, end, v, f, max);
        if (n == 0 && cursor < end) {
            (*empty_calls)++;
        }
        for (uint32_t i = 0; i < n && found < room; ++i) {
            virts[found] = v[i];
            frames[found] = f[i];
            found++;
        }
    }
    return found;
}

static void walk_case(const walk_arch_t* arch, const char* name) {
    const uint64_t pages[7] = {
        WALK_SLOT(1),
        WALK_SLOT(1) + 511 * PAGE,
        WALK_SLOT(1) + 7 * WALK_2MIB + 3 * PAGE,
        WALK_SLOT(1) + 3 * WALK_GIB + 5 * PAGE,
        WALK_SLOT(1) + 200 * WALK_GIB + 300 * WALK_2MIB,
        WALK_SLOT(2) - PAGE,
        WALK_SLOT(3) + 2 * WALK_GIB + 9 * PAGE,
    };
    g_walk_frame_count = 0;
    const uint64_t root = walk_new_table();
    for (uint32_t i = 0; i < 7; ++i) {
        walk_set(arch, root, pages[i], 12, (0x7000000ull + i * PAGE) | arch->page);
    }
    walk_set(arch, root, WALK_SLOT(1) + 2 * PAGE, 12, 0x7100000ull | arch->not_page);
    walk_set(arch, root, WALK_SLOT(1) + 100 * WALK_GIB, 30, 0x40000000ull | arch->large);
    walk_set(arch, root, WALK_SLOT(1) + 9 * WALK_2MIB, 21, 0x200000ull | arch->large);
    walk_set(arch, root, WALK_SLOT(4) + 4 * PAGE, 12, 0x7200000ull | arch->page);
    /* A gigabyte of empty page tables: every entry of one PD names the same
     * empty PT. */
    const uint64_t empty_pd = walk_table_for(arch, root, WALK_SLOT(1) + 50 * WALK_GIB, 21);
    const uint64_t empty_pt = walk_new_table();
    for (uint32_t i = 0; i < 512; ++i) {
        ((uint64_t*)(void*)(g_ram + empty_pd))[i] = empty_pt | arch->table;
    }
    /* Tables of the range above the PTs: the root, two PDPTs, six PDs. */
    const uint64_t upper_entries = 3 + 512 * 2 + 512 * 6;

    uint64_t virts[8];
    uint64_t frames[8];
    uint32_t empty_calls = 0;
    g_walk_table_reads = 0;
    uint32_t found =
        walk_all(arch, root, WALK_SLOT(1), WALK_SLOT(4), 4, virts, frames, 8, &empty_calls);
    printf("  %s: %llu table reads, %u empty calls for the 1.5 TiB range\n",
           name,
           (unsigned long long)g_walk_table_reads,
           empty_calls);
    int in_order = found == 7;
    for (uint32_t i = 0; i < found && i < 7; ++i) {
        in_order = in_order && virts[i] == pages[i] && frames[i] == 0x7000000ull + i * PAGE;
    }
    CHECK(in_order, name);
    CHECK(g_walk_table_reads <= 4 * upper_entries,
          "the walk reads tables in proportion to the entries of the tables present");
    CHECK(empty_calls > 0, "the empty page tables make calls that return nothing early");

    /* One call over the empty tables runs out of budget before the range. */
    uint64_t cursor = WALK_SLOT(1) + 50 * WALK_GIB;
    uint32_t n = paging_collect_4k_run(
        arch->collect, walk_table, root, &cursor, WALK_SLOT(1) + 51 * WALK_GIB, virts, frames, 4);
    CHECK(n == 0 && cursor > WALK_SLOT(1) + 50 * WALK_GIB && cursor < WALK_SLOT(1) + 51 * WALK_GIB,
          "a call over a gigabyte of empty PTs returns 0 with the cursor inside the range");

    /* What one absent entry costs, at each level. */
    g_walk_table_reads = 0;
    cursor = WALK_SLOT(2);
    n = paging_collect_4k_run(
        arch->collect, walk_table, root, &cursor, WALK_SLOT(3), virts, frames, 4);
    CHECK(n == 0 && cursor == WALK_SLOT(3) && g_walk_table_reads == 1,
          "an absent top-level entry is one read for 512 GiB");
    g_walk_table_reads = 0;
    cursor = WALK_SLOT(1) + WALK_GIB;
    n = paging_collect_4k_run(
        arch->collect, walk_table, root, &cursor, WALK_SLOT(1) + 2 * WALK_GIB, virts, frames, 4);
    CHECK(n == 0 && cursor == WALK_SLOT(1) + 2 * WALK_GIB && g_walk_table_reads == 2,
          "an absent second-level entry is two reads for 1 GiB");
    g_walk_table_reads = 0;
    cursor = WALK_SLOT(1) + WALK_2MIB;
    n = paging_collect_4k_run(
        arch->collect, walk_table, root, &cursor, WALK_SLOT(1) + 2 * WALK_2MIB, virts, frames, 4);
    CHECK(n == 0 && cursor == WALK_SLOT(1) + 2 * WALK_2MIB && g_walk_table_reads == 3,
          "an absent third-level entry is three reads for 2 MiB");

    /* Ranges inside a PT, large leaves, and an entry that maps nothing. */
    cursor = WALK_SLOT(1) + PAGE;
    n = paging_collect_4k_run(
        arch->collect, walk_table, root, &cursor, WALK_SLOT(1) + 511 * PAGE, virts, frames, 4);
    CHECK(n == 0 && cursor == WALK_SLOT(1) + 511 * PAGE,
          "a range between two mapped pages finds neither, nor the entry that maps nothing");
    cursor = WALK_SLOT(1) + 100 * WALK_GIB;
    n = paging_collect_4k_run(
        arch->collect, walk_table, root, &cursor, WALK_SLOT(1) + 101 * WALK_GIB, virts, frames, 4);
    CHECK(n == 0, "a 1 GiB large leaf is neither descended into nor reported");
    cursor = WALK_SLOT(1) + 8 * WALK_2MIB;
    n = paging_collect_4k_run(
        arch->collect, walk_table, root, &cursor, WALK_SLOT(1) + 10 * WALK_2MIB, virts, frames, 4);
    CHECK(n == 0, "nor is a 2 MiB one");
    cursor = WALK_SLOT(1) + 511 * PAGE;
    n = paging_collect_4k_run(
        arch->collect, walk_table, root, &cursor, WALK_SLOT(1) + 512 * PAGE, virts, frames, 1);
    CHECK(n == 1 && virts[0] == WALK_SLOT(1) + 511 * PAGE && cursor == WALK_SLOT(1) + 512 * PAGE,
          "the last page of a PT, and the cursor moves past it");

    /* The cursor contract of paging_collect_4k_run. */
    g_walk_table_reads = 0;
    cursor = WALK_SLOT(1) + 9 * PAGE;
    n = paging_collect_4k_run(
        arch->collect, walk_table, root, &cursor, WALK_SLOT(1) + 4 * PAGE, virts, frames, 4);
    CHECK(n == 0 && cursor == WALK_SLOT(1) + 4 * PAGE && g_walk_table_reads == 0,
          "a cursor above the end walks nothing and is set to the end");
    const uint64_t high_end = 0xFFFF900000000000ull;
    g_walk_table_reads = 0;
    cursor = WALK_SLOT(5);
    n = paging_collect_4k_run(arch->collect, walk_table, root, &cursor, high_end, virts, frames, 4);
    CHECK(n == 0 && cursor == high_end && g_walk_table_reads == 256 - 5,
          "a range reaching into the upper half is walked to the lower half's end only");

    for (uint32_t i = 0; i < g_walk_frame_count; ++i) {
        pfa_free_pages(g_walk_frames[i], 1);
    }
}

static void s_the_x86_64_walk_reads_only_present_tables(void) {
    const walk_arch_t x86 = {
        .table = PT_FLAG_PRESENT | PT_FLAG_WRITE | PT_FLAG_USER,
        .page = PT_FLAG_PRESENT | PT_FLAG_WRITE | PT_FLAG_USER | PT_FLAG_NX,
        .large = PT_FLAG_PRESENT | PT_FLAG_WRITE | PT_FLAG_USER | PT_FLAG_LARGE_PAGE,
        .not_page = PT_FLAG_WRITE | PT_FLAG_USER | PT_FLAG_NX,
        .addr_mask = PT_ADDR_MASK,
        .collect = paging_x86_64_collect_4k,
    };
    walk_case(&x86, "the x86_64 walk reports the seven present 4 KiB pages in order");
}

static void s_the_aarch64_walk_reads_only_present_tables(void) {
    const uint64_t leaf =
        DESC_AF | DESC_SH_INNER | DESC_ATTR_NORMAL | DESC_AP_EL0 | DESC_NG | DESC_UXN | DESC_PXN;
    const walk_arch_t a64 = {
        .table = DESC_VALID | DESC_TABLE,
        .page = DESC_VALID | DESC_PAGE | leaf,
        .large = DESC_VALID | leaf,
        /* The reserved level-3 encoding 0b01. */
        .not_page = DESC_VALID | leaf,
        .addr_mask = DESC_OA_MASK,
        .collect = paging_aarch64_collect_4k,
    };
    walk_case(&a64, "the aarch64 walk reports the seven present 4 KiB pages in order");
}

/* The sibling: unmaps the page the access is on and frees its frame, as the
 * owner of a window does (unmap first, then free). */
typedef struct {
    uint64_t root;
    uint64_t page;
    uint64_t frame;
    uint64_t free_before;
    int in_use_during;
    int poisoned_during;
    uint64_t free_during;
} sibling_t;

static int32_t unmap_and_free_under_the_access(void* arg, void* piece, uint64_t offset,
                                               uint64_t len) {
    (void)offset;
    sibling_t* s = (sibling_t*)arg;
    uint8_t* bytes = (uint8_t*)piece;
    memset(bytes, 0xA1, (size_t)len);

    (void)paging_unmap_4k_in_root(s->root, s->page);
    pfa_free_pages(s->frame, 1);

    s->in_use_during = pfa_page_in_use(s->frame);
    s->free_during = pfa_free_bytes();
    uint64_t word = 0;
    memcpy(&word, g_ram + s->frame + 512, sizeof(word));
    s->poisoned_during = word == PFA_POISON_PATTERN;
    /* The kernel keeps using the piece after the unmap: these stores must land
     * in a frame nobody else can be handed. */
    memset(bytes, 0xA2, (size_t)len);
    return 0;
}

static void s_a_sibling_unmap_during_the_access_does_not_free_the_held_frame(void) {
    uint64_t page = g_a_heap.base + 3 * PAGE;
    sibling_t s = {.root = g_a->root_table, .page = page};
    s.frame = pfa_alloc_pages(1);
    CHECK(s.frame != 0, "a window frame was allocated");
    CHECK(paging_map_4k_in_root(g_a->root_table, page, s.frame, RW_USER) == 0,
          "and mapped in the heap");
    s.free_before = pfa_free_bytes();

    CHECK(mm_user_access(
              CTX_A, page, PAGE, MEM_REGION_FLAG_WRITE, unmap_and_free_under_the_access, &s) == 0,
          "the access completes");
    CHECK(s.in_use_during == 1, "the frame stays allocated while the access holds it");
    CHECK(s.free_during == s.free_before, "the owner's free released nothing yet");
    CHECK(!s.poisoned_during, "and the frame was not poisoned under the kernel's pointer");

    CHECK(pfa_page_in_use(s.frame) == 0, "once the access is over the frame is free");
    CHECK(pfa_free_bytes() == s.free_before + PAGE, "and counted free");
    uint64_t word = 0;
    memcpy(&word, g_ram + s.frame + 512, sizeof(word));
    CHECK(word == PFA_POISON_PATTERN, "poisoned on that last release, not before");
    CHECK(pfa_quarantined_pages() == 0, "no frame was written after it was freed");
    CHECK(paging_virt_to_phys_in_root(g_a->root_table, page) == 0, "the page stays unmapped");
}

/* The same race with real concurrency: one thread writes a page through the
 * accessor while another maps, unmaps and frees the frame behind it. A write
 * that reached a frame after its last reference dropped would land in a
 * poisoned free frame, which the allocator's check-before-reuse quarantines. */
static atomic_int g_stop;
static _Atomic uint64_t g_churn_rounds;
static _Atomic uint64_t g_writes_ok;
static _Atomic uint64_t g_writes_bad;

static void* churning_sibling(void* arg) {
    g_host_cpu_local = &g_cpus[1];
    uint64_t page = *(uint64_t*)arg;
    while (!atomic_load(&g_stop)) {
        uint64_t frame = pfa_alloc_pages(1);
        if (!frame) {
            continue;
        }
        (void)paging_map_4k_in_root(g_a->root_table, page, frame, RW_USER);
        (void)paging_unmap_4k_in_root(g_a->root_table, page);
        pfa_free_pages(frame, 1);
        atomic_fetch_add(&g_churn_rounds, 1);
    }
    return 0;
}

static void* accessing_thread(void* arg) {
    g_host_cpu_local = &g_cpus[2];
    uint64_t page = *(uint64_t*)arg;
    static const uint8_t bytes[256] = {[0 ... 255] = 0xC3};
    while (!atomic_load(&g_stop)) {
        int32_t rc = mm_user_write(CTX_A, page + 64, bytes, sizeof(bytes));
        if (rc == 0) {
            atomic_fetch_add(&g_writes_ok, 1);
        } else if (rc != WASMOS_ERR_KERNEL_USER_PAGE_UNAVAILABLE) {
            atomic_fetch_add(&g_writes_bad, 1);
        }
    }
    return 0;
}

static void s_concurrent_unmaps_never_leave_a_write_in_a_freed_frame(void) {
    /* A region without backing, so a page the sibling has unmapped is
     * unavailable rather than demand-mapped. */
    uint64_t page = NO_BACKING_BASE;
    uint64_t free_before = pfa_free_bytes();
    pthread_t sibling;
    pthread_t accessor;
    atomic_store(&g_stop, 0);
    pthread_create(&sibling, 0, churning_sibling, &page);
    pthread_create(&accessor, 0, accessing_thread, &page);
    struct timespec nap = {1, 0};
    nanosleep(&nap, 0);
    atomic_store(&g_stop, 1);
    pthread_join(sibling, 0);
    pthread_join(accessor, 0);

    CHECK(atomic_load(&g_churn_rounds) > 100, "the sibling churned the mapping");
    CHECK(atomic_load(&g_writes_ok) > 0, "some writes found the page mapped");
    CHECK(atomic_load(&g_writes_bad) == 0,
          "every other write was reported unavailable, nothing else");
    /* Take every frame once: an allocation checks the poison of each frame it
     * hands out, so a write after free shows up as a quarantined frame. */
    uint64_t pages = pfa_free_bytes() / PAGE;
    uint64_t* held = (uint64_t*)calloc(pages, sizeof(uint64_t));
    uint64_t n = 0;
    while (n < pages) {
        uint64_t frame = pfa_alloc_pages(1);
        if (!frame) {
            break;
        }
        held[n++] = frame;
    }
    CHECK(pfa_quarantined_pages() == 0, "no frame was written after it was freed");
    for (uint64_t i = 0; i < n; ++i) {
        pfa_free_pages(held[i], 1);
    }
    free(held);
    CHECK(pfa_free_bytes() == free_before, "and every frame is accounted for");
}

/* mm_user_region_place / mm_user_region_remove (memory.h): the anonymous
 * memory and DMA regions of a native ring-3 process. */
static void s_a_placed_region_is_reached_and_removed(void) {
    const uint64_t window = MM_USER_NATIVE_HEAP_BASE;
    const uint32_t rw = MEM_REGION_FLAG_READ | MEM_REGION_FLAG_WRITE | MEM_REGION_FLAG_USER;
    const uint64_t free_before = pfa_free_bytes();
    uint64_t first = 0;
    uint64_t second = 0;
    uint64_t base = 0;

    uint64_t frames = pfa_alloc_pages(3);
    CHECK(frames != 0, "three contiguous frames");
    CHECK(mm_user_region_place(
              CTX_A, window, 16 * PAGE, 3, frames, 1, rw, MEM_REGION_HEAP, &first) == 0 &&
              first == window,
          "the first region lands at the window's base");
    const char text[4] = {'w', 'x', 'y', 'z'};
    char back[4] = {0};
    CHECK(mm_user_write(CTX_A, first + 2 * PAGE - 2, text, 4) == 0, "a write across two pages");
    CHECK(mm_user_read(CTX_A, back, first + 2 * PAGE - 2, 4) == 0 && memcmp(back, text, 4) == 0,
          "reads back through the demand-mapped pages");
    CHECK(paging_virt_to_phys_in_root(g_a->root_table, first + PAGE) == frames + PAGE,
          "a page is backed by the frame at its offset");
    CHECK(mm_user_read(CTX_B, back, first, 4) == WASMOS_ERR_KERNEL_BAD_POINTER,
          "another context does not reach it");

    uint64_t more = pfa_alloc_pages(2);
    CHECK(mm_user_region_place(
              CTX_A, window, 16 * PAGE, 2, more, 0, rw, MEM_REGION_DEVICE, &second) == 0 &&
              second == window + 4 * PAGE,
          "the next region leaves one unmapped page after the first");
    CHECK(mm_user_read(CTX_A, back, first + 3 * PAGE, 1) == WASMOS_ERR_KERNEL_BAD_POINTER,
          "the page between them belongs to no region");

    /* A window with room for one more page but not for two. */
    uint64_t spare = pfa_alloc_pages(2);
    CHECK(mm_user_region_place(CTX_A, window, 8 * PAGE, 2, spare, 1, rw, MEM_REGION_HEAP, &base) ==
              WASMOS_ERR_KERNEL_NO_WINDOW,
          "a window with no gap of that size is NO_WINDOW");
    CHECK(mm_user_region_place(0, window, 16 * PAGE, 2, spare, 1, rw, MEM_REGION_HEAP, &base) ==
              WASMOS_INVAL,
          "the kernel's context is refused");
    CHECK(mm_user_region_place(CTX_A, window, 16 * PAGE, 0, spare, 1, rw, MEM_REGION_HEAP, &base) ==
              WASMOS_INVAL,
          "no pages is refused");
    CHECK(mm_user_region_place(CTX_A,
                               window,
                               16 * PAGE,
                               2,
                               spare,
                               1,
                               rw | MEM_REGION_FLAG_EXEC,
                               MEM_REGION_HEAP,
                               &base) == WASMOS_INVAL,
          "a writable and executable region is refused");
    CHECK(pfa_page_in_use(spare), "a refused placement leaves the frames with the caller");
    pfa_free_pages(spare, 2);

    CHECK(mm_user_region_remove(CTX_A, first, 2 * PAGE) == WASMOS_NOENT,
          "a part of a region is not removed");
    CHECK(mm_user_region_remove(CTX_A, first + PAGE, 2 * PAGE) == WASMOS_NOENT,
          "an address inside a region is not a region");
    CHECK(mm_user_region_remove(CTX_B, first, 3 * PAGE) == WASMOS_NOENT,
          "another context's region is not removed");
    CHECK(mm_user_region_remove(CTX_A, g_a_heap.base + PAGE, PAGE) == WASMOS_NOENT,
          "nor a page of a fixed region");
    CHECK(mm_user_read(CTX_A, back, first + 2 * PAGE - 2, 4) == 0 && memcmp(back, text, 4) == 0,
          "the refused removals changed nothing");

    CHECK(mm_user_region_remove(CTX_A, first, 3 * PAGE - 1) == 0,
          "the whole region is removed, its size rounded up to pages");
    CHECK(mm_user_read(CTX_A, back, first, 1) == WASMOS_ERR_KERNEL_BAD_POINTER,
          "it is no longer a permitted range");
    CHECK(paging_virt_to_phys_in_root(g_a->root_table, first + PAGE) == 0,
          "its pages are unmapped");
    CHECK(!pfa_page_in_use(frames) && !pfa_page_in_use(frames + 2 * PAGE),
          "the frames of an owned region are freed");

    CHECK(mm_user_write(CTX_A, second, text, 4) == 0, "the second region is untouched");
    CHECK(mm_user_region_remove(CTX_A, second, 2 * PAGE) == 0, "it is removed");
    CHECK(pfa_page_in_use(more), "the frames of a region that does not own them stay allocated");
    pfa_free_pages(more, 2);
    CHECK(pfa_free_bytes() == free_before, "and every frame is accounted for");

    uint64_t again = pfa_alloc_pages(1);
    CHECK(mm_user_region_place(CTX_A, window, 16 * PAGE, 1, again, 1, rw, MEM_REGION_HEAP, &base) ==
                  0 &&
              base == window,
          "a removed region's addresses are placed again");
    CHECK(mm_user_region_remove(CTX_A, base, PAGE) == 0, "and removed");
}

/* mm_user_region_place_at, the ring-3 loader's way to record an image
 * segment at its link address (native_driver_load_ring3): a region lands
 * exactly where asked and owns its frames; a writable and executable region,
 * a range that wraps the address space, and a range overlapping a recorded
 * region are refused with the frames left to the caller. */
static void s_a_region_placed_at_its_link_address_is_checked(void) {
    const uint64_t at = MM_USER_IMAGE_BASE;
    const uint32_t rx = MEM_REGION_FLAG_USER | MEM_REGION_FLAG_READ | MEM_REGION_FLAG_EXEC;
    const uint32_t rw = MEM_REGION_FLAG_USER | MEM_REGION_FLAG_READ | MEM_REGION_FLAG_WRITE;
    const uint64_t free_before = pfa_free_bytes();
    char back[4] = {0};

    uint64_t code = pfa_alloc_pages(2);
    CHECK(code != 0, "two frames");
    memcpy(ram_ptr(code + PAGE), "code", 4);
    CHECK(mm_user_region_place_at(CTX_A, at, 2, code, rx, MEM_REGION_CODE) == 0,
          "a read-execute region is placed at its link address");
    CHECK(mm_user_read(CTX_A, back, at + PAGE, 4) == 0 && memcmp(back, "code", 4) == 0,
          "and reads the frame at its offset");
    CHECK(mm_user_write(CTX_A, at, "x", 1) == WASMOS_ERR_KERNEL_BAD_POINTER,
          "but is not written through");

    uint64_t spare = pfa_alloc_pages(2);
    CHECK(mm_user_region_place_at(
              CTX_A, at + 2 * PAGE, 2, spare, rw | MEM_REGION_FLAG_EXEC, MEM_REGION_CODE) ==
              WASMOS_INVAL,
          "a writable and executable region is refused");
    CHECK(mm_user_region_place_at(CTX_A, at + PAGE, 2, spare, rw, MEM_REGION_CODE) ==
              WASMOS_ERR_KERNEL_NO_WINDOW,
          "a region overlapping one recorded is refused");
    CHECK(mm_user_region_place_at(CTX_A, at - PAGE, 2, spare, rw, MEM_REGION_CODE) ==
              WASMOS_ERR_KERNEL_NO_WINDOW,
          "so is one reaching into it from below");
    CHECK(mm_user_region_place_at(CTX_A, ~0ULL - PAGE + 1ULL, 2, spare, rw, MEM_REGION_CODE) ==
              WASMOS_INVAL,
          "a range that wraps the address space is refused");
    CHECK(mm_user_read(CTX_A, back, at + 2 * PAGE, 1) == WASMOS_ERR_KERNEL_BAD_POINTER,
          "no refused placement left a region behind");
    CHECK(pfa_page_in_use(spare) && pfa_page_in_use(spare + PAGE),
          "a refused placement leaves the frames with the caller");
    pfa_free_pages(spare, 2);

    CHECK(mm_user_region_remove(CTX_A, at, 2 * PAGE) == 0, "the placed region is removed");
    CHECK(!pfa_page_in_use(code), "and frees the frames it owns");
    CHECK(pfa_free_bytes() == free_before, "every frame is accounted for");
}

static void s_a_user_mutex_state_straddling_two_pages_round_trips(void) {
    /* user_mutex.c reads the state, changes it and writes it back through the
     * accessor; a 4-byte-aligned state can sit across a page boundary. */
    uint64_t addr = EXTRA_BASE + PAGE - 4;
    const user_mutex_state_t unlocked = {0};
    CHECK(mm_user_write(CTX_A, addr, &unlocked, sizeof(unlocked)) == 0, "the state was cleared");
    user_mutex_state_t seen = {0};
    CHECK(user_mutex_user_try_lock(CTX_A, addr, 5u, &seen) == USER_MUTEX_OK, "tid 5 locks it");
    CHECK(user_mutex_user_try_lock(CTX_A, addr, 6u, &seen) == USER_MUTEX_BUSY,
          "tid 6 finds it busy");
    user_mutex_state_t in_memory = {0};
    CHECK(mm_user_read(CTX_A, &in_memory, addr, sizeof(in_memory)) == 0 &&
              in_memory.owner_tid == 5u && in_memory.recursion_depth == 1u,
          "the state in user memory names the owner");
    CHECK(user_mutex_user_unlock(CTX_A, addr, 5u, &seen) == USER_MUTEX_OK, "tid 5 unlocks it");
    CHECK(user_mutex_user_try_lock(CTX_A, 0x0000008700000000ull, 5u, 0) < 0,
          "a mutex outside the caller's regions is refused");
}

/* mm_user_region_reserve (memory.h): anonymous memory, the vm_map call of a
 * native ring-3 process. A reservation costs no frame; a page gets a zeroed
 * one at first touch, through a fault or through mm_user_access, and the
 * touched frames go back at removal and at context teardown. */
static void s_a_reserved_region_takes_frames_only_when_touched(void) {
    const uint64_t window = MM_USER_NATIVE_HEAP_BASE;
    const uint32_t rw = MEM_REGION_FLAG_READ | MEM_REGION_FLAG_WRITE | MEM_REGION_FLAG_USER;
    uint64_t base = 0;
    uint64_t other = 0;
    uint64_t mapped = 0;
    char back[4] = {1, 1, 1, 1};
    const char text[4] = {'q', 'r', 's', 't'};

    /* The window's page tables exist after this, so the counts below are
     * frames of pages only. */
    CHECK(mm_user_region_reserve(CTX_A, window, 0x100000u * PAGE, 4, rw, MEM_REGION_HEAP, &base) ==
                  0 &&
              base == window,
          "a reservation lands at the window's base");
    CHECK(mm_user_write(CTX_A, base, text, 1) == 0, "one touch builds the page tables");
    CHECK(mm_user_region_remove(CTX_A, base, 4 * PAGE) == 0, "and the region is removed");

    /* Every free frame is dirty, so a page that reads zero was zeroed. */
    uint64_t dirty = pfa_alloc_pages(8);
    CHECK(dirty != 0, "eight frames to dirty");
    memset(g_ram + dirty, 0x5A, 8 * PAGE);
    pfa_free_pages(dirty, 8);

    const uint64_t free_before = pfa_free_bytes();
    CHECK(mm_user_region_reserve(
              CTX_A, window, 0x100000u * PAGE, 0xFFFFFu, rw, MEM_REGION_HEAP, &base) == 0 &&
              base == window,
          "a reservation of nearly 4 GiB succeeds");
    CHECK(pfa_free_bytes() == free_before, "and takes no frame");
    CHECK(paging_virt_to_phys_in_root(g_a->root_table, base) == 0, "nothing is mapped");

    CHECK(mm_user_read(CTX_A, back, base + PAGE - 2, 4) == 0 && back[0] == 0 && back[1] == 0 &&
              back[2] == 0 && back[3] == 0,
          "an untouched range reads zero");
    CHECK(pfa_free_bytes() == free_before - 2 * PAGE, "the two pages it crossed have frames");
    CHECK(mm_user_write(CTX_A, base + PAGE - 2, text, 4) == 0 &&
              mm_user_read(CTX_A, back, base + PAGE - 2, 4) == 0 && memcmp(back, text, 4) == 0,
          "a write reads back");
    CHECK(pfa_free_bytes() == free_before - 2 * PAGE, "a touched page keeps its frame");

    const uint64_t far = base + 0x80000u * PAGE;
    CHECK(mm_handle_page_fault(CTX_A, far + 8, MM_FAULT_USER | MM_FAULT_WRITE, &mapped) == 0 &&
              mapped == far,
          "a fault deep in the region is resolved");
    const uint64_t far_frame = paging_virt_to_phys_in_root(g_a->root_table, far);
    CHECK(far_frame != 0, "with a frame of its own");
    const uint8_t* far_bytes = g_ram + (far_frame & ~(PAGE - 1ULL));
    int zero = 1;
    for (uint64_t i = 0; i < PAGE; ++i) {
        zero = zero && far_bytes[i] == 0;
    }
    CHECK(zero, "that is zeroed");
    CHECK(mm_handle_page_fault(CTX_A, far, MM_FAULT_USER, &mapped) == 0 &&
              paging_virt_to_phys_in_root(g_a->root_table, far) == far_frame,
          "a second fault on the page keeps the frame");
    CHECK(mm_handle_page_fault(CTX_A, base + 0xFFFFFu * PAGE, MM_FAULT_USER, &mapped) != 0,
          "the guard page after the region is not resolved");
    CHECK(mm_user_read(CTX_B, back, base, 1) == WASMOS_ERR_KERNEL_BAD_POINTER,
          "another context does not reach the region");

    CHECK(mm_user_region_reserve(CTX_A, window, 0x100000u * PAGE, 1, rw, MEM_REGION_HEAP, &other) ==
              WASMOS_ERR_KERNEL_NO_WINDOW,
          "the window is full");
    CHECK(mm_user_region_reserve(CTX_A,
                                 window,
                                 0x100000u * PAGE,
                                 1,
                                 rw | MEM_REGION_FLAG_PHYS_EXTERNAL,
                                 MEM_REGION_HEAP,
                                 &other) == WASMOS_INVAL,
          "an anonymous region cannot name external backing");

    const uint64_t first_frame =
        paging_virt_to_phys_in_root(g_a->root_table, base) & ~(PAGE - 1ULL);
    CHECK(mm_user_region_remove(CTX_A, base, 0xFFFFFu * PAGE) == 0, "the region is removed");
    CHECK(paging_virt_to_phys_in_root(g_a->root_table, base) == 0 &&
              paging_virt_to_phys_in_root(g_a->root_table, far) == 0,
          "its touched pages are unmapped");
    CHECK(!pfa_page_in_use(first_frame) && !pfa_page_in_use(far_frame & ~(PAGE - 1ULL)),
          "and their frames are freed");
    CHECK(pfa_free_bytes() >= free_before - 8 * PAGE,
          "nothing but page tables of the far page stays allocated");

    /* Teardown frees what a process leaves mapped. */
    const uint32_t ctx_c = 23u;
    const uint64_t free_before_c = pfa_free_bytes();
    mm_context_t* c = mm_context_create(ctx_c);
    CHECK(c != 0, "a third context");
    CHECK(mm_user_region_reserve(ctx_c, window, 0x100000u * PAGE, 64, rw, MEM_REGION_HEAP, &base) ==
              0,
          "it reserves 64 pages");
    int touched = 1;
    for (uint64_t i = 0; i < 40; ++i) {
        touched = touched && mm_user_write(ctx_c, base + i * PAGE, text, 1) == 0;
    }
    CHECK(touched, "and touches 40 of them");
    CHECK(mm_context_destroy(ctx_c) == 0, "the context is destroyed");
    CHECK(pfa_free_bytes() == free_before_c, "and every frame it took is free again");
}

/* The cost of removing an anonymous region and of destroying its context is
 * bounded by the pages that were touched, not by the reservation: a process
 * that reserves 4 GiB and touches two pages pays for two.  The touched pages
 * come from the page-table walk (paging_collect_4k_in_root), not from one
 * translation per page. */
static void s_freeing_an_anonymous_region_costs_what_was_touched(void) {
    const uint64_t window = MM_USER_NATIVE_HEAP_BASE;
    const uint32_t rw = MEM_REGION_FLAG_READ | MEM_REGION_FLAG_WRITE | MEM_REGION_FLAG_USER;
    const uint64_t pages = 0xFFFFFu;
    const char byte = 'k';
    uint64_t base = 0;
    const uint64_t free_before = pfa_free_bytes();

    CHECK(mm_user_region_reserve(
              CTX_A, window, 0x100000u * PAGE, pages, rw, MEM_REGION_HEAP, &base) == 0,
          "nearly 4 GiB are reserved");
    CHECK(mm_user_write(CTX_A, base, &byte, 1) == 0 &&
              mm_user_write(CTX_A, base + (pages - 1) * PAGE, &byte, 1) == 0,
          "the first and the last page are touched");
    uint64_t steps = atomic_load(&g_range_unmap_steps);
    uint64_t calls = atomic_load(&g_unmap_pages_calls);
    uint64_t named = atomic_load(&g_unmap_pages_named);
    uint64_t translations = atomic_load(&g_translations);
    uint64_t collected = atomic_load(&g_collected);
    CHECK(mm_user_region_remove(CTX_A, base, pages * PAGE) == 0, "the region is removed");
    CHECK(atomic_load(&g_range_unmap_steps) == steps, "no range unmap walks the reservation");
    CHECK(atomic_load(&g_unmap_pages_calls) == calls + 1 &&
              atomic_load(&g_unmap_pages_named) == named + 2,
          "one unmap names the two touched pages");
    CHECK(atomic_load(&g_collected) == collected + 2, "the walk finds the two touched pages");
    /* Both by the fake unmap's own freed-frame check. */
    CHECK(atomic_load(&g_translations) == translations + 2,
          "and the removal translates no page itself");
    CHECK(pfa_free_bytes() == free_before, "both frames are free again");

    /* 70 pages spread over the reservation: three batches of at most 32. */
    CHECK(mm_user_region_reserve(
              CTX_A, window, 0x100000u * PAGE, pages, rw, MEM_REGION_HEAP, &base) == 0,
          "reserved again");
    int touched = 1;
    for (uint64_t i = 0; i < 70; ++i) {
        touched = touched && mm_user_write(CTX_A, base + i * 14000u * PAGE, &byte, 1) == 0;
    }
    CHECK(touched, "70 scattered pages are touched");
    CHECK(pfa_free_bytes() == free_before - 70 * PAGE, "each has a frame");
    steps = atomic_load(&g_range_unmap_steps);
    calls = atomic_load(&g_unmap_pages_calls);
    named = atomic_load(&g_unmap_pages_named);
    translations = atomic_load(&g_translations);
    collected = atomic_load(&g_collected);
    uint64_t collect_calls = atomic_load(&g_collect_calls);
    atomic_store(&g_unmapped_a_freed_frame, 0);
    CHECK(mm_user_region_remove(CTX_A, base, pages * PAGE) == 0, "the region is removed");
    CHECK(atomic_load(&g_unmap_pages_calls) == calls + 3 &&
              atomic_load(&g_unmap_pages_named) == named + 70,
          "in batches of 32, 32 and 6 pages");
    CHECK(atomic_load(&g_collected) == collected + 70 &&
              atomic_load(&g_collect_calls) == collect_calls + 3,
          "each batch one walk step");
    CHECK(atomic_load(&g_range_unmap_steps) == steps &&
              atomic_load(&g_translations) == translations + 70,
          "at a cost of the 70 pages");
    CHECK(!atomic_load(&g_unmapped_a_freed_frame),
          "every batch is unmapped before any of its frames is freed");
    int unmapped = 1;
    for (uint64_t i = 0; i < 70; ++i) {
        unmapped =
            unmapped && paging_virt_to_phys_in_root(g_a->root_table, base + i * 14000u * PAGE) == 0;
    }
    CHECK(unmapped, "no touched page stays mapped");
    CHECK(pfa_free_bytes() == free_before, "and all 70 frames are free");
    CHECK(pfa_quarantined_pages() == 0, "none of them was written after it was freed");

    /* A walk call may return no page before the range ends (its step budget
     * ran out over empty page tables); the removal carries on to the end. */
    CHECK(mm_user_region_reserve(
              CTX_A, window, 0x100000u * PAGE, pages, rw, MEM_REGION_HEAP, &base) == 0,
          "reserved once more");
    touched = 1;
    for (uint64_t i = 0; i < 70; ++i) {
        touched = touched && mm_user_write(CTX_A, base + i * 14000u * PAGE, &byte, 1) == 0;
    }
    CHECK(touched, "70 scattered pages are touched again");
    named = atomic_load(&g_unmap_pages_named);
    atomic_store(&g_collect_empty_early, 0);
    atomic_store(&g_collect_window, 4096u * PAGE);
    CHECK(mm_user_region_remove(CTX_A, base, pages * PAGE) == 0,
          "the region is removed by walk calls that each see 16 MiB");
    atomic_store(&g_collect_window, 0);
    CHECK(atomic_load(&g_collect_empty_early) > 0,
          "some of them return no page before the end of the range");
    CHECK(atomic_load(&g_unmap_pages_named) == named + 70, "every touched page is unmapped");
    CHECK(pfa_free_bytes() == free_before, "and every frame is free again");

    /* Teardown: the same bound, with no unmap at all. */
    const uint32_t ctx_d = 24u;
    mm_context_t* d = mm_context_create(ctx_d);
    CHECK(d != 0, "a context of its own");
    CHECK(mm_user_region_reserve(
              ctx_d, window, 0x100000u * PAGE, pages, rw, MEM_REGION_HEAP, &base) == 0 &&
              mm_user_write(ctx_d, base, &byte, 1) == 0 &&
              mm_user_write(ctx_d, base + (pages - 1) * PAGE, &byte, 1) == 0,
          "reserves nearly 4 GiB and touches two pages");
    calls = atomic_load(&g_unmap_pages_calls);
    steps = atomic_load(&g_range_unmap_steps);
    translations = atomic_load(&g_translations);
    collected = atomic_load(&g_collected);
    CHECK(mm_context_destroy(ctx_d) == 0, "the context is destroyed");
    CHECK(atomic_load(&g_collected) == collected + 2 &&
              atomic_load(&g_translations) == translations &&
              atomic_load(&g_unmap_pages_calls) == calls &&
              atomic_load(&g_range_unmap_steps) == steps,
          "teardown walks to the two touched pages and unmaps nothing");
    CHECK(pfa_free_bytes() == free_before, "and frees their frames");
}

/* Two threads of a process touching the same untouched anonymous pages: each
 * page ends up with exactly one frame, whichever of a fault and an
 * mm_user_access gets there first. */
typedef struct {
    uint64_t base;
    uint64_t pages;
    int cpu;
    int through_accessor;
    _Atomic uint64_t failures;
} anon_toucher_t;

/* Both threads start their walk together (macOS has no pthread barrier). */
static atomic_int g_anon_go;

static void* anon_toucher(void* arg) {
    anon_toucher_t* t = (anon_toucher_t*)arg;
    g_host_cpu_local = &g_cpus[t->cpu];
    while (!atomic_load(&g_anon_go)) {
    }
    for (uint64_t i = 0; i < t->pages; ++i) {
        uint64_t page = t->base + i * PAGE;
        if (t->through_accessor) {
            uint8_t mark = (uint8_t)(i | 1u);
            if (mm_user_write(CTX_A, page + 9, &mark, 1) != 0) {
                atomic_fetch_add(&t->failures, 1);
            }
        } else if (mm_handle_page_fault(CTX_A, page, MM_FAULT_USER | MM_FAULT_WRITE, 0) != 0) {
            atomic_fetch_add(&t->failures, 1);
        }
    }
    return 0;
}

static void anon_race(int second_through_accessor, const char* what) {
    const uint32_t rw = MEM_REGION_FLAG_READ | MEM_REGION_FLAG_WRITE | MEM_REGION_FLAG_USER;
    /* Within the page-table model's MODEL_PTES entries. */
    const uint64_t pages = 300;
    uint64_t base = 0;
    const uint64_t free_before = pfa_free_bytes();
    CHECK(
        mm_user_region_reserve(
            CTX_A, MM_USER_NATIVE_HEAP_BASE, 0x100000u * PAGE, pages, rw, MEM_REGION_HEAP, &base) ==
            0,
        what);
    anon_toucher_t one = {.base = base, .pages = pages, .cpu = 1, .through_accessor = 0};
    anon_toucher_t two = {
        .base = base, .pages = pages, .cpu = 2, .through_accessor = second_through_accessor};
    pthread_t a;
    pthread_t b;
    atomic_store(&g_anon_go, 0);
    pthread_create(&a, 0, anon_toucher, &one);
    pthread_create(&b, 0, anon_toucher, &two);
    atomic_store(&g_anon_go, 1);
    pthread_join(a, 0);
    pthread_join(b, 0);
    CHECK(atomic_load(&one.failures) == 0 && atomic_load(&two.failures) == 0,
          "every touch of both threads succeeds");
    CHECK(pfa_free_bytes() == free_before - pages * PAGE, "each page has exactly one frame");
    if (second_through_accessor) {
        int kept = 1;
        for (uint64_t i = 0; i < pages; ++i) {
            uint8_t mark = 0;
            kept = kept && mm_user_read(CTX_A, &mark, base + i * PAGE + 9, 1) == 0 &&
                   mark == (uint8_t)(i | 1u);
        }
        CHECK(kept, "and no write was lost to a frame the fault replaced");
    }
    CHECK(mm_user_region_remove(CTX_A, base, pages * PAGE) == 0, "the region is removed");
    CHECK(pfa_free_bytes() == free_before, "and no frame leaked");
}

static void s_two_threads_touching_one_anonymous_page_share_one_frame(void) {
    for (int round = 0; round < 8; ++round) {
        anon_race(0, "two threads fault the same 300 untouched pages");
        anon_race(1, "a fault races mm_user_access on the same 300 untouched pages");
    }
}

/* Removal while the kernel holds an anonymous page through mm_user_access:
 * the frame stays allocated, unpoisoned, until the access ends. */
typedef struct {
    uint64_t base;
    uint64_t frame;
    int32_t remove_rc;
    int in_use_during;
    int poisoned_during;
} anon_remove_t;

static int32_t remove_the_region_under_the_access(void* arg, void* piece, uint64_t offset,
                                                  uint64_t len) {
    (void)offset;
    anon_remove_t* r = (anon_remove_t*)arg;
    uint8_t* bytes = (uint8_t*)piece;
    memset(bytes, 0xB1, (size_t)len);
    r->remove_rc = mm_user_region_remove(CTX_A, r->base, 4 * PAGE);
    r->in_use_during = pfa_page_in_use(r->frame);
    uint64_t word = 0;
    memcpy(&word, g_ram + r->frame + 512, sizeof(word));
    r->poisoned_during = word == PFA_POISON_PATTERN;
    memset(bytes, 0xB2, (size_t)len);
    return 0;
}

static void s_removing_an_anonymous_region_does_not_free_a_held_frame(void) {
    const uint32_t rw = MEM_REGION_FLAG_READ | MEM_REGION_FLAG_WRITE | MEM_REGION_FLAG_USER;
    anon_remove_t r = {0};
    const char byte = 'h';
    const uint64_t free_before = pfa_free_bytes();
    CHECK(mm_user_region_reserve(
              CTX_A, MM_USER_NATIVE_HEAP_BASE, 0x100000u * PAGE, 4, rw, MEM_REGION_HEAP, &r.base) ==
                  0 &&
              mm_user_write(CTX_A, r.base, &byte, 1) == 0,
          "an anonymous page is touched");
    r.frame = paging_virt_to_phys_in_root(g_a->root_table, r.base) & ~(PAGE - 1);
    CHECK(mm_user_access(
              CTX_A, r.base, PAGE, MEM_REGION_FLAG_WRITE, remove_the_region_under_the_access, &r) ==
              0,
          "the access completes");
    CHECK(r.remove_rc == 0, "the removal under it succeeds");
    CHECK(r.in_use_during == 1 && !r.poisoned_during,
          "the frame stays allocated and unpoisoned while the access holds it");
    CHECK(pfa_page_in_use(r.frame) == 0 && pfa_free_bytes() == free_before,
          "once the access is over the frame is free");
    CHECK(pfa_quarantined_pages() == 0, "no frame was written after it was freed");
    CHECK(mm_user_write(CTX_A, r.base, &byte, 1) == WASMOS_ERR_KERNEL_BAD_POINTER,
          "the range is no longer permitted");
}

/* The slab refuses every request while this is set (stubs_slab.c), so kmem
 * serves a container element from its early arena or not at all. */
static atomic_int g_slab_refuses;

int stubs_slab_refuse(size_t size) {
    (void)size;
    return atomic_load(&g_slab_refuses);
}

/* A touch needs a frame and nothing else: the page table is the only record
 * of it.  With the slab refusing every request and kmem's early arena drained,
 * so that kmem can serve nothing, a touch with a free frame still succeeds. */
static void s_an_anonymous_touch_asks_kmem_for_nothing(void) {
    const uint32_t rw = MEM_REGION_FLAG_READ | MEM_REGION_FLAG_WRITE | MEM_REGION_FLAG_USER;
    uint64_t base = 0;
    char back = 1;
    const char byte = 'r';
    const uint64_t free_before = pfa_free_bytes();
    CHECK(mm_user_region_reserve(
              CTX_A, MM_USER_NATIVE_HEAP_BASE, 0x100000u * PAGE, 8, rw, MEM_REGION_HEAP, &base) ==
                  0 &&
              mm_user_write(CTX_A, base, &byte, 1) == 0,
          "an anonymous region with one touched page");

    /* kmem serves a request the slab refuses from a frame, then from the arena
     * (kmem.c): with every frame held it falls through to the arena, which is
     * drained here. */
    uint64_t count = pfa_free_bytes() / PAGE;
    uint64_t* held = (uint64_t*)calloc(count, sizeof(uint64_t));
    uint64_t n = 0;
    while (n < count) {
        uint64_t frame = pfa_alloc_pages(1);
        if (!frame) {
            break;
        }
        held[n++] = frame;
    }
    atomic_store(&g_slab_refuses, 1);
    while (container_alloc(16) != 0) {
    }
    CHECK(container_alloc(16) == 0, "kmem has nothing left to give");
    CHECK(n >= 3, "frames are held");
    for (int i = 0; i < 3; ++i) {
        pfa_free_pages(held[--n], 1);
    }
    CHECK(pfa_free_bytes() == 3 * PAGE, "three frames are free");
    CHECK(mm_handle_page_fault(CTX_A, base + PAGE, MM_FAULT_USER | MM_FAULT_WRITE, 0) == 0,
          "a fault on an untouched page is resolved");
    CHECK(mm_user_read(CTX_A, &back, base + 2 * PAGE, 1) == 0 && back == 0 &&
              mm_user_write(CTX_A, base + 3 * PAGE, &byte, 1) == 0,
          "and so are a read and a write");
    CHECK(pfa_free_bytes() == 0, "each took one frame");
    CHECK(mm_user_write(CTX_A, base + 4 * PAGE, &byte, 1) ==
              WASMOS_ERR_KERNEL_USER_PAGE_UNAVAILABLE,
          "a fourth touch, with no frame left, is refused");
    atomic_store(&g_slab_refuses, 0);

    for (uint64_t i = 0; i < n; ++i) {
        pfa_free_pages(held[i], 1);
    }
    free(held);
    const uint64_t named = atomic_load(&g_unmap_pages_named);
    CHECK(mm_user_region_remove(CTX_A, base, 8 * PAGE) == 0, "the region is removed");
    CHECK(atomic_load(&g_unmap_pages_named) == named + 4, "its four touched pages are unmapped");
    CHECK(pfa_free_bytes() == free_before, "and nothing leaked");
}

/* With no free frame a touch is refused and leaves nothing behind. */
static void s_an_anonymous_touch_without_a_free_frame_is_refused(void) {
    const uint32_t rw = MEM_REGION_FLAG_READ | MEM_REGION_FLAG_WRITE | MEM_REGION_FLAG_USER;
    uint64_t base = 0;
    char back = 1;
    const char byte = 'e';
    const uint64_t free_before = pfa_free_bytes();
    CHECK(mm_user_region_reserve(
              CTX_A, MM_USER_NATIVE_HEAP_BASE, 0x100000u * PAGE, 8, rw, MEM_REGION_HEAP, &base) ==
                  0 &&
              mm_user_write(CTX_A, base, &byte, 1) == 0,
          "an anonymous region with one touched page");

    uint64_t count = pfa_free_bytes() / PAGE;
    uint64_t* held = (uint64_t*)calloc(count, sizeof(uint64_t));
    uint64_t n = 0;
    while (n < count) {
        uint64_t frame = pfa_alloc_pages(1);
        if (!frame) {
            break;
        }
        held[n++] = frame;
    }
    CHECK(pfa_free_bytes() == 0, "every frame is taken");
    CHECK(mm_handle_page_fault(CTX_A, base + PAGE, MM_FAULT_USER | MM_FAULT_WRITE, 0) != 0,
          "a fault on an untouched page is not resolved");
    CHECK(mm_user_read(CTX_A, &back, base + 2 * PAGE, 1) ==
                  WASMOS_ERR_KERNEL_USER_PAGE_UNAVAILABLE &&
              back == 1,
          "a read of one is USER_PAGE_UNAVAILABLE");
    CHECK(mm_user_write(CTX_A, base + 3 * PAGE, &byte, 1) ==
              WASMOS_ERR_KERNEL_USER_PAGE_UNAVAILABLE,
          "and so is a write");
    CHECK(mm_user_read(CTX_A, &back, base, 1) == 0 && back == 'e',
          "the page touched before is still reached");
    CHECK(paging_virt_to_phys_in_root(g_a->root_table, base + PAGE) == 0 &&
              paging_virt_to_phys_in_root(g_a->root_table, base + 2 * PAGE) == 0 &&
              paging_virt_to_phys_in_root(g_a->root_table, base + 3 * PAGE) == 0,
          "the refused pages are not mapped");
    for (uint64_t i = 0; i < n; ++i) {
        pfa_free_pages(held[i], 1);
    }
    free(held);

    CHECK(mm_user_write(CTX_A, base + PAGE, &byte, 1) == 0, "with frames back the touch succeeds");
    const uint64_t named = atomic_load(&g_unmap_pages_named);
    CHECK(mm_user_region_remove(CTX_A, base, 8 * PAGE) == 0, "the region is removed");
    CHECK(atomic_load(&g_unmap_pages_named) == named + 2,
          "the refused touches mapped nothing: two pages are unmapped");
    CHECK(pfa_free_bytes() == free_before, "and nothing leaked");
}

int main(void) {
    g_host_cpu_local = &g_cpus[0];
    g_ram = (uint8_t*)calloc(1, WINDOW_BYTES);
    if (!g_ram) {
        printf("out of host memory\n");
        return 1;
    }

    typedef struct {
        uint32_t Type;
        uint64_t PhysicalStart;
        uint64_t VirtualStart;
        uint64_t NumberOfPages;
        uint64_t Attribute;
    } efi_desc_t;
    static efi_desc_t map[1];
    static boot_info_t boot_info;
    map[0].Type = 7; /* EfiConventionalMemory */
    map[0].PhysicalStart = MAP_BASE;
    map[0].NumberOfPages = MAP_PAGES;
    boot_info.memory_map = map;
    boot_info.memory_map_size = sizeof(map[0]);
    boot_info.memory_desc_size = sizeof(map[0]);
    mm_init(&boot_info);

    printf("test_mm_user_access\n");
    g_a = mm_context_create(CTX_A);
    g_b = mm_context_create(CTX_B);
    if (!g_a || !g_b || mm_context_region_for_type(g_a, MEM_REGION_HEAP, &g_a_heap) != 0) {
        printf("  [FAIL] the contexts could not be set up\n");
        return 1;
    }

    /* In a fixed order: later cases use regions earlier ones added. */
    s_a_permitted_range_is_read_and_written_in_its_frame();
    s_refused_ranges_reach_no_callback();
    s_another_contexts_range_is_refused();
    s_region_flags_gate_the_access();
    s_an_unmapped_permitted_page_is_demand_mapped();
    s_a_region_without_backing_is_unavailable();
    s_a_page_crossing_range_arrives_one_piece_per_frame();
    s_a_callbacks_value_stops_the_walk();
    s_a_read_only_page_in_a_writable_region_is_not_written();
    s_device_memory_is_refused_not_dereferenced();
    s_a_frame_at_the_reference_limit_is_unavailable_not_a_violation();
    s_a_copy_whose_kernel_buffer_aliases_the_user_frame_is_overlap_safe();
    s_the_x86_64_leaf_entry_decides_the_access();
    s_the_aarch64_leaf_descriptor_decides_the_access();
    s_the_x86_64_walk_reads_only_present_tables();
    s_the_aarch64_walk_reads_only_present_tables();
    s_a_sibling_unmap_during_the_access_does_not_free_the_held_frame();
    s_concurrent_unmaps_never_leave_a_write_in_a_freed_frame();
    s_a_user_mutex_state_straddling_two_pages_round_trips();
    s_a_placed_region_is_reached_and_removed();
    s_a_region_placed_at_its_link_address_is_checked();
    s_a_reserved_region_takes_frames_only_when_touched();
    s_freeing_an_anonymous_region_costs_what_was_touched();
    s_two_threads_touching_one_anonymous_page_share_one_frame();
    s_removing_an_anonymous_region_does_not_free_a_held_frame();
    s_an_anonymous_touch_without_a_free_frame_is_refused();
    /* Last: it drains kmem's early arena, which has no reclaim. */
    s_an_anonymous_touch_asks_kmem_for_nothing();

    CHECK(atomic_load(&g_root_switches) == 0, "no access switched the root table");
    printf("%d/%d checks passed\n", g_checks - g_failures, g_checks);
    return g_failures ? 1 : 0;
}
