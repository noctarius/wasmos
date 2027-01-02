/* physmem.c - Physical page frame allocator.
 *
 * Two allocator structures, not one bitmap: g_ranges is a sorted list of FREE
 * extents (allocation carves from it, freeing merges back into it), and
 * g_refcount is a per-frame byte reference count used to catch double frees
 * and to let several owners pin the same frame.  Both are derived from the UEFI memory map, taking
 * EfiConventionalMemory plus the boot-services code/data regions the firmware
 * no longer needs after ExitBootServices (is_usable).  The kernel image and the
 * AP trampoline page are carved out of the free list by pfa_init; everything the
 * firmware did not report as usable (ACPI tables, MMIO, runtime services) is
 * simply never added.
 *
 * Two lists answer questions about the original map, not the free list:
 * g_ram_ranges holds every RAM run the physmap maps (pfa_range_overlaps_ram),
 * g_acpi_ranges the firmware ACPI extents (pfa_range_is_firmware_table).
 *
 * Poisoning (docs/architecture/06-memory-management.md, Frame Poisoning and
 * Violations): once pfa_poison_enable runs, a frame whose last reference drops
 * is filled with PFA_POISON_PATTERN through the physmap before it rejoins the
 * free list, and g_poisoned records that it holds the pattern. Allocation
 * checks the pattern in every frame it hands out that holds it; a frame found
 * changed is quarantined. A quarantined frame carries PFA_REF_QUARANTINED: it
 * is never on the free list, and frees and pins of it do nothing.
 *
 * A double free, a pin of a free frame and a pin past PFA_REF_MAX are
 * violations. In kernel context they panic; while the CPU serves a process
 * (frame_violation.h) the frame is quarantined, one line is logged and the
 * process is killed. */
#include "physmem.h"
#include "frame_violation.h"
#include "paging.h"
#include "klog.h"
#include "kpanic.h"
#include "sync/spinlock.h"
#include "string.h"
#ifndef WASMOS_PHYSMEM_TEST_SEAMS
#include "physmap.h"
#endif

#define PAGE_SIZE 0x1000ULL

/*
 * Small static array covering the first 64 MB of physical RAM.
 * Active from the moment physmem.c is loaded, before the EFI memory map
 * is available. pfa_upgrade_refcount() replaces it with a correctly-sized
 * dynamic allocation once the map has been scanned.
 */
#define PFA_STATIC_TRACKED_PAGES (64ULL * 1024 * 1024 / 4096) /* 16384 pages, 16 KB BSS */
static uint8_t g_refcount_static[PFA_STATIC_TRACKED_PAGES];

static uint8_t* g_refcount = g_refcount_static;
static uint64_t g_tracked_pages = PFA_STATIC_TRACKED_PAGES;
/* The frame the dynamic refcount array starts at, 0 while g_refcount is the
 * static one; pfa_tables_to_physmap re-derives g_refcount from it. */
static uint64_t g_refcount_phys;

/* A frame's count is 0 (free), 1..PFA_REF_MAX (references held), or
 * PFA_REF_QUARANTINED (never reused, frees and pins ignored). */
#define PFA_REF_MAX 254u
#define PFA_REF_QUARANTINED 255u

/* One bit per tracked frame: set while a free frame holds the poison pattern.
 * Written with atomic byte operations, because one byte covers eight frames
 * whose owners run on different CPUs; a bit itself changes only while its frame
 * belongs to nobody (freed, not yet handed out) or to the allocation checking
 * it. Sized and moved with g_refcount. */
static uint8_t g_poisoned_static[PFA_STATIC_TRACKED_PAGES / 8u];
static uint8_t* g_poisoned = g_poisoned_static;
/* Set once by pfa_poison_enable; frames are reached through the physmap. */
static uint8_t g_poison_live;
/* Frames quarantined since boot, under g_pfa_lock. */
static uint64_t g_quarantined;

#define PFA_BUG(msg, addr)                                                                         \
    do {                                                                                           \
        klog_printf("[pfa] BUG: " msg " phys=0x%016llX\n", (unsigned long long)(addr));            \
        kpanic(msg, (uintptr_t)addr, 0ULL);                                                        \
    } while (0)

#define EFI_MEMORY_TYPE_LOADER_CODE 1
#define EFI_MEMORY_TYPE_LOADER_DATA 2
#define EFI_MEMORY_TYPE_BOOT_SERVICES_CODE 3
#define EFI_MEMORY_TYPE_BOOT_SERVICES_DATA 4
#define EFI_MEMORY_TYPE_RUNTIME_SERVICES_CODE 5
#define EFI_MEMORY_TYPE_RUNTIME_SERVICES_DATA 6
#define EFI_MEMORY_TYPE_CONVENTIONAL 7
#define EFI_MEMORY_TYPE_ACPI_RECLAIM 9
#define EFI_MEMORY_TYPE_ACPI_NVS 10
#define EFI_MEMORY_TYPE_PERSISTENT 14

typedef struct {
    uint64_t base;
    uint64_t pages;
} pfa_range_t;

typedef struct {
    uint32_t Type;
    uint64_t PhysicalStart;
    uint64_t VirtualStart;
    uint64_t NumberOfPages;
    uint64_t Attribute;
} efi_memory_descriptor_t;

/* The free-extent list. pfa_init scans the memory map into the static boot
 * table, then moves the list into a table sized for the worst case, so that no
 * free and no split can find it full: free extents are disjoint and never
 * adjacent (adjacent ones merge), so between any two there is at least one
 * allocated frame, and an extent of `p` free-list pages holds at most
 * ceil(p / 2) of them. A full table therefore means a frame freed that never
 * came from this allocator, which is a bug and panics, never a silent loss. */
#define PFA_BOOT_RANGES 128u
static pfa_range_t g_ranges_boot[PFA_BOOT_RANGES];
static pfa_range_t* g_ranges = g_ranges_boot;
/* The frame the worst-case extent table starts at, 0 while g_ranges is the
 * boot table; pfa_tables_to_physmap re-derives g_ranges from it. */
static uint64_t g_ranges_phys;
static uint32_t g_range_capacity = PFA_BOOT_RANGES;
static uint32_t g_range_count;
static ksync_spinlock_t g_pfa_lock;
static uint64_t g_initial_total_pages;

/* The RAM runs of the memory map exactly as the physmap maps them
 * (pfa_for_each_physmap_range): every system-memory type, adjacent descriptors
 * merged, in map order. Kept apart from g_ranges, which is the FREE list and
 * shrinks as pages are handed out: pfa_range_overlaps_ram asks "is this
 * address system memory?", which only the original map answers. pfa_init sizes
 * the table to the map and fills it once; it is read without the lock
 * afterwards. */
static pfa_range_t* g_ram_ranges;
/* The frame the RAM-run table starts at, 0 while there is none;
 * pfa_tables_to_physmap re-derives g_ram_ranges from it. */
static uint64_t g_ram_ranges_phys;
static uint64_t g_ram_range_count;

/* The firmware's ACPI table extents (EfiACPIReclaimMemory, EfiACPIMemoryNVS) as
 * the memory map reported them, adjacent extents merged. Never part of the free
 * list; pfa_range_is_firmware_table answers from it. */
