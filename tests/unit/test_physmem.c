/* test_physmem.c — the physical frame allocator (src/kernel/physmem.c).
 *
 * The allocator keeps free memory as a sorted list of extents. The contract a
 * caller relies on is conservation: every frame handed out and freed again is
 * free again, however the frees interleave, so a run of contiguous frames that
 * was available before a burst of small allocations is available after it.
 * These cases fragment a fake memory map one frame at a time and check that
 * contract by the free byte count and by a contiguous allocation spanning all
 * of it.
 *
 * pfa_init runs before paging_init, while the higher half maps only the
 * bootstrap window (entry.S: 64 MiB), so the tables it builds for itself must
 * sit inside it. Two cases boot a map with RAM above the window in a child
 * process; the host stand-in for the higher-half alias ends the child with
 * TOUCHED_UNMAPPED where the kernel would fault.
 *
 * Regression: 2026-11-16-pfa-dropped-free. A free that needed a new extent
 * while the extent table was full was discarded: its frames left the allocator
 * for good. Under a busy boot (the logger's one-page transfer buffer per write
 * among long-lived allocations) the table filled, the losses accumulated, and
 * the process manager's 2 MiB contiguous spawn buffer stopped fitting —
 * every later exec failed with "transfer buffer unavailable" (CI boot-and-init,
 * warp_smp and wasm3_smp, test_logger).
 *
 * Poisoning (#709): once enabled, a frame whose last reference drops is filled
 * with PFA_POISON_PATTERN and checked when it is handed out again. A frame
 * written after it was freed -- the write a mapping that outlived its frame
 * makes (#694) -- is quarantined instead of reaching its next owner. A double
 * free or a pin of a free frame made while the CPU serves a process
 * quarantines the frame and kills that process; made by the kernel it still
 * panics. The cases write into freed frames through the same host memory the
 * allocator poisons, and stand in for process.c's two frame_violation.h hooks.
 *
 * src/kernel/physmem.c is linked in whole, built with WASMOS_PHYSMEM_TEST_SEAMS
 * so the frames it keeps its own tables in are host memory; klog is silenced
 * here and kpanic aborts (stubs_kpanic.c).
 */

#define _POSIX_C_SOURCE 200809L /* fork, waitpid under -std=c11 */

#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/wait.h>
#include <unistd.h>

#include "test_shuffle.h"

#include "boot.h"
#include "frame_violation.h"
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
/* One conventional-memory extent, inside the allocator's static 64 MiB refcount
 * window and clear of page 0, the AP trampoline page and the (host-address)
 * kernel image reservation. */
#define MAP_BASE 0x100000ull
#define MAP_PAGES 4096ull

/* physmem.c reserves [__kernel_start, __kernel_end) translated from the higher
 * half; on the host that lands far outside MAP_BASE, so it reserves nothing. */
uint8_t __kernel_start;
uint8_t __kernel_end;

/* Host memory standing in for the bootstrap higher-half window: the allocator
 * writes its own tables into frames it takes from the map. */
#define WINDOW_BYTES (64ull * 1024 * 1024)
#define TOUCHED_UNMAPPED 42
static uint8_t* g_backing;

void* physmem_test_phys_ptr(uint64_t phys) {
    if (phys >= WINDOW_BYTES) {
        printf("  the allocator dereferenced 0x%llx, above the bootstrap window\n",
               (unsigned long long)phys);
        fflush(stdout);
        _exit(TOUCHED_UNMAPPED);
    }
    return g_backing + phys;
}

/* frame_violation.h stand-ins: g_culprit is the pid the CPU serves (0 for the
 * kernel), and every kill request is recorded. */
static uint32_t g_culprit;
static uint32_t g_killed_pid;
static uint32_t g_kill_requests;

uint32_t process_frame_violation_culprit(void) {
    return g_culprit;
}

void process_frame_violation_kill(uint32_t pid) {
    g_killed_pid = pid;
    g_kill_requests++;
}

void klog_write(const char* s) {
    (void)s;
}

void klog_printf(const char* fmt, ...) {
    (void)fmt;
}

typedef struct {
    uint32_t Type;
    uint64_t PhysicalStart;
    uint64_t VirtualStart;
    uint64_t NumberOfPages;
    uint64_t Attribute;
} efi_desc_t;

static efi_desc_t g_map[2];
static boot_info_t g_boot;
static uint64_t g_frames[MAP_PAGES];

/* Re-initialises the allocator over the single extent, every frame free; the
 * cases compare against the free byte count measured here, not against
 * pfa_total_bytes. */
static uint64_t reset(void) {
    memset(&g_boot, 0, sizeof(g_boot));
    g_map[0].Type = 7; /* EfiConventionalMemory */
    g_map[0].PhysicalStart = MAP_BASE;
    g_map[0].NumberOfPages = MAP_PAGES;
    g_boot.memory_map = g_map;
    g_boot.memory_map_size = sizeof(g_map[0]);
    g_boot.memory_desc_size = sizeof(g_map[0]);
    pfa_init(&g_boot);
    return pfa_free_bytes();
}

/* RAM split across the window: `low_pages` at 1 MiB and 16 MiB at 128 MiB.
 * Boots it in a child (the refcount array it installs outlives pfa_init) and
 * returns the child's wait status. With `allocate`, the child also takes and
 * frees one frame from the high extent before exiting 0. */
static int boot_split_map(uint64_t low_pages, int allocate) {
    fflush(stdout);
    pid_t pid = fork();
    if (pid == 0) {
        memset(&g_boot, 0, sizeof(g_boot));
        g_map[0].Type = 7;
        g_map[0].PhysicalStart = MAP_BASE;
        g_map[0].NumberOfPages = low_pages;
        g_map[1].Type = 7;
        g_map[1].PhysicalStart = 128ull * 1024 * 1024;
        g_map[1].NumberOfPages = 4096;
        g_boot.memory_map = g_map;
        g_boot.memory_map_size = sizeof(g_map);
        g_boot.memory_desc_size = sizeof(g_map[0]);
        pfa_init(&g_boot);
        if (allocate) {
            uint64_t frame = pfa_alloc_pages_above(1, 128ull * 1024 * 1024);
            if (frame == 0) {
                _exit(1);
            }
            pfa_free_pages(frame, 1);
        }
        _exit(0);
    }
    int status = 0;
    if (pid < 0 || waitpid(pid, &status, 0) != pid) {
        return -1;
    }
    return status;
}

/* Takes every free frame one at a time, in address order. */
static uint64_t take_all_frames(void) {
    uint64_t n = 0;
    while (n < MAP_PAGES) {
        uint64_t frame = pfa_alloc_pages(1);
        if (frame == 0) {
            break;
        }
        g_frames[n++] = frame;
    }
    return n;
}

static void free_every_other(uint64_t n, uint64_t first) {
    for (uint64_t i = first; i < n; i += 2) {
        pfa_free_pages(g_frames[i], 1);
    }
}

static void s_a_checkerboard_of_frees_is_all_free(void) {
    uint64_t baseline = reset();
    uint64_t n = take_all_frames();
    CHECK(n * PAGE == baseline, "every free frame is handed out one at a time");
    CHECK(pfa_free_bytes() == 0, "nothing is free once every frame is taken");

    /* Every second frame: each free is its own extent, far more than the
     * allocator has ever needed at boot. */
    free_every_other(n, 0);
    CHECK(pfa_free_bytes() == ((n + 1) / 2) * PAGE, "every freed frame is counted free");
}

static void s_fragmented_memory_freed_is_contiguous_again(void) {
    uint64_t baseline = reset();
    uint64_t n = take_all_frames();

    free_every_other(n, 0);
    free_every_other(n, 1);
    CHECK(pfa_free_bytes() == baseline, "after the churn the free count is back at baseline");

    /* The spawn buffer case: the whole extent is one contiguous run again. */
    uint64_t run = pfa_alloc_pages(baseline / PAGE);
    CHECK(run != 0, "one allocation spans every frame that was fragmented and freed");
    if (run != 0) {
        pfa_free_pages(run, baseline / PAGE);
    }
}

static void s_a_frame_freed_into_a_fragmented_list_can_be_allocated(void) {
    uint64_t baseline = reset();
    uint64_t n = take_all_frames();
    (void)baseline;

    free_every_other(n, 0);
    /* Each frame freed in the second pass merges two neighbours; none of them
     * may be lost, so 2 MiB (the process manager's spawn buffer) fits. */
    for (uint64_t i = 1; i < 1024 && i < n; i += 2) {
        pfa_free_pages(g_frames[i], 1);
    }
    uint64_t spawn = pfa_alloc_pages(512);
    CHECK(spawn != 0, "a 2 MiB contiguous run fits once its frames are all freed");
}

static void s_an_above_allocation_that_splits_an_extent_keeps_both_remnants(void) {
    (void)reset();
    uint64_t n = take_all_frames();

    /* One contiguous block at the top, then the low half fragmented. */
    for (uint64_t i = n - 64; i < n; ++i) {
        pfa_free_pages(g_frames[i], 1);
    }
    for (uint64_t i = 0; i < n / 2; i += 2) {
        pfa_free_pages(g_frames[i], 1);
    }
    uint64_t before = pfa_free_bytes();

    /* A floor in the middle of the block carves its middle: the block splits. */
    uint64_t frame = pfa_alloc_pages_above(1, g_frames[n - 32]);
    CHECK(frame == g_frames[n - 32], "the run starts at the floor");
    CHECK(pfa_free_bytes() == before - PAGE, "only the allocated frame leaves the free list");
    if (frame != 0) {
        pfa_free_pages(frame, 1);
    }
    CHECK(pfa_free_bytes() == before, "freeing it restores the block");
}

/* A ceiling keeps the whole run below it: a run that fits only above the
 * ceiling is refused rather than placed there, and one that fits between floor
 * and ceiling is carved there even when the extent runs on past the ceiling.
 * Regression: 2026-11-28-warp-alias-ceiling -- WARP reaches its frames at
 * phys | KERNEL_HIGHER_HALF_BASE, valid only below the direct-map window, but
 * allocated them with a floor alone, so once memory below the window ran out a
 * frame above it aliased the wrong memory. */
static void s_a_between_allocation_stays_below_its_ceiling(void) {
    (void)reset();
    const uint64_t floor = MAP_BASE + 16 * PAGE;
    const uint64_t ceiling = MAP_BASE + 32 * PAGE;

    uint64_t frame = pfa_alloc_pages_between(4, floor, ceiling);
    CHECK(frame == floor, "the run starts at the floor");
    CHECK(frame + 4 * PAGE <= ceiling, "the run ends at or below the ceiling");

    uint64_t too_big = pfa_alloc_pages_between(16, floor, ceiling);
    CHECK(too_big == 0, "a run that would cross the ceiling is refused");

    uint64_t exact = pfa_alloc_pages_between(12, floor, ceiling);
    CHECK(exact == floor + 4 * PAGE, "the rest of the window is still usable");
    CHECK(pfa_alloc_pages_between(1, floor, ceiling) == 0, "a full window refuses");
    CHECK(pfa_alloc_pages_above(1, floor) == ceiling, "the floor alone goes on past it");
    reset();
}