static pfa_range_t g_acpi_ranges[32];
static uint32_t g_acpi_range_count;

extern uint8_t __kernel_start;
extern uint8_t __kernel_end;

#ifndef WASMOS_PHYSMEM_TEST_SEAMS
uint64_t kernel_virt_to_phys(uint64_t virt) {
    return kernel_virt_to_phys_in(
        virt, addr_cast(uint64_t, &__kernel_start), addr_cast(uint64_t, &__kernel_end));
}
#endif

#ifdef WASMOS_PHYSMEM_TEST_SEAMS
/* Supplied by the host test: backs the fake physical map with host memory. */
void* physmem_test_phys_ptr(uint64_t phys);
#endif

/* The violation that ended a free or pin, reported after g_pfa_lock is released:
 * the log line and the kill both take locks of their own. */
typedef struct {
    const char* check;
    uint64_t phys;
    uint32_t pid;
} pfa_violation_t;

/* Bootstrap-window pointer to the physical frame `phys`, for pfa_init's own
 * tables, which run before paging_init builds the physmap: `phys` must lie
 * below KERNEL_BOOTSTRAP_WINDOW_BYTES. Valid only until paging_init loads the
 * kernel's tables; pfa_tables_to_physmap then moves the tables to
 * pfa_physmap_ptr. */
static void* pfa_phys_ptr(uint64_t phys) {
#ifdef WASMOS_PHYSMEM_TEST_SEAMS
    return physmem_test_phys_ptr(phys);
#else
    return ptr_cast(void, phys + KERNEL_HIGHER_HALF_BASE);
#endif
}

/* Physmap pointer to the physical frame `phys`, valid once paging_init has
 * built the physmap. */
static void* pfa_physmap_ptr(uint64_t phys) {
#ifdef WASMOS_PHYSMEM_TEST_SEAMS
    return physmem_test_phys_ptr(phys);
#else
    return phys_to_virt(phys);
#endif
}

/* Kernel pointer to the frame `phys`, for poisoning: through the physmap, so
 * valid only once paging_init has built it (pfa_poison_enable). */
static uint64_t* pfa_frame_words(uint64_t phys) {
#ifdef WASMOS_PHYSMEM_TEST_SEAMS
    return (uint64_t*)physmem_test_phys_ptr(phys);
#else
    return (uint64_t*)phys_to_virt(phys);
#endif
}

/* Whether the frame `phys` takes part in poisoning: tracked, so it has a bit,
 * and (in the kernel) inside the physmap. */
static int pfa_frame_poisonable(uint64_t phys) {
    if ((phys >> 12) >= g_tracked_pages) {
        return 0;
    }
#ifdef WASMOS_PHYSMEM_TEST_SEAMS
    return 1;
#else
    return phys + PAGE_SIZE <= KERNEL_PHYSMAP_BYTES;
#endif
}

static int pfa_poison_bit(uint64_t idx) {
    return (__atomic_load_n(&g_poisoned[idx >> 3], __ATOMIC_RELAXED) >> (idx & 7u)) & 1u;
}

static void pfa_poison_bit_set(uint64_t idx, int on) {
    uint8_t mask = (uint8_t)(1u << (idx & 7u));
    if (on) {
        __atomic_fetch_or(&g_poisoned[idx >> 3], mask, __ATOMIC_RELAXED);
    } else {
        __atomic_fetch_and(&g_poisoned[idx >> 3], (uint8_t)~mask, __ATOMIC_RELAXED);
    }
}

static void pfa_poison_frame(uint64_t phys) {
    uint64_t* words = pfa_frame_words(phys);
    for (uint64_t i = 0; i < PAGE_SIZE / 8u; ++i) {
        words[i] = PFA_POISON_PATTERN;
    }
}

/* Whether the poisoned frame `phys` was written since it was poisoned; on 1,
 * *out_offset and *out_found name the first word that differs. */
static int pfa_frame_changed(uint64_t phys, uint64_t* out_offset, uint64_t* out_found) {
    const uint64_t* words = pfa_frame_words(phys);
    for (uint64_t i = 0; i < PAGE_SIZE / 8u; ++i) {
        if (words[i] != PFA_POISON_PATTERN) {
            *out_offset = i * 8u;
            *out_found = words[i];
            return 1;
        }
    }
    return 0;
}

static int is_usable(uint32_t type) {
    return type == EFI_MEMORY_TYPE_CONVENTIONAL || type == EFI_MEMORY_TYPE_BOOT_SERVICES_CODE ||
           type == EFI_MEMORY_TYPE_BOOT_SERVICES_DATA;
}

static void add_range(uint64_t base, uint64_t pages) {
    if (pages == 0 || g_range_count >= g_range_capacity) {
        return;
    }
    if (base == 0) {
        if (pages <= 1) {
            return;
        }
        base += PAGE_SIZE;
        pages -= 1;
    }
    g_initial_total_pages += pages;
    if (g_range_count > 0) {
        pfa_range_t* prev = &g_ranges[g_range_count - 1];
        uint64_t prev_end = prev->base + prev->pages * PAGE_SIZE;
        if (prev_end == base) {
            prev->pages += pages;
            return;
        }
    }
    g_ranges[g_range_count].base = base;
    g_ranges[g_range_count].pages = pages;
    g_range_count++;
}

/* Record a firmware ACPI extent. An extent that does not fit is dropped, which
 * only makes pfa_range_is_firmware_table refuse more: the list answers "is this
 * certainly a firmware table?", so a subset is safe. */
static void add_acpi_range(uint64_t base, uint64_t pages) {
    if (pages == 0) {
        return;
    }
    if (g_acpi_range_count > 0) {
        pfa_range_t* prev = &g_acpi_ranges[g_acpi_range_count - 1];
        if (prev->base + prev->pages * PAGE_SIZE == base) {
            prev->pages += pages;
            return;
        }
    }
    if (g_acpi_range_count >= (sizeof(g_acpi_ranges) / sizeof(g_acpi_ranges[0]))) {
        return;
    }
    g_acpi_ranges[g_acpi_range_count].base = base;
    g_acpi_ranges[g_acpi_range_count].pages = pages;
    g_acpi_range_count++;
}

static void reserve_range(uint64_t base, uint64_t size) {
    if (size == 0) {
        return;
    }
    uint64_t start = base & ~(PAGE_SIZE - 1ULL);
    uint64_t end = (base + size + PAGE_SIZE - 1ULL) & ~(PAGE_SIZE - 1ULL);
    if (end <= start) {
        return;
    }

    uint32_t i = 0;
    while (i < g_range_count) {
        pfa_range_t* range = &g_ranges[i];
        uint64_t range_start = range->base;
        uint64_t range_end = range->base + range->pages * PAGE_SIZE;
        if (end <= range_start || start >= range_end) {
            i++;
            continue;
        }

        if (start <= range_start && end >= range_end) {
            for (uint32_t j = i; j + 1 < g_range_count; ++j) {
                g_ranges[j] = g_ranges[j + 1];
            }
            g_range_count--;
            continue;
        }

        if (start > range_start && end < range_end) {
            if (g_range_count >= g_range_capacity) {
                range->pages = (start - range_start) / PAGE_SIZE;
                return;
            }
            uint64_t tail_pages = (range_end - end) / PAGE_SIZE;
            for (uint32_t j = g_range_count; j > i + 1; --j) {
                g_ranges[j] = g_ranges[j - 1];
            }
            g_ranges[i + 1].base = end;
            g_ranges[i + 1].pages = tail_pages;
            range->pages = (start - range_start) / PAGE_SIZE;
            g_range_count++;
            i += 2;
            continue;
        }

        if (start <= range_start) {
            range->base = end;
            range->pages = (range_end - end) / PAGE_SIZE;
            i++;
            continue;
        }

        range->pages = (start - range_start) / PAGE_SIZE;
        i++;
    }
}

static void pfa_insert_range(uint64_t base, uint64_t pages) {
    if (base == 0 || pages == 0) {
        return;
    }
    uint32_t insert = 0;
    while (insert < g_range_count && g_ranges[insert].base < base) {
        insert++;
    }

    if (g_range_count >= g_range_capacity) {
        PFA_BUG("free-extent table full", base);
    }

    for (uint32_t i = g_range_count; i > insert; --i) {
        g_ranges[i] = g_ranges[i - 1];
    }
    g_ranges[insert].base = base;
    g_ranges[insert].pages = pages;
    g_range_count++;

    if (insert > 0) {
        pfa_range_t* prev = &g_ranges[insert - 1];
        if (prev->base + prev->pages * PAGE_SIZE == g_ranges[insert].base) {
            prev->pages += g_ranges[insert].pages;
            for (uint32_t i = insert; i + 1 < g_range_count; ++i) {
                g_ranges[i] = g_ranges[i + 1];
            }
            g_range_count--;
            insert--;
        }
    }

    if (insert + 1 < g_range_count) {
        pfa_range_t* cur = &g_ranges[insert];
        pfa_range_t* next = &g_ranges[insert + 1];
        if (cur->base + cur->pages * PAGE_SIZE == next->base) {
            cur->pages += next->pages;
            for (uint32_t i = insert + 1; i + 1 < g_range_count; ++i) {
                g_ranges[i] = g_ranges[i + 1];
            }
            g_range_count--;
        }
    }
}

/* Carves `pages` frames off the front of extent `i` (which must hold at least
 * that many) and gives each a refcount of 1. An extent left empty is removed,
 * so the table holds only non-empty extents — the ones its sizing counts.
 * Caller holds g_pfa_lock. */
static uint64_t pfa_take_front_nolock(uint32_t i, uint64_t pages) {
    pfa_range_t* range = &g_ranges[i];
    uint64_t addr = range->base;
    range->base += pages * PAGE_SIZE;
    range->pages -= pages;
    if (range->pages == 0) {
        for (uint32_t j = i; j + 1 < g_range_count; ++j) {
            g_ranges[j] = g_ranges[j + 1];
        }
        g_range_count--;
    }
    for (uint64_t j = 0; j < pages; j++) {
        uint64_t idx = (addr + j * PAGE_SIZE) >> 12;
        if (idx < g_tracked_pages)
            g_refcount[idx] = 1;
    }
    return addr;
}

static uint64_t pfa_alloc_pages_nolock(uint64_t pages);
static uint64_t pfa_alloc_pages_below_nolock(uint64_t pages, uint64_t max_addr);

/*
 * Called once from pfa_init after the free-range list is built, while
 * g_pfa_lock is held.  Returns 0 if no upgrade was needed, fills *out_pages
 * and *out_alloc_pages on success (return > 0), or returns -1 on alloc failure
 * (fills *out_alloc_pages so the caller can log/panic without holding the lock).
 * Must NOT call klog_* — caller logs results after releasing g_pfa_lock.
 */
static int pfa_upgrade_refcount(uint64_t* out_pages, uint64_t* out_alloc_pages) {
    uint64_t max_phys = 0;
    for (uint32_t i = 0; i < g_range_count; i++) {
        uint64_t end = g_ranges[i].base + g_ranges[i].pages * PAGE_SIZE;
        if (end > max_phys)
            max_phys = end;
    }
    if (max_phys == 0) {
        return 0;
    }

    uint64_t needed_pages = (max_phys + PAGE_SIZE - 1) / PAGE_SIZE;
    if (needed_pages <= g_tracked_pages) {
        return 0;
    }

    /* One byte of refcount per tracked frame, so the array is needed_pages BYTES
     * long, followed by the poison bitmap's needed_pages BITS, together rounded
     * up to whole frames. */
    uint64_t bitmap_bytes = (needed_pages + 7u) / 8u;
    uint64_t rc_alloc_pages = (needed_pages + bitmap_bytes + PAGE_SIZE - 1) / PAGE_SIZE;
    if (out_alloc_pages)
        *out_alloc_pages = rc_alloc_pages;
    if (out_pages)
        *out_pages = needed_pages;

    /* pfa_init runs before paging_init: only the bootstrap window is aliased. */
    /* TODO(#1360): the refcount and poison tables are allocated below
     * KERNEL_BOOTSTRAP_WINDOW_BYTES, which large RAM outgrows. */
    uint64_t rc_phys = pfa_alloc_pages_below_nolock(rc_alloc_pages, KERNEL_BOOTSTRAP_WINDOW_BYTES);
    if (rc_phys == 0) {
        return -1;
    }

    uint8_t* dyn = (uint8_t*)pfa_phys_ptr(rc_phys);
    memset(dyn, 0, (size_t)(needed_pages + bitmap_bytes));
    memcpy(dyn, g_refcount_static, (size_t)PFA_STATIC_TRACKED_PAGES);

    /* Mark the array's own backing pages as in-use regardless of where they landed. */
    for (uint64_t i = 0; i < rc_alloc_pages; i++) {
        uint64_t idx = (rc_phys + i * PAGE_SIZE) >> 12;
        if (idx < needed_pages)
            dyn[idx] = 1;
    }

    g_refcount = dyn;
    g_refcount_phys = rc_phys;
    /* Every bit is clear: pfa_init runs before poisoning is enabled. */
    g_poisoned = dyn + needed_pages;
    g_tracked_pages = needed_pages;
    return 1;
}

/* Moves the free-extent list out of the boot table into one sized for the
 * worst case (see g_ranges): each boot extent of p pages can split into at most
 * ceil(p / 2) free extents, so half the pages that entered the list plus one
 * per boot extent bounds the count. Called once from pfa_init with g_pfa_lock
 * held, after the refcount upgrade, so the table's own frames get a count.
 * Returns the table's size in pages, or 0 when no run inside the bootstrap
 * window (KERNEL_BOOTSTRAP_WINDOW_BYTES, the only alias before paging_init)
 * fits it. */
static uint64_t pfa_upgrade_ranges(void) {
    uint64_t capacity = g_initial_total_pages / 2u + PFA_BOOT_RANGES;
    uint64_t table_pages = (capacity * sizeof(pfa_range_t) + PAGE_SIZE - 1) / PAGE_SIZE;
    /* TODO(#1360): the table is allocated below KERNEL_BOOTSTRAP_WINDOW_BYTES,
     * first fit from the bottom of RAM, so it does not fit there on x86_64
     * from 25 GiB of RAM and it uses up the RAM below 2 GiB on aarch64. */
    uint64_t phys = pfa_alloc_pages_below_nolock(table_pages, KERNEL_BOOTSTRAP_WINDOW_BYTES);
    if (phys == 0) {
        return 0;
    }
    /* Copied after the allocation, which carved the table's frames out of the
     * boot table. */
    pfa_range_t* table = (pfa_range_t*)pfa_phys_ptr(phys);
    memcpy(table, g_ranges, (size_t)g_range_count * sizeof(pfa_range_t));
    g_ranges = table;
    g_ranges_phys = phys;
    g_range_capacity = (uint32_t)capacity;
    return table_pages;
}