static void s_boot_tables_land_inside_the_bootstrap_window(void) {
    int status = boot_split_map(64, 1);
    CHECK(WIFEXITED(status) && WEXITSTATUS(status) != TOUCHED_UNMAPPED,
          "pfa_init touches no frame above the bootstrap window");
    CHECK(WIFEXITED(status) && WEXITSTATUS(status) == 0,
          "the allocator then serves and takes back a frame above it");
}

static void s_a_window_too_small_for_the_boot_tables_panics(void) {
    /* Four low pages hold neither the refcount array nor the extent table; the
     * high extent holds both but has no alias yet. */
    int status = boot_split_map(4, 0);
    CHECK(!(WIFEXITED(status) && WEXITSTATUS(status) == TOUCHED_UNMAPPED),
          "pfa_init does not place a boot table above the bootstrap window");
    CHECK(WIFSIGNALED(status) && WTERMSIG(status) == SIGABRT,
          "pfa_init panics when the window cannot hold its tables");
}

/* Firmware ACPI extents decide what wasmos_phys_map may map into a guest: RAM
 * and device MMIO must never pass, and a range only partly inside an ACPI
 * extent must not either. */
static void s_only_ranges_inside_firmware_acpi_memory_are_firmware_tables(void) {
    static efi_desc_t map[4];
    const uint64_t acpi = MAP_BASE + MAP_PAGES * 0x1000ull;
    memset(&g_boot, 0, sizeof(g_boot));
    memset(map, 0, sizeof(map));
    map[0].Type = 7; /* EfiConventionalMemory */
    map[0].PhysicalStart = MAP_BASE;
    map[0].NumberOfPages = MAP_PAGES;
    map[1].Type = 9; /* EfiACPIReclaimMemory */
    map[1].PhysicalStart = acpi;
    map[1].NumberOfPages = 2;
    map[2].Type = 10; /* EfiACPIMemoryNVS, adjacent */
    map[2].PhysicalStart = acpi + 0x2000;
    map[2].NumberOfPages = 1;
    map[3].Type = 11; /* EfiMemoryMappedIO */
    map[3].PhysicalStart = 0xFEC00000ull;
    map[3].NumberOfPages = 1;
    g_boot.memory_map = map;
    g_boot.memory_map_size = sizeof(map);
    g_boot.memory_desc_size = sizeof(map[0]);
    pfa_init(&g_boot);

    CHECK(pfa_range_is_firmware_table(acpi + 0x24, 0x100) == 1,
          "an unaligned range inside a reclaim extent is a firmware table");
    CHECK(pfa_range_is_firmware_table(acpi + 0x1F00, 0x1000) == 1,
          "a range crossing from reclaim into adjacent NVS is a firmware table");
    CHECK(pfa_range_is_firmware_table(MAP_BASE, 0x1000) == 0, "RAM is not a firmware table");
    CHECK(pfa_range_is_firmware_table(acpi - 0x10, 0x20) == 0,
          "a range reaching back into RAM is not a firmware table");
    CHECK(pfa_range_is_firmware_table(acpi + 0x2F00, 0x200) == 0,
          "a range running past the last ACPI page is not a firmware table");
    CHECK(pfa_range_is_firmware_table(0xFEC00000ull, 0x1000) == 0,
          "device MMIO is not a firmware table");
    CHECK(pfa_range_is_firmware_table(acpi, 0) == 0, "an empty range is refused");
    CHECK(pfa_range_is_firmware_table(~0ull - 0x10, 0x100) == 0, "a wrapping range is refused");
    reset();
}

/* Boots `map` (`count` descriptors) in place of reset()'s single extent. */
static void boot_map(efi_desc_t* map, uint64_t count) {
    memset(&g_boot, 0, sizeof(g_boot));
    g_boot.memory_map = map;
    g_boot.memory_map_size = count * sizeof(map[0]);
    g_boot.memory_desc_size = sizeof(map[0]);
    pfa_init(&g_boot);
}

/* The RAM gate answers from the physmap's definition of RAM: every system-memory
 * type the physmap maps as Normal write-back counts, whether or not the
 * allocator owns it, and only reserved and MMIO ranges pass.
 * Regression: #1342 -- the gate knew only conventional and boot-services memory,
 * so a device mapping over loader, runtime-services or ACPI memory passed and
 * became a writable Device (aarch64) or uncached alias of Normal RAM. */
static void s_the_ram_gate_counts_every_type_the_physmap_maps(void) {
    static efi_desc_t map[8];
    const uint64_t high = 0x80000000ull;
    memset(map, 0, sizeof(map));
    map[0].Type = 7; /* EfiConventionalMemory */
    map[0].PhysicalStart = MAP_BASE;
    map[0].NumberOfPages = MAP_PAGES;
    map[1].Type = 2; /* EfiLoaderData */
    map[1].PhysicalStart = high;
    map[1].NumberOfPages = 1;
    map[2].Type = 5; /* EfiRuntimeServicesCode */
    map[2].PhysicalStart = high + 0x10000;
    map[2].NumberOfPages = 1;
    map[3].Type = 9; /* EfiACPIReclaimMemory */
    map[3].PhysicalStart = high + 0x20000;
    map[3].NumberOfPages = 1;
    map[4].Type = 10; /* EfiACPIMemoryNVS */
    map[4].PhysicalStart = high + 0x30000;
    map[4].NumberOfPages = 1;
    map[5].Type = 14; /* EfiPersistentMemory */
    map[5].PhysicalStart = high + 0x40000;
    map[5].NumberOfPages = 1;
    map[6].Type = 11; /* EfiMemoryMappedIO */
    map[6].PhysicalStart = 0xFEC00000ull;
    map[6].NumberOfPages = 1;
    map[7].Type = 0; /* EfiReservedMemoryType */
    map[7].PhysicalStart = high + 0x50000;
    map[7].NumberOfPages = 1;
    boot_map(map, 8);

    CHECK(pfa_range_overlaps_ram(MAP_BASE + 0x2000, 0x1000) != 0, "conventional memory is RAM");
    CHECK(pfa_range_overlaps_ram(high + 0x100, 4) != 0, "loader data is RAM");
    CHECK(pfa_range_overlaps_ram(high + 0x10000, 0x1000) != 0, "runtime-services code is RAM");
    CHECK(pfa_range_overlaps_ram(high + 0x20000, 0x1000) != 0, "ACPI reclaim memory is RAM");
    CHECK(pfa_range_overlaps_ram(high + 0x30FFC, 4) != 0, "ACPI NVS memory is RAM");
    CHECK(pfa_range_overlaps_ram(high + 0x40000, 0x1000) != 0, "persistent memory is RAM");
    CHECK(pfa_range_overlaps_ram(high + 0xF000, 0x2000) != 0,
          "a range reaching from a hole into runtime memory is RAM");
    CHECK(pfa_range_overlaps_ram(0xFEC00000ull, 0x1000) == 0, "device MMIO is not RAM");
    CHECK(pfa_range_overlaps_ram(high + 0x50000, 0x1000) == 0, "reserved memory is not RAM");
    CHECK(pfa_range_overlaps_ram(high + 0x1000, 0x1000) == 0, "a hole in the map is not RAM");
    CHECK(pfa_range_overlaps_ram(~0ull - 0x10, 0x100) != 0, "a wrapping range is refused");
    reset();
}

/* The gate answers over the whole map however many extents it holds.
 * Regression: #1342 -- the gate recorded at most 128 extents and, past them,
 * reported every address as RAM, so on a fragmented map kernel_device_map
 * refused the GIC and the console UART and aarch64 boot panicked. */
static void s_the_ram_gate_answers_past_128_extents(void) {
    enum { EXTENTS = 300 };
    static efi_desc_t map[EXTENTS + 1];
    const uint64_t first = MAP_BASE + MAP_PAGES * PAGE;
    memset(map, 0, sizeof(map));
    map[0].Type = 7; /* EfiConventionalMemory */
    map[0].PhysicalStart = MAP_BASE;
    map[0].NumberOfPages = MAP_PAGES;
    /* One page of RAM, one page of hole, EXTENTS times: no two extents merge. */
    for (uint64_t i = 1; i <= EXTENTS; ++i) {
        map[i].Type = (i % 2u) ? 7u : 2u; /* conventional and loader data */
        map[i].PhysicalStart = first + 2u * i * PAGE;
        map[i].NumberOfPages = 1;
    }
    boot_map(map, EXTENTS + 1);

    const uint64_t last = first + 2ull * EXTENTS * PAGE;
    CHECK(pfa_range_overlaps_ram(last, 0x1000) != 0, "the last extent is RAM");
    CHECK(pfa_range_overlaps_ram(first + 2ull * 200u * PAGE + 0x80, 4) != 0,
          "an extent past the 128th is RAM");
    CHECK(pfa_range_overlaps_ram(last - PAGE, 0x1000) == 0, "the hole before it is not RAM");
    CHECK(pfa_range_overlaps_ram(last + PAGE, 0x1000) == 0, "the page past the map is not RAM");
    CHECK(pfa_range_overlaps_ram(0x08000000ull, 0x10000) == 0, "device MMIO is not RAM");
    reset();
}

/* A descriptor anywhere in the map counts, however long the map is.
 * Regression: #1342 -- pfa_init read at most 4096 descriptors, so RAM named
 * after them was unknown to the gate and passed as a device address. */
static void s_the_ram_gate_reads_every_descriptor(void) {
    enum { DESCRIPTORS = 4200 };
    static efi_desc_t map[DESCRIPTORS];
    const uint64_t tail = 0x2000000ull;
    memset(map, 0, sizeof(map));
    map[0].Type = 7; /* EfiConventionalMemory */
    map[0].PhysicalStart = MAP_BASE;
    map[0].NumberOfPages = MAP_PAGES;
    for (uint64_t i = 1; i + 1 < DESCRIPTORS; ++i) {
        map[i].Type = 11; /* EfiMemoryMappedIO */
        map[i].PhysicalStart = 0x100000000ull + i * 2u * PAGE;
        map[i].NumberOfPages = 1;
    }
    map[DESCRIPTORS - 1].Type = 7;
    map[DESCRIPTORS - 1].PhysicalStart = tail;
    map[DESCRIPTORS - 1].NumberOfPages = 16;
    boot_map(map, DESCRIPTORS);

    CHECK(pfa_range_overlaps_ram(tail + 0x3000, 0x1000) != 0,
          "RAM named by the last descriptor is RAM");
    CHECK(pfa_range_overlaps_ram(0x100000000ull + 2u * PAGE, 0x1000) == 0,
          "device MMIO is not RAM");
    /* The free list reads the whole map too: the last descriptor's RAM is
     * allocatable. */
    uint64_t frame = pfa_alloc_pages_above(1, tail);
    CHECK(frame == tail, "RAM named by the last descriptor is on the free list");
    if (frame != 0) {
        pfa_free_pages(frame, 1);
    }
    reset();
}

/* A mapping that names a frame without having allocated it (a library
 * instance's alias of a link set's linear memory, linmem_slots.c) takes a
 * reference only on a frame the allocator handed out: a firmware or device
 * frame has no refcount to hold, pinning a free frame halts, and freeing an
 * untracked one would put it in the free pool. pfa_page_in_use is that test.
 * Regression: #694 */