/* pfa_for_each_physmap_range callback counting the runs into *(uint64_t*)ctx. */
static int pfa_count_ram_run(uint64_t base, uint64_t bytes, void* ctx) {
    (void)base;
    (void)bytes;
    (*(uint64_t*)ctx)++;
    return 0;
}

/* pfa_for_each_physmap_range callback appending each run to g_ram_ranges; ctx
 * is the table's capacity, which the counting walk over the same map set. */
static int pfa_record_ram_run(uint64_t base, uint64_t bytes, void* ctx) {
    if (g_ram_range_count >= *(const uint64_t*)ctx) {
        return 1;
    }
    g_ram_ranges[g_ram_range_count].base = base;
    g_ram_ranges[g_ram_range_count].pages = bytes / PAGE_SIZE;
    g_ram_range_count++;
    return 0;
}

/* Records every RAM run of boot_info's memory map (pfa_for_each_physmap_range,
 * the physmap's own definition of RAM) in a table sized by a first walk over
 * the same map, so no run is dropped however many the map holds. Called once
 * from pfa_init with g_pfa_lock held, after the free list has its final table,
 * while the map is still reachable through its physical pointer. Returns 0, or
 * -1 when the map cannot be walked, no run inside the bootstrap window fits the
 * table or the second walk disagrees with the first; g_ram_range_count is then
 * 0, which
 * pfa_range_overlaps_ram answers as RAM everywhere. */
static int pfa_build_ram_table(const boot_info_t* boot_info) {
    uint64_t runs = 0;
    if (pfa_for_each_physmap_range(boot_info, pfa_count_ram_run, &runs) != 0) {
        return -1;
    }
    if (runs == 0) {
        return 0;
    }
    uint64_t table_pages = (runs * sizeof(pfa_range_t) + PAGE_SIZE - 1) / PAGE_SIZE;
    uint64_t phys = pfa_alloc_pages_below_nolock(table_pages, KERNEL_BOOTSTRAP_WINDOW_BYTES);
    if (phys == 0) {
        return -1;
    }
    g_ram_ranges = (pfa_range_t*)pfa_phys_ptr(phys);
    g_ram_ranges_phys = phys;
    if (pfa_for_each_physmap_range(boot_info, pfa_record_ram_run, &runs) != 0 ||
        g_ram_range_count != runs) {
        g_ram_range_count = 0;
        return -1;
    }
    return 0;
}

/* Builds both structures from the UEFI memory map handed over by the bootloader
 * and must run before any other pfa_* call.  Runs once on the BSP; the lock it
 * initialises here protects everything afterwards.
 *
 * boot_info->memory_map is borrowed for the duration of the call and is read
 * through whatever mapping is active at the time (the identity map during early
 * boot).  A missing or empty map leaves the allocator with zero ranges, so every
 * later allocation returns 0 rather than failing loudly.  Every descriptor is
 * examined; free extents beyond the boot table's 128 entries are dropped by
 * add_range. The free list then moves into its worst-case table
 * (pfa_upgrade_ranges), and the map's RAM runs are recorded for
 * pfa_range_overlaps_ram (pfa_build_ram_table).
 *
 * Physical page 0 is trimmed off so a NULL-looking frame is never handed out,
 * and the kernel image and the 0x1000 AP trampoline page are carved back out of
 * the free list.
 *
 * Panics if the refcount array cannot be upgraded to cover all of RAM, since
 * every later free would then be unchecked past the static 64 MiB window, and
 * if the worst-case extent table cannot be allocated, since a free could then
 * find the table full, and if the RAM-run table cannot be allocated, since
 * every device mapping would then be refused. */
void pfa_init(const boot_info_t* boot_info) {
    ksync_spinlock_init(&g_pfa_lock);
    g_ranges = g_ranges_boot;
    g_ranges_phys = 0;
    g_range_capacity = PFA_BOOT_RANGES;
    g_range_count = 0;
    g_initial_total_pages = 0;
    g_ram_ranges = 0;
    g_ram_ranges_phys = 0;
    g_ram_range_count = 0;
    g_acpi_range_count = 0;
    g_poison_live = 0;
    g_quarantined = 0;
    g_refcount = g_refcount_static;
    g_refcount_phys = 0;
    g_tracked_pages = PFA_STATIC_TRACKED_PAGES;
    memset(g_refcount_static, 0, sizeof(g_refcount_static));
    g_poisoned = g_poisoned_static;
    memset(g_poisoned_static, 0, sizeof(g_poisoned_static));
    if (!boot_info || !boot_info->memory_map || boot_info->memory_desc_size == 0) {
        klog_write("[pfa] no memory map\n");
        return;
    }

    klog_write("[pfa] init\n");

    uint64_t desc_size = boot_info->memory_desc_size;
    uint64_t count = boot_info->memory_map_size / desc_size;
    uint8_t* cursor = (uint8_t*)boot_info->memory_map;
    for (uint64_t i = 0; i < count; ++i) {
        efi_memory_descriptor_t* desc = (efi_memory_descriptor_t*)cursor;
        if (is_usable(desc->Type)) {
            /* TODO(#1359): frames at or above KERNEL_PHYSMAP_BYTES are added
             * although the physmap does not map them, so the allocator can hand
             * out a frame phys_to_virt cannot reach. */
            add_range(desc->PhysicalStart, desc->NumberOfPages);
        } else if (desc->Type == EFI_MEMORY_TYPE_ACPI_RECLAIM ||
                   desc->Type == EFI_MEMORY_TYPE_ACPI_NVS) {
            add_acpi_range(desc->PhysicalStart, desc->NumberOfPages);
        }
        cursor += desc_size;
    }

    /* __kernel_start/__kernel_end are HIGHER-HALF virtual addresses; the free
     * list holds physical extents, so the reservation must be converted or it
     * overlaps nothing and protects nothing. The range deliberately reaches
     * __kernel_end (== __stack_top), because the 64 KiB BSP boot stack past
     * .bss is covered by no section and therefore by no PT_LOAD: the firmware
     * still reports those frames as conventional memory and the allocator would
     * otherwise hand out the stack the kernel is running on. */
    uint64_t kernel_base = addr_cast(uint64_t, &__kernel_start) - KERNEL_HIGHER_HALF_BASE;
    uint64_t kernel_size =
        addr_cast(uint64_t, &__kernel_end) - addr_cast(uint64_t, &__kernel_start);
    reserve_range(kernel_base, kernel_size);
    /* Keep the fixed AP trampoline page out of the general allocator. */
    reserve_range(0x1000ULL, PAGE_SIZE);

    klog_printf("[pfa] ranges=0x%016llX\n", (unsigned long long)g_range_count);

    /* Upgrade refcount array and do a test alloc under lock, then log results
     * outside the lock to avoid klog_* → mm_shared_create → pfa_alloc_pages
     * re-entry on g_pfa_lock. */
    uint64_t rc_pages = 0, rc_alloc_pages = 0;
    ksync_spinlock_lock(&g_pfa_lock);
    int rc_status = pfa_upgrade_refcount(&rc_pages, &rc_alloc_pages);
    uint64_t range_pages = rc_status < 0 ? 0 : pfa_upgrade_ranges();
    int ram_status = range_pages == 0 ? -1 : pfa_build_ram_table(boot_info);
    uint64_t test = pfa_alloc_pages_nolock(1);
    ksync_spinlock_unlock(&g_pfa_lock);

    if (rc_status < 0) {
        klog_printf("[pfa] refcount upgrade failed: needed %llu pages\n",
                    (unsigned long long)rc_alloc_pages);
        kpanic("refcount_upgrade_failed", rc_pages, rc_alloc_pages);
    }
    if (range_pages == 0) {
        klog_write("[pfa] free-extent table allocation failed\n");
        kpanic("range_table_failed", g_initial_total_pages, 0);
    }
    if (ram_status != 0) {
        klog_write("[pfa] RAM-run table allocation failed\n");
        kpanic("ram_table_failed", g_initial_total_pages, 0);
    }
    klog_printf("[pfa] free-extent table: %llu extents (%llu KB)\n",
                (unsigned long long)g_range_capacity,
                (unsigned long long)(range_pages * PAGE_SIZE / 1024));
    if (rc_status > 0) {
        klog_printf("[pfa] refcount upgraded: %llu pages tracked (%llu KB)\n",
                    (unsigned long long)rc_pages,
                    (unsigned long long)(rc_pages / 1024));
    }
    klog_printf("[pfa] test alloc=0x%016llX\n", (unsigned long long)test);
}

static uint64_t pfa_alloc_pages_nolock(uint64_t pages) {
    for (uint32_t i = 0; i < g_range_count; ++i) {
        if (g_ranges[i].pages >= pages) {
            return pfa_take_front_nolock(i, pages);
        }
    }
    return 0;
}

/* Takes the free frame `phys` off the free list, if it is on it: a frame at
 * count 0 may instead be between a free's count drop and its insertion, and
 * that free inserts only frames still at count 0 (pfa_release_run_locked).
 * Splitting an extent needs a table slot, which the worst-case sizing provides
 * (g_ranges): the frame leaves the list as an allocated one would. */
static void pfa_remove_free_frame_locked(uint64_t phys) {
    for (uint32_t i = 0; i < g_range_count; ++i) {
        pfa_range_t* range = &g_ranges[i];
        uint64_t end = range->base + range->pages * PAGE_SIZE;
        if (phys < range->base || phys >= end) {
            continue;
        }
        if (range->pages == 1u) {
            for (uint32_t j = i; j + 1 < g_range_count; ++j) {
                g_ranges[j] = g_ranges[j + 1];
            }
            g_range_count--;
        } else if (phys == range->base) {
            range->base += PAGE_SIZE;
            range->pages--;
        } else if (phys + PAGE_SIZE == end) {
            range->pages--;
        } else {
            if (g_range_count >= g_range_capacity) {
                PFA_BUG("free-extent table full", phys);
            }
            for (uint32_t j = g_range_count; j > i + 1; --j) {
                g_ranges[j] = g_ranges[j - 1];
            }
            g_ranges[i + 1].base = phys + PAGE_SIZE;
            g_ranges[i + 1].pages = (end - phys - PAGE_SIZE) / PAGE_SIZE;
            range->pages = (phys - range->base) / PAGE_SIZE;
            g_range_count++;
        }
        return;
    }
}

/* Quarantines the tracked frame `phys` for good: off the free list if it is
 * free, count PFA_REF_QUARANTINED, no poison bit. Caller holds g_pfa_lock. */
static void pfa_quarantine_locked(uint64_t phys) {
    uint64_t idx = phys >> 12;
    if (g_refcount[idx] == PFA_REF_QUARANTINED) {
        return;
    }
    if (g_refcount[idx] == 0) {
        pfa_remove_free_frame_locked(phys);
    }
    g_refcount[idx] = PFA_REF_QUARANTINED;
    pfa_poison_bit_set(idx, 0);
    g_quarantined++;
}

/* A violation `check` on the tracked frame `phys`. In kernel context it
 * panics, as a broken kernel invariant. Serving a process, it quarantines the
 * frame and records the first violation of the call in *v for
 * pfa_violation_report. Caller holds g_pfa_lock. */
static void pfa_violation_locked(pfa_violation_t* v, const char* check, uint64_t phys) {
    uint32_t pid = process_frame_violation_culprit();
    if (pid == 0) {
        klog_printf("[pfa] BUG: %s phys=0x%016llX\n", check, (unsigned long long)phys);
        kpanic(check, (uintptr_t)phys, 0ULL);
    }
    pfa_quarantine_locked(phys);
    if (!v->check) {
        v->check = check;
        v->phys = phys;
        v->pid = pid;
    }
}

/* Logs the violation *v recorded and kills its process; nothing when none was
 * recorded. Called without g_pfa_lock. */
static void pfa_violation_report(const pfa_violation_t* v) {
    if (!v->check) {
        return;
    }
    klog_printf("[pfa] violation: %s phys=0x%016llX pid=%u: frame quarantined, process killed\n",
                v->check,
                (unsigned long long)v->phys,
                (unsigned)v->pid);
    process_frame_violation_kill(v->pid);
}

/* Returns the frames of [start, start + pages) that are still at count 0 to
 * the free list, as contiguous sub-runs; a frame quarantined meanwhile stays
 * out. Caller holds g_pfa_lock. */
static void pfa_insert_free_frames_locked(uint64_t start, uint64_t pages) {
    uint64_t run_start = 0;
    uint64_t run_len = 0;
    for (uint64_t i = 0; i < pages; ++i) {
        uint64_t phys = start + i * PAGE_SIZE;
        uint64_t idx = phys >> 12;
        if (idx < g_tracked_pages && g_refcount[idx] != 0) {
            if (run_len) {
                pfa_insert_range(run_start, run_len);
                run_len = 0;
            }
            continue;
        }
        if (run_len == 0) {
            run_start = phys;
        }
        run_len++;
    }
    if (run_len) {
        pfa_insert_range(run_start, run_len);
    }
}

/* Releases the run of frames a free took to count 0. With poisoning live the
 * lock is dropped while the frames are filled -- they belong to nobody and are
 * on no list, so no other CPU touches them legitimately -- and each is marked
 * as holding the pattern before it is inserted. Caller holds g_pfa_lock, and
 * holds it again on return. */