static void s_a_frame_is_in_use_only_while_allocated(void) {
    (void)reset();
    uint64_t frame = pfa_alloc_pages(1);
    CHECK(frame != 0, "a frame is allocated");
    CHECK(pfa_page_in_use(frame) == 1, "an allocated frame is in use");
    CHECK(pfa_page_in_use(frame + 0x123) == 1, "any address inside it answers for the frame");
    pfa_pin_pages(frame, 1);
    pfa_free_pages(frame, 1);
    CHECK(pfa_page_in_use(frame) == 1, "a frame with a reference left is still in use");
    pfa_free_pages(frame, 1);
    CHECK(pfa_page_in_use(frame) == 0, "a frame whose last reference is dropped is not");
    CHECK(pfa_page_in_use(0xFEC00000ull) == 0, "a frame outside the tracked range is not");
    CHECK(pfa_page_in_use(0) == 0, "frame 0 is not");
    reset();
}

/* reset() with poisoning on and no process being served. */
static uint64_t reset_poisoned(void) {
    uint64_t baseline = reset();
    pfa_poison_enable();
    g_culprit = 0;
    g_killed_pid = 0;
    g_kill_requests = 0;
    return baseline;
}

static void s_a_freed_frame_holds_the_poison_pattern(void) {
    (void)reset_poisoned();
    uint64_t frame = pfa_alloc_pages(1);
    CHECK(frame != 0, "a frame is allocated");
    memset(physmem_test_phys_ptr(frame), 0x11, PAGE);
    pfa_free_pages(frame, 1);
    const uint64_t* words = (const uint64_t*)physmem_test_phys_ptr(frame);
    int all = 1;
    for (uint64_t i = 0; i < PAGE / 8u; ++i) {
        all &= words[i] == PFA_POISON_PATTERN;
    }
    CHECK(all, "every word of the freed frame is the poison pattern");
    reset();
}

/* Whether every byte of the `pages` frames at `phys` is zero. */
static int frames_are_zero(uint64_t phys, uint64_t pages) {
    const uint8_t* bytes = (const uint8_t*)physmem_test_phys_ptr(phys);
    for (uint64_t i = 0; i < pages * PAGE; ++i) {
        if (bytes[i] != 0u) {
            return 0;
        }
    }
    return 1;
}

/* pfa_alloc_pages_zeroed hands out frames that read as zeros: frames that come
 * back holding the poison pattern, and frames that still hold what their last
 * owner wrote because poisoning was not on when it freed them.
 * Regression: #174 */
static void s_a_zeroed_allocation_reads_as_zeros(void) {
    uint64_t baseline = reset_poisoned();
    uint64_t run = pfa_alloc_pages(3);
    CHECK(run != 0, "a run is allocated");
    memset(physmem_test_phys_ptr(run), 0x5a, 3u * PAGE);
    pfa_free_pages(run, 3);
    uint64_t again = pfa_alloc_pages_zeroed(3);
    CHECK(again == run, "the poisoned run is handed out again");
    CHECK(frames_are_zero(again, 3), "every byte of a poisoned run reads as zero");
    pfa_free_pages(again, 3);
    CHECK(pfa_free_bytes() == baseline, "nothing is lost");
    CHECK(pfa_quarantined_pages() == 0, "the zeroing is not mistaken for a write after free");

    (void)reset();
    run = pfa_alloc_pages(2);
    memset(physmem_test_phys_ptr(run), 0xa5, 2u * PAGE);
    pfa_free_pages(run, 2);
    again = pfa_alloc_pages_zeroed(2);
    CHECK(again == run, "the unpoisoned run is handed out again");
    CHECK(frames_are_zero(again, 2), "every byte of a run its last owner wrote reads as zero");
    pfa_free_pages(again, 2);

    CHECK(pfa_alloc_pages_zeroed(0) == 0, "a zero page count allocates nothing");
    reset();
}

static void s_an_untouched_freed_frame_is_handed_out_again(void) {
    uint64_t baseline = reset_poisoned();
    uint64_t frame = pfa_alloc_pages(1);
    pfa_free_pages(frame, 1);
    uint64_t again = pfa_alloc_pages(1);
    CHECK(again == frame, "a frame still holding the pattern is reused");
    pfa_free_pages(again, 1);
    CHECK(pfa_free_bytes() == baseline, "nothing is lost");
    CHECK(pfa_quarantined_pages() == 0, "nothing is quarantined");
    reset();
}

static void s_a_frame_written_after_free_is_quarantined(void) {
    uint64_t baseline = reset_poisoned();
    uint64_t frame = pfa_alloc_pages(1);
    pfa_free_pages(frame, 1);
    /* The stale mapping's write. */
    ((uint8_t*)physmem_test_phys_ptr(frame))[0x7c4] = 0x5a;
    uint64_t next = pfa_alloc_pages(1);
    CHECK(next != 0, "the allocation still succeeds");
    CHECK(next != frame, "the written frame is not handed out");
    CHECK(pfa_quarantined_pages() == 1, "it is quarantined");
    CHECK(pfa_page_in_use(frame) == 1, "a quarantined frame is never free");
    pfa_free_pages(next, 1);
    CHECK(pfa_free_bytes() == baseline - PAGE, "only the quarantined frame is gone");
    /* A free of it -- the stale owner's -- changes nothing. */
    pfa_free_pages(frame, 1);
    CHECK(pfa_free_bytes() == baseline - PAGE, "freeing a quarantined frame does nothing");
    CHECK(g_kill_requests == 0, "a write after free kills nobody: its writer is unknown");
    reset();
}

/* pfa_try_pin_page: every refusal leaves the count, the quarantine and the
 * serving process alone. g_culprit is a process throughout, so a violation
 * would show as a kill request (and as a panic were it the kernel). */