static void pfa_release_run_locked(uint64_t start, uint64_t pages) {
    if (pages == 0) {
        return;
    }
    if (__atomic_load_n(&g_poison_live, __ATOMIC_ACQUIRE)) {
        ksync_spinlock_unlock(&g_pfa_lock);
        for (uint64_t i = 0; i < pages; ++i) {
            uint64_t phys = start + i * PAGE_SIZE;
            if (pfa_frame_poisonable(phys)) {
                pfa_poison_frame(phys);
            }
        }
        ksync_spinlock_lock(&g_pfa_lock);
        for (uint64_t i = 0; i < pages; ++i) {
            uint64_t phys = start + i * PAGE_SIZE;
            uint64_t idx = phys >> 12;
            if (pfa_frame_poisonable(phys) && g_refcount[idx] == 0) {
                pfa_poison_bit_set(idx, 1);
            }
        }
    }
    pfa_insert_free_frames_locked(start, pages);
}

/* Checks the run [addr, addr + pages) an allocation just took: every frame
 * that holds the poison pattern must still hold it. Returns 1 and clears the
 * frames' poison bits when they all do. Otherwise the first changed frame is
 * logged and quarantined, the run's other frames go back to the free list
 * untouched (their bits intact), and 0 tells the caller to allocate again. */
static int pfa_claim_checked(uint64_t addr, uint64_t pages) {
    if (!__atomic_load_n(&g_poison_live, __ATOMIC_ACQUIRE)) {
        return 1;
    }
    for (uint64_t i = 0; i < pages; ++i) {
        uint64_t phys = addr + i * PAGE_SIZE;
        uint64_t idx = phys >> 12;
        uint64_t offset = 0;
        uint64_t found = 0;
        if (idx >= g_tracked_pages || !pfa_poison_bit(idx) ||
            !pfa_frame_changed(phys, &offset, &found)) {
            continue;
        }
        klog_printf("[pfa] frame 0x%016llX written after free: offset 0x%llX holds "
                    "0x%016llX; quarantined\n",
                    (unsigned long long)phys,
                    (unsigned long long)offset,
                    (unsigned long long)found);
        ksync_spinlock_lock(&g_pfa_lock);
        pfa_quarantine_locked(phys);
        /* Only frames still holding this allocation's single reference go
         * back: a stale free or pin by another CPU in the unlocked check
         * changed a frame's count, and that frame is no longer this
         * allocation's to return (a stale free already inserted it). */
        uint64_t run_start = 0;
        uint64_t run_len = 0;
        for (uint64_t j = 0; j < pages; ++j) {
            uint64_t other = addr + j * PAGE_SIZE;
            uint64_t other_idx = other >> 12;
            int ours = j != i && (other_idx >= g_tracked_pages || g_refcount[other_idx] == 1u);
            if (ours) {
                if (other_idx < g_tracked_pages) {
                    g_refcount[other_idx] = 0;
                }
                if (run_len == 0) {
                    run_start = other;
                }
                run_len++;
                continue;
            }
            if (run_len) {
                pfa_insert_range(run_start, run_len);
                run_len = 0;
            }
        }
        if (run_len) {
            pfa_insert_range(run_start, run_len);
        }
        ksync_spinlock_unlock(&g_pfa_lock);
        return 0;
    }
    for (uint64_t i = 0; i < pages; ++i) {
        uint64_t idx = (addr + i * PAGE_SIZE) >> 12;
        if (idx < g_tracked_pages) {
            pfa_poison_bit_set(idx, 0);
        }
    }
    return 1;
}

/* First-fit from the front of the first free extent that is large enough, so the
 * result is `pages` PHYSICALLY CONTIGUOUS frames.  The returned value is a
 * physical address with no mapping attached: reach it through the physmap
 * (physmap.h), or map it, before dereferencing.
 *
 * Each frame's refcount is SET to 1 rather than incremented, so a caller holds
 * exactly one reference and one pfa_free_pages of the same range releases it.
 * Frames beyond the tracked window carry no count at all. A frame found written
 * after it was freed is quarantined and the search repeats (pfa_claim_checked);
 * every repeat removes one frame for good, so it ends.
 *
 * Returns 0 for a zero page count and when no extent can satisfy the request;
 * there is no partial allocation.  Takes g_pfa_lock, so this must not be called
 * from anything already holding it (klog_* can reach the allocator — see the
 * deferred logging in pfa_init). */
uint64_t pfa_alloc_pages(uint64_t pages) {
    if (pages == 0) {
        return 0;
    }
    for (;;) {
        ksync_spinlock_lock(&g_pfa_lock);
        uint64_t addr = pfa_alloc_pages_nolock(pages);
        ksync_spinlock_unlock(&g_pfa_lock);
        if (addr == 0 || pfa_claim_checked(addr, pages)) {
            return addr;
        }
    }
}

/* physmem.h. The run is claimed, and its poison check done, before the zeroing,
 * so the zeros are this allocation's own write and never read as a write after
 * free. Each frame is cleared through pfa_frame_words, the pointer poisoning
 * uses: the physmap maps RAM as Normal memory, which memset's wide stores need. */
uint64_t pfa_alloc_pages_zeroed(uint64_t pages) {
    uint64_t addr = pfa_alloc_pages(pages);
    for (uint64_t i = 0; addr != 0 && i < pages; ++i) {
        memset(pfa_frame_words(addr + i * PAGE_SIZE), 0, PAGE_SIZE);
    }
    return addr;
}

/* pfa_alloc_pages restricted to a physical ceiling: the whole run lies below
 * max_addr, which is rounded down to a page boundary.  Callers use it for memory
 * that must be reachable through a limited window — page tables made before the
 * physmap exists must land inside the boot mapping, and some devices cannot
 * address high memory.
 *
 * Allocation always carves from the FRONT of a candidate extent, so an extent
 * that starts at or above the ceiling is skipped entirely even if it is the only
 * one large enough.  Returns 0 for a zero page count, a zero ceiling, or when no
 * extent qualifies. */
uint64_t pfa_alloc_pages_below(uint64_t pages, uint64_t max_addr) {
    if (pages == 0 || max_addr == 0) {
        return 0;
    }
    for (;;) {
        ksync_spinlock_lock(&g_pfa_lock);
        uint64_t addr = pfa_alloc_pages_below_nolock(pages, max_addr);
        ksync_spinlock_unlock(&g_pfa_lock);
        if (addr == 0 || pfa_claim_checked(addr, pages)) {
            return addr;
        }
    }
}

static uint64_t pfa_alloc_pages_below_nolock(uint64_t pages, uint64_t max_addr) {
    uint64_t limit = max_addr & ~(PAGE_SIZE - 1ULL);
    for (uint32_t i = 0; i < g_range_count; ++i) {
        pfa_range_t* range = &g_ranges[i];
        if (range->pages < pages) {
            continue;
        }
        uint64_t addr = range->base;
        uint64_t end = addr + range->pages * PAGE_SIZE;
        if (addr >= limit) {
            continue;
        }
        if (end > limit) {
            uint64_t usable_pages = (limit - addr) / PAGE_SIZE;
            if (usable_pages < pages) {
                continue;
            }
        }
        return pfa_take_front_nolock(i, pages);
    }
    return 0;
}

/* pfa_alloc_pages restricted to a physical floor (_above), or to a floor and a
 * ceiling (_between): the whole run starts at or above min_addr, rounded up to a
 * page boundary, and for _between ends at or below max_addr, rounded down.
 *
 * Unlike the _below variant this can carve from the front, the back, or the
 * MIDDLE of an extent, splitting it into two free extents; the extent table is
 * sized so that the split always has a slot (see g_ranges).
 *
 * Returns 0 for a zero page count and when no extent has a run of `pages`
 * contiguous frames between the floor and the ceiling. */
uint64_t pfa_alloc_pages_above(uint64_t pages, uint64_t min_addr) {
    return pfa_alloc_pages_between(pages, min_addr, UINT64_MAX);
}

static uint64_t pfa_alloc_pages_between_nolock(uint64_t pages, uint64_t min_addr,
                                               uint64_t max_addr) {
    uint64_t floor = (min_addr + PAGE_SIZE - 1ULL) & ~(PAGE_SIZE - 1ULL);
    uint64_t ceiling = max_addr & ~(PAGE_SIZE - 1ULL);
    for (uint32_t i = 0; i < g_range_count; ++i) {
        pfa_range_t* range = &g_ranges[i];
        uint64_t rbase = range->base;
        uint64_t rend = rbase + range->pages * PAGE_SIZE;
        if (rend > ceiling) {
            rend = ceiling;
        }
        uint64_t start = rbase < floor ? floor : rbase;
        if (start >= rend || pages > (rend - start) / PAGE_SIZE) {
            continue;
        }
        /* The range's own end, not the clipped one, decides how it splits. */
        rend = rbase + range->pages * PAGE_SIZE;
        uint64_t alloc_end = start + pages * PAGE_SIZE;
        if (start == rbase) {
            /* Allocate from the front of the range. */
            range->base = alloc_end;
            range->pages = (rend - alloc_end) / PAGE_SIZE;
            if (range->pages == 0) {
                for (uint32_t j = i; j + 1 < g_range_count; ++j)
                    g_ranges[j] = g_ranges[j + 1];
                g_range_count--;
            }
        } else if (alloc_end == rend) {
            /* Allocate from the back of the range. */
            range->pages = (start - rbase) / PAGE_SIZE;
        } else {
            /* Allocate from the middle — split into lower + upper remnants.
             * Reuse the current slot for the lower part; insert upper after it. */
            if (g_range_count >= g_range_capacity) {
                PFA_BUG("free-extent table full", start);
            }
            uint64_t upper_pages = (rend - alloc_end) / PAGE_SIZE;
            /* Shift entries after i to make room for the upper remnant. */
            for (uint32_t j = g_range_count; j > i + 1; --j)
                g_ranges[j] = g_ranges[j - 1];
            g_ranges[i + 1].base = alloc_end;
            g_ranges[i + 1].pages = upper_pages;
            g_range_count++;
            range->pages = (start - rbase) / PAGE_SIZE;
        }
        for (uint64_t j = 0; j < pages; j++) {
            uint64_t idx = (start + j * PAGE_SIZE) >> 12;
            if (idx < g_tracked_pages)
                g_refcount[idx] = 1;
        }
        return start;
    }
    return 0;
}

uint64_t pfa_alloc_pages_between(uint64_t pages, uint64_t min_addr, uint64_t max_addr) {
    if (pages == 0) {
        return 0;
    }
    for (;;) {
        ksync_spinlock_lock(&g_pfa_lock);
        uint64_t addr = pfa_alloc_pages_between_nolock(pages, min_addr, max_addr);
        ksync_spinlock_unlock(&g_pfa_lock);
        if (addr == 0 || pfa_claim_checked(addr, pages)) {
            return addr;
        }
    }
}

/* Drop one reference to each frame in [base, base+pages).  A frame returns to
 * the free list only when its count reaches 0 (poisoned first, once poisoning
 * is live), so this doubles as the unpin operation paired with pfa_pin_pages.
 * A frame whose count is already 0 is a double free (pfa_violation_locked),
 * judged with g_pfa_lock held since the count was read; it ends the call, and
 * the frames after it are left alone, because a range freed twice may have
 * been handed out again in part.  A quarantined frame is skipped.  Frames
 * outside the tracked window carry no count and go straight back to the free
 * list. */
void pfa_free_pages(uint64_t base, uint64_t pages) {
    if (base == 0 || pages == 0) {
        return;
    }
    pfa_violation_t violation = {0};
    ksync_spinlock_lock(&g_pfa_lock);
    uint64_t run_start = 0, run_len = 0;
    for (uint64_t i = 0; i < pages; i++) {
        uint64_t phys = base + i * PAGE_SIZE;
        uint64_t idx = phys >> 12;
        if (idx < g_tracked_pages) {
            uint8_t count = g_refcount[idx];
            if (count == 0u) {
                pfa_violation_locked(&violation, "double-free", phys);
                break;
            }
            if (count != PFA_REF_QUARANTINED && --g_refcount[idx] == 0) {
                if (run_len == 0)
                    run_start = phys;
                run_len++;
                continue;
            }
            pfa_release_run_locked(run_start, run_len);
            run_len = 0;
        } else {
            /* Outside tracked window — pass straight through to free pool. */
            if (run_len == 0)
                run_start = phys;
            run_len++;
        }
    }
    pfa_release_run_locked(run_start, run_len);
    ksync_spinlock_unlock(&g_pfa_lock);
    pfa_violation_report(&violation);
}

/* Take one additional reference on each frame in [base, base+pages), so the
 * frame survives until every holder calls pfa_free_pages.  The frames must
 * already be allocated: pinning a free frame, or one already at PFA_REF_MAX, is
 * a violation (pfa_violation_locked) that ends the call; the frames after it
 * keep their counts.  A quarantined frame is skipped.  Frames outside the
 * tracked window are ignored. */
void pfa_pin_pages(uint64_t base, uint64_t pages) {
    if (base == 0 || pages == 0) {
        return;
    }
    pfa_violation_t violation = {0};
    ksync_spinlock_lock(&g_pfa_lock);
    for (uint64_t i = 0; i < pages; i++) {
        uint64_t phys = base + i * PAGE_SIZE;
        uint64_t idx = phys >> 12;
        if (idx >= g_tracked_pages || g_refcount[idx] == PFA_REF_QUARANTINED) {
            continue;
        }
        if (g_refcount[idx] == 0) {
            pfa_violation_locked(&violation, "pin of free page", phys);
            break;
        } else if (g_refcount[idx] == PFA_REF_MAX) {
            pfa_violation_locked(&violation, "refcount overflow", phys);
            break;
        } else {
            g_refcount[idx]++;
        }
    }
    ksync_spinlock_unlock(&g_pfa_lock);
    pfa_violation_report(&violation);
}

/* physmem.h. The count is read and raised under one hold of g_pfa_lock, so no
 * free and no other pin lands between the decision and the reference. */
int pfa_try_pin_page(uint64_t phys) {
    uint64_t idx = phys >> 12;
    int pinned = 0;
    ksync_spinlock_lock(&g_pfa_lock);
    if (idx != 0u && idx < g_tracked_pages && g_refcount[idx] != 0u &&
        g_refcount[idx] < PFA_REF_MAX) {
        g_refcount[idx]++;
        pinned = 1;
    }
    ksync_spinlock_unlock(&g_pfa_lock);
    return pinned;
}

void pfa_poison_enable(void) {
    __atomic_store_n(&g_poison_live, 1u, __ATOMIC_RELEASE);
}