static void s_a_try_pin_takes_a_reference_on_a_held_frame(void) {
    uint64_t baseline = reset_poisoned();
    g_culprit = 7;
    uint64_t frame = pfa_alloc_pages(1);
    CHECK(pfa_try_pin_page(frame) == 1, "a held frame takes a reference");
    CHECK(pfa_try_pin_page(frame + 0x123) == 1, "any address inside the frame names it");
    pfa_free_pages(frame, 1);
    pfa_free_pages(frame, 1);
    CHECK(pfa_page_in_use(frame) == 1, "the frame outlives its owner's free");
    pfa_free_pages(frame, 1);
    CHECK(pfa_page_in_use(frame) == 0, "and is freed by the last reference");
    CHECK(pfa_free_bytes() == baseline, "nothing is lost");
    CHECK(g_kill_requests == 0, "nobody is killed");
    reset();
}

static void s_a_try_pin_of_a_free_frame_is_refused_without_a_violation(void) {
    uint64_t baseline = reset_poisoned();
    g_culprit = 7;
    uint64_t frame = pfa_alloc_pages(1);
    pfa_free_pages(frame, 1);
    CHECK(pfa_try_pin_page(frame) == 0, "a free frame is refused");
    CHECK(pfa_try_pin_page(0) == 0, "frame 0 is refused");
    CHECK(g_kill_requests == 0, "nobody is killed");
    CHECK(pfa_quarantined_pages() == 0, "nothing is quarantined");
    CHECK(pfa_page_in_use(frame) == 0, "the frame is still free");
    CHECK(pfa_free_bytes() == baseline, "and still in the free pool");
    CHECK(pfa_alloc_pages(1) == frame, "from which it is handed out again");
    reset();
}

static void s_a_try_pin_of_a_saturated_frame_is_refused_without_a_violation(void) {
    uint64_t baseline = reset_poisoned();
    g_culprit = 7;
    uint64_t frame = pfa_alloc_pages(1);
    for (int i = 0; i < 252; ++i) {
        pfa_pin_pages(frame, 1);
    }
    CHECK(pfa_try_pin_page(frame) == 1, "the 254th reference is taken");
    CHECK(pfa_try_pin_page(frame) == 0, "a 255th is refused");
    CHECK(g_kill_requests == 0, "nobody is killed");
    CHECK(pfa_quarantined_pages() == 0, "the frame is not quarantined");
    for (int i = 0; i < 253; ++i) {
        pfa_free_pages(frame, 1);
    }
    CHECK(pfa_page_in_use(frame) == 1, "253 frees leave the last of 254 references");
    pfa_free_pages(frame, 1);
    CHECK(pfa_free_bytes() == baseline, "which frees the frame");
    CHECK(g_kill_requests == 0, "and no free was a double free");
    reset();
}

static void s_a_try_pin_of_a_quarantined_frame_is_refused(void) {
    uint64_t baseline = reset_poisoned();
    g_culprit = 7;
    uint64_t frame = pfa_alloc_pages(1);
    pfa_free_pages(frame, 1);
    ((uint8_t*)physmem_test_phys_ptr(frame))[0x10] = 0x5a;
    uint64_t next = pfa_alloc_pages(1);
    CHECK(pfa_quarantined_pages() == 1, "the written frame is quarantined");
    CHECK(pfa_try_pin_page(frame) == 0, "a quarantined frame is refused");
    CHECK(pfa_quarantined_pages() == 1, "and stays quarantined");
    CHECK(g_kill_requests == 0, "nobody is killed");
    pfa_free_pages(next, 1);
    CHECK(pfa_free_bytes() == baseline - PAGE, "only the quarantined frame is gone");
    reset();
}

static void s_a_try_pin_of_an_untracked_frame_is_refused(void) {
    (void)reset_poisoned();
    g_culprit = 7;
    /* Far above the fake machine's RAM: device memory to the allocator. */
    CHECK(pfa_try_pin_page(0xFEE00000ull) == 0, "a frame above the tracked range is refused");
    CHECK(pfa_try_pin_page(1ull << 46) == 0, "however far above");
    CHECK(g_kill_requests == 0, "nobody is killed");
    reset();
}

static void s_a_run_skips_a_frame_written_after_free(void) {
    uint64_t baseline = reset_poisoned();
    uint64_t run = pfa_alloc_pages(4);
    pfa_free_pages(run, 4);
    ((uint8_t*)physmem_test_phys_ptr(run + 2u * PAGE))[8] ^= 0xff;
    uint64_t again = pfa_alloc_pages(4);
    CHECK(again != 0, "a 4-frame run is still allocated");
    CHECK(again + 4u * PAGE <= run + 2u * PAGE || again > run + 2u * PAGE,
          "the run does not contain the written frame");
    pfa_free_pages(again, 4);
    CHECK(pfa_free_bytes() == baseline - PAGE, "the run's other frames went back to the pool");
    reset();
}

static void s_frames_freed_before_poisoning_are_not_checked(void) {
    (void)reset();
    uint64_t frame = pfa_alloc_pages(1);
    pfa_free_pages(frame, 1);
    ((uint8_t*)physmem_test_phys_ptr(frame))[0] = 0x33;
    pfa_poison_enable();
    uint64_t again = pfa_alloc_pages(1);
    CHECK(again == frame, "a frame freed before the physmap existed holds no pattern to check");
    CHECK(pfa_quarantined_pages() == 0, "and is not quarantined");
    reset();
}

/* Runs `body` in a child, so a kpanic (abort) ends the child, not the suite.
 * Returns the wait status. */
static int in_child(void (*body)(void)) {
    fflush(stdout);
    pid_t pid = fork();
    if (pid == 0) {
        body();
        fflush(stdout);
        _exit(0);
    }
    int status = 0;
    if (pid < 0 || waitpid(pid, &status, 0) != pid) {
        return -1;
    }
    return status;
}

/* Exit codes the children report a failed expectation with. */
#define CHILD_NOT_KILLED 10
#define CHILD_NOT_QUARANTINED 11
#define CHILD_REUSED 12
#define CHILD_FREED_PAST_VIOLATION 13

static void double_free_by_process_7(void) {
    uint64_t baseline = reset_poisoned();
    g_culprit = 7;
    uint64_t frame = pfa_alloc_pages(1);
    pfa_free_pages(frame, 1);
    pfa_free_pages(frame, 1);
    if (g_killed_pid != 7 || g_kill_requests != 1) {
        _exit(CHILD_NOT_KILLED);
    }
    if (pfa_page_in_use(frame) != 1 || pfa_free_bytes() != baseline - PAGE) {
        _exit(CHILD_NOT_QUARANTINED);
    }
    for (uint64_t i = 0; i < 8u; ++i) {
        if (pfa_alloc_pages(1) == frame) {
            _exit(CHILD_REUSED);
        }
    }
}

static void pin_of_free_frame_by_process_7(void) {
    uint64_t baseline = reset_poisoned();
    g_culprit = 7;
    uint64_t frame = pfa_alloc_pages(1);
    pfa_free_pages(frame, 1);
    pfa_pin_pages(frame, 1);
    if (g_killed_pid != 7 || g_kill_requests != 1) {
        _exit(CHILD_NOT_KILLED);
    }
    if (pfa_page_in_use(frame) != 1 || pfa_free_bytes() != baseline - PAGE) {
        _exit(CHILD_NOT_QUARANTINED);
    }
    pfa_free_pages(frame, 1);
    if (pfa_free_bytes() != baseline - PAGE) {
        _exit(CHILD_NOT_QUARANTINED);
    }
}

/* A stale owner frees its two-frame range a second time after the second
 * frame went to a new owner. The violation at the first frame ends the free:
 * the new owner's frame keeps its reference and its contents. */
static void stale_range_free_by_process_7(void) {
    uint64_t baseline = reset_poisoned();
    g_culprit = 7;
    uint64_t a = pfa_alloc_pages(2);
    uint64_t b = a + PAGE;
    pfa_free_pages(a, 2);
    if (pfa_alloc_pages_above(1, b) != b) {
        _exit(CHILD_REUSED);
    }
    memset(physmem_test_phys_ptr(b), 0x77, PAGE);
    pfa_free_pages(a, 2);
    if (g_killed_pid != 7) {
        _exit(CHILD_NOT_KILLED);
    }
    if (pfa_page_in_use(b) != 1 || ((uint8_t*)physmem_test_phys_ptr(b))[PAGE - 1] != 0x77 ||
        pfa_free_bytes() != baseline - 2u * PAGE) {
        _exit(CHILD_FREED_PAST_VIOLATION);
    }
}

static void double_free_by_the_kernel(void) {
    (void)reset_poisoned();
    uint64_t frame = pfa_alloc_pages(1);
    pfa_free_pages(frame, 1);
    pfa_free_pages(frame, 1);
}

static void s_a_double_free_serving_a_process_kills_it(void) {
    int status = in_child(double_free_by_process_7);
    CHECK(WIFEXITED(status), "the kernel does not panic");
    CHECK(WIFEXITED(status) && WEXITSTATUS(status) != CHILD_NOT_KILLED,
          "the process it served is killed, once");
    CHECK(WIFEXITED(status) && WEXITSTATUS(status) != CHILD_NOT_QUARANTINED,
          "the frame is quarantined, out of the free pool");
    CHECK(WIFEXITED(status) && WEXITSTATUS(status) != CHILD_REUSED,
          "the frame is never handed out again");
    CHECK(WIFEXITED(status) && WEXITSTATUS(status) == 0, "nothing else went wrong");
}

static void s_a_pin_of_a_free_frame_serving_a_process_kills_it(void) {
    int status = in_child(pin_of_free_frame_by_process_7);
    CHECK(WIFEXITED(status), "the kernel does not panic");
    CHECK(WIFEXITED(status) && WEXITSTATUS(status) != CHILD_NOT_KILLED,
          "the process it served is killed, once");
    CHECK(WIFEXITED(status) && WEXITSTATUS(status) == 0,
          "the frame is quarantined and its later free does nothing");
}

static void s_a_violation_ends_the_free_of_its_range(void) {
    int status = in_child(stale_range_free_by_process_7);
    CHECK(WIFEXITED(status) && WEXITSTATUS(status) != CHILD_FREED_PAST_VIOLATION,
          "frames past the violation keep their new owner's reference and contents");
    CHECK(WIFEXITED(status) && WEXITSTATUS(status) == 0, "nothing else went wrong");
}

static void s_a_double_free_by_the_kernel_still_panics(void) {
    int status = in_child(double_free_by_the_kernel);
    CHECK(WIFSIGNALED(status) && WTERMSIG(status) == SIGABRT, "kernel context panics");
}

/* pfa_init over a map whose RAM reaches past the static refcount array installs
 * a larger one; a later pfa_init describes a new machine and starts from the
 * static array again, with nothing held.
 * Regression: #714 -- pfa_init reset the poison bitmap to the static one but
 * kept the larger refcount array, its tracked-page count and the frame it
 * starts at, so a frame of the old map still read as held, and
 * pfa_tables_to_physmap re-pointed the allocator at the old array. */