void pfa_tables_to_physmap(void) {
    ksync_spinlock_lock(&g_pfa_lock);
    if (g_refcount_phys != 0) {
        g_refcount = (uint8_t*)pfa_physmap_ptr(g_refcount_phys);
        g_poisoned = g_refcount + g_tracked_pages;
    }
    if (g_ranges_phys != 0) {
        g_ranges = (pfa_range_t*)pfa_physmap_ptr(g_ranges_phys);
    }
    if (g_ram_ranges_phys != 0) {
        g_ram_ranges = (pfa_range_t*)pfa_physmap_ptr(g_ram_ranges_phys);
    }
    ksync_spinlock_unlock(&g_pfa_lock);
}

uint64_t pfa_quarantined_pages(void) {
    ksync_spinlock_lock(&g_pfa_lock);
    uint64_t pages = g_quarantined;
    ksync_spinlock_unlock(&g_pfa_lock);
    return pages;
}

/* physmem.h. Read under the lock, so the answer is consistent with a concurrent
 * free; it stays true only while the caller, or a reference it knows of, holds
 * the frame. */
int pfa_page_in_use(uint64_t phys) {
    uint64_t idx = phys >> 12;
    if (idx == 0u) {
        return 0;
    }
    ksync_spinlock_lock(&g_pfa_lock);
    int in_use = idx < g_tracked_pages && g_refcount[idx] != 0u;
    ksync_spinlock_unlock(&g_pfa_lock);
    return in_use;
}

/* Whether the physmap maps memory of EFI type `type`: every type the UEFI
 * specification (7.2, EFI_MEMORY_TYPE) describes as system memory, which
 * includes what the loader, the firmware's runtime services and the ACPI
 * tables occupy. Reserved, unusable, MMIO and MMIO port ranges are not RAM. */
static int is_physmap_ram(uint32_t type) {
    switch (type) {
    case EFI_MEMORY_TYPE_LOADER_CODE:
    case EFI_MEMORY_TYPE_LOADER_DATA:
    case EFI_MEMORY_TYPE_BOOT_SERVICES_CODE:
    case EFI_MEMORY_TYPE_BOOT_SERVICES_DATA:
    case EFI_MEMORY_TYPE_RUNTIME_SERVICES_CODE:
    case EFI_MEMORY_TYPE_RUNTIME_SERVICES_DATA:
    case EFI_MEMORY_TYPE_CONVENTIONAL:
    case EFI_MEMORY_TYPE_ACPI_RECLAIM:
    case EFI_MEMORY_TYPE_ACPI_NVS:
    case EFI_MEMORY_TYPE_PERSISTENT:
        return 1;
    default:
        return 0;
    }
}

int pfa_for_each_physmap_range(const boot_info_t* boot_info,
                               int (*fn)(uint64_t base, uint64_t bytes, void* ctx), void* ctx) {
    if (!boot_info || !boot_info->memory_map || boot_info->memory_desc_size == 0 || !fn) {
        return -1;
    }
    uint64_t desc_size = boot_info->memory_desc_size;
    uint64_t count = boot_info->memory_map_size / desc_size;
    const uint8_t* cursor = (const uint8_t*)boot_info->memory_map;
    uint64_t run_base = 0;
    uint64_t run_bytes = 0;
    for (uint64_t i = 0; i < count; ++i, cursor += desc_size) {
        const efi_memory_descriptor_t* desc = (const efi_memory_descriptor_t*)cursor;
        if (!is_physmap_ram(desc->Type) || desc->NumberOfPages == 0) {
            continue;
        }
        uint64_t base = desc->PhysicalStart;
        uint64_t bytes = desc->NumberOfPages * PAGE_SIZE;
        if (run_bytes != 0 && run_base + run_bytes == base) {
            run_bytes += bytes;
            continue;
        }
        if (run_bytes != 0) {
            int rc = fn(run_base, run_bytes, ctx);
            if (rc != 0) {
                return rc;
            }
        }
        run_base = base;
        run_bytes = bytes;
    }
    return run_bytes != 0 ? fn(run_base, run_bytes, ctx) : 0;
}

/* Usable RAM as pfa_init accounted it: the sum of every extent that entered the
 * free list, so page 0 is excluded and extents dropped for want of a g_ranges
 * slot are not counted.  This is a boot-time constant — allocation does not
 * reduce it — and it is read without the lock. */
uint64_t pfa_total_bytes(void) {
    return g_initial_total_pages * PAGE_SIZE;
}

/* Fail-closed test of whether [base, base+length) touches system RAM as the
 * physmap defines it (is_physmap_ram): every system-memory type, including
 * loader, runtime-services, ACPI and persistent memory the allocator never
 * owns, because the physmap maps all of it below KERNEL_PHYSMAP_BYTES Normal
 * write-back and a device alias of it would carry conflicting attributes. RAM
 * above that bound counts as well. Non-zero means "treat this
 * as RAM"; 0 means "definitely not RAM", and only that answer permits a caller
 * such as mmio_write32_phys or kernel_device_map to proceed.
 *
 * Non-zero is therefore also the answer where no honest answer exists: an
 * address range that wraps, and a memory map that was never parsed or holds no
 * RAM. A zero length is the one benign case and returns 0.
 *
 * Answered from every RAM run of the original map (g_ram_ranges), not the free
 * list, so a frame currently handed out still counts as RAM. */
int pfa_range_overlaps_ram(uint64_t base, uint64_t length) {
    if (length == 0) {
        return 0;
    }
    uint64_t end = base + length;
    if (end < base) {
        return 1; /* wrapped — treat as overlapping so the caller refuses */
    }
    /* An unparsed map carries no information, so refuse rather than allow. */
    if (g_ram_range_count == 0) {
        return 1;
    }
    for (uint64_t i = 0; i < g_ram_range_count; ++i) {
        uint64_t r_base = g_ram_ranges[i].base;
        uint64_t r_end = r_base + g_ram_ranges[i].pages * PAGE_SIZE;
        if (base < r_end && r_base < end) {
            return 1;
        }
    }
    return 0;
}

/* Sums the free extents under the lock, so the figure is consistent but stale
 * the moment it is returned.  Counts only what is on the free list, so neither a
 * frame whose refcount has yet to reach 0 nor one dropped for want of an extent
 * slot appears here. */
uint64_t pfa_free_bytes(void) {
    ksync_spinlock_lock(&g_pfa_lock);
    uint64_t free_pages = 0;
    for (uint32_t i = 0; i < g_range_count; ++i) {
        free_pages += g_ranges[i].pages;
    }
    ksync_spinlock_unlock(&g_pfa_lock);
    return free_pages * PAGE_SIZE;
}

/* Whether every byte of [base, base+length) lies inside one firmware ACPI extent.
 * Fails closed: a zero length and a wrapped range both answer 0. */
int pfa_range_is_firmware_table(uint64_t base, uint64_t length) {
    if (length == 0) {
        return 0;
    }
    uint64_t end = base + length;
    if (end < base) {
        return 0;
    }
    for (uint32_t i = 0; i < g_acpi_range_count; ++i) {
        uint64_t r_base = g_acpi_ranges[i].base;
        uint64_t r_end = r_base + g_acpi_ranges[i].pages * PAGE_SIZE;
        if (base >= r_base && end <= r_end) {
            return 1;
        }
    }
    return 0;
}