static void reinit_after_a_larger_map(void) {
    memset(&g_boot, 0, sizeof(g_boot));
    g_map[0].Type = 7;
    g_map[0].PhysicalStart = MAP_BASE;
    g_map[0].NumberOfPages = 64;
    g_map[1].Type = 7;
    g_map[1].PhysicalStart = 128ull * 1024 * 1024;
    g_map[1].NumberOfPages = 4096;
    g_boot.memory_map = g_map;
    g_boot.memory_map_size = sizeof(g_map);
    g_boot.memory_desc_size = sizeof(g_map[0]);
    pfa_init(&g_boot);
    uint64_t high = pfa_alloc_pages_above(1, 128ull * 1024 * 1024);
    if (high == 0 || !pfa_page_in_use(high)) {
        _exit(1);
    }
    (void)reset();
    pfa_tables_to_physmap();
    if (pfa_page_in_use(high)) {
        _exit(2);
    }
    uint64_t low = pfa_alloc_pages(1);
    if (low == 0 || !pfa_page_in_use(low)) {
        _exit(3);
    }
    pfa_free_pages(low, 1);
}

static void s_a_second_pfa_init_forgets_the_first_maps_frames(void) {
    int status = in_child(reinit_after_a_larger_map);
    CHECK(!(WIFEXITED(status) && WEXITSTATUS(status) == 1),
          "the first map's frame is held after allocation");
    CHECK(!(WIFEXITED(status) && WEXITSTATUS(status) == 2),
          "the first map's frame is not held after a second pfa_init");
    CHECK(WIFEXITED(status) && WEXITSTATUS(status) == 0,
          "the second map serves and takes back a frame");
}

static const wasmos_test_void_case_t k_cases[] = {
    {"a_freed_frame_holds_the_poison_pattern", s_a_freed_frame_holds_the_poison_pattern},
    {"a_zeroed_allocation_reads_as_zeros", s_a_zeroed_allocation_reads_as_zeros},
    {"an_untouched_freed_frame_is_handed_out_again",
     s_an_untouched_freed_frame_is_handed_out_again},
    {"a_frame_written_after_free_is_quarantined", s_a_frame_written_after_free_is_quarantined},
    {"a_try_pin_takes_a_reference_on_a_held_frame", s_a_try_pin_takes_a_reference_on_a_held_frame},
    {"a_try_pin_of_a_free_frame_is_refused_without_a_violation",
     s_a_try_pin_of_a_free_frame_is_refused_without_a_violation},
    {"a_try_pin_of_a_saturated_frame_is_refused_without_a_violation",
     s_a_try_pin_of_a_saturated_frame_is_refused_without_a_violation},
    {"a_try_pin_of_a_quarantined_frame_is_refused", s_a_try_pin_of_a_quarantined_frame_is_refused},
    {"a_try_pin_of_an_untracked_frame_is_refused", s_a_try_pin_of_an_untracked_frame_is_refused},
    {"a_run_skips_a_frame_written_after_free", s_a_run_skips_a_frame_written_after_free},
    {"frames_freed_before_poisoning_are_not_checked",
     s_frames_freed_before_poisoning_are_not_checked},
    {"a_double_free_serving_a_process_kills_it", s_a_double_free_serving_a_process_kills_it},
    {"a_pin_of_a_free_frame_serving_a_process_kills_it",
     s_a_pin_of_a_free_frame_serving_a_process_kills_it},
    {"a_violation_ends_the_free_of_its_range", s_a_violation_ends_the_free_of_its_range},
    {"a_double_free_by_the_kernel_still_panics", s_a_double_free_by_the_kernel_still_panics},
    {"a_frame_is_in_use_only_while_allocated", s_a_frame_is_in_use_only_while_allocated},
    {"a_checkerboard_of_frees_is_all_free", s_a_checkerboard_of_frees_is_all_free},
    {"fragmented_memory_freed_is_contiguous_again", s_fragmented_memory_freed_is_contiguous_again},
    {"a_frame_freed_into_a_fragmented_list_can_be_allocated",
     s_a_frame_freed_into_a_fragmented_list_can_be_allocated},
    {"an_above_allocation_that_splits_an_extent_keeps_both_remnants",
     s_an_above_allocation_that_splits_an_extent_keeps_both_remnants},
    {"a_between_allocation_stays_below_its_ceiling",
     s_a_between_allocation_stays_below_its_ceiling},
    {"boot_tables_land_inside_the_bootstrap_window",
     s_boot_tables_land_inside_the_bootstrap_window},
    {"a_window_too_small_for_the_boot_tables_panics",
     s_a_window_too_small_for_the_boot_tables_panics},
    {"only_ranges_inside_firmware_acpi_memory_are_firmware_tables",
     s_only_ranges_inside_firmware_acpi_memory_are_firmware_tables},
    {"the_ram_gate_counts_every_type_the_physmap_maps",
     s_the_ram_gate_counts_every_type_the_physmap_maps},
    {"the_ram_gate_answers_past_128_extents", s_the_ram_gate_answers_past_128_extents},
    {"the_ram_gate_reads_every_descriptor", s_the_ram_gate_reads_every_descriptor},
    {"a_second_pfa_init_forgets_the_first_maps_frames",
     s_a_second_pfa_init_forgets_the_first_maps_frames},
};

int main(void) {
    printf("test_physmem\n");
    g_backing = calloc(1, WINDOW_BYTES);
    if (!g_backing) {
        printf("test_physmem: no host memory for the map\n");
        return 1;
    }

    uint64_t seed = wasmos_test_run_all_void(k_cases, (int)(sizeof(k_cases) / sizeof(k_cases[0])));

    printf("  %d checks, %d failures\n", g_checks, g_failures);
    if (g_failures) {
        wasmos_test_report_seed(seed);
        printf("test_physmem: FAIL\n");
        return 1;
    }
    printf("test_physmem: OK\n");
    return 0;
}
