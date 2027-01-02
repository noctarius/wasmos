/* paging.c - aarch64 stage-1 translation tables behind paging.h.
 *
 * 48-bit VAs, 4 KiB granule, four levels in both halves (TCR_EL1 from
 * entry.S), so the level indices are the x86_64 PML4/PDPT/PD/PT indices and
 * paging.h's slot language applies unchanged:
 *   - a root table is a TTBR0 level-0 table: slot 0 is the low identity slot
 *     (kernel root only, cloned or stripped per address space), slot 1 the
 *     user slot, every other slot empty;
 *   - the kernel half is one TTBR1 level-0 table shared by every address
 *     space and never switched. Its slot 511 holds the kernel image, mapped
 *     per section, the EFI runtime and platform-device spans, and the
 *     framebuffer and device-window spans, slot KERNEL_PHYSMAP_TOP_INDEX the
 *     physmap of all RAM (physmap.h), and the slots below it the
 *     linear-memory window. A walk of an upper-half VA uses it whatever root
 *     it is given.
 *
 * Tables are reached through the physmap (table_ptr); before paging_init
 * switches TTBR1, through entry.S's bootstrap window. Descriptor fields follow ARM ARM D8.3:
 * MAIR index 0 is Device-nGnRE, 1 Normal write-back (entry.S programs MAIR).
 *
 * TLB maintenance uses the inner-shareable broadcast forms, so an invalidation
 * reaches every CPU: paging_invalidate does more than paging.h asks, and
 * paging_invalidate_range_all needs no shootdown request.
 *
 * Every root carries an 8-bit ASID (TCR_EL1.AS = 0, A1 = 0: TTBR0 supplies
 * it), and a root value is the TTBR0 value: the table frame in bits 47:12 and
 * the ASID in bits 55:48. The kernel root has ASID 0. Every TTBR0 leaf is
 * non-global, so a translation is tagged with the ASID of the root it was
 * walked in, and a root switch keeps the other roots' entries. TTBR1 leaves
 * are global. Table walks reach a root through table_ptr, which keeps only the
 * output-address field, so a root's ASID never reaches the table address. */
#include "paging.h"
#include "klog.h"
#include "kpanic.h"
#include "memory.h"
#include "physmap.h"
#include "physmem.h"
#include "sync/spinlock.h"
#include "arch/aarch64/paging_leaf.h"
#include <stdint.h>

/* Serialises every change to the page tables. The kernel half of every root
 * shares its intermediate tables, so two CPUs mapping into the same absent
 * range would each allocate a table and install it in the same entry, and the
 * second install discards the first CPU's mapping (and leaks its frame). Leaf
 * lock apart from the physical frame allocator, which never calls back into
 * paging. Lookups (paging_virt_to_phys*) read without it: tables are only ever
 * installed under it, never freed while shared. */
static ksync_spinlock_t g_paging_lock;
/* Odd while a live leaf entry is between its break and its make; written only
 * under g_paging_lock, read locklessly by paging_fault_retry_after_remap. */
static uint32_t g_bbm_seq;

#define ENTRIES_PER_TABLE 512u
#define PAGE_SIZE_4K 0x1000ULL
#define LEVEL1_BLOCK (1ULL << 30)
#define LEVEL2_BLOCK (1ULL << 21)

#define ROOT_ASID_SHIFT 48
#define ASID_COUNT 256u
/* Shared by every root created while ASIDs 1..ASID_OVERFLOW-1 are all taken.
 * Such roots cannot keep entries apart, so a switch into one drops the
 * ASID's entries first (paging_switch_root, restore_context). */
#define ASID_OVERFLOW 255u
/* ASIDs held by a live root, under g_paging_lock. ASID 0 is the kernel
 * root's and is never handed out. */
static uint8_t g_asid_used[ASID_COUNT];

uint64_t paging_root_frame(uint64_t root_table) {
    return root_table & DESC_OA_MASK;
}

static uint32_t root_asid(uint64_t root_table) {
    return (uint32_t)(root_table >> ROOT_ASID_SHIFT) & (ASID_COUNT - 1u);
}

/* A free ASID, or ASID_OVERFLOW when none is. Under g_paging_lock. */
static uint32_t asid_alloc(void) {
    for (uint32_t asid = 1; asid < ASID_OVERFLOW; ++asid) {
        if (!g_asid_used[asid]) {
            g_asid_used[asid] = 1u;
            return asid;
        }
    }
    return ASID_OVERFLOW;
}

#define USER_L0_INDEX 1u
#define LOW_L0_INDEX 0u
#define KERNEL_L0_INDEX 511u
/* Level-1 entries of the kernel root's low slot: entry.S's identity map of
 * [0, KERNEL_BOOT_IDENTITY_BYTES). */
#define IDENTITY_L1_COUNT ((uint32_t)(KERNEL_BOOT_IDENTITY_BYTES / LEVEL1_BLOCK))

static uint64_t g_kernel_root;  /* TTBR0 table of the kernel address space */
static uint64_t g_kernel_hi_l0; /* TTBR1 table, shared */

extern uint8_t __kernel_start[];
extern uint8_t __kernel_rodata_start[];
extern uint8_t __kernel_data_start[];
extern uint8_t __kernel_end[];
extern void aarch64_switch_ttbr1(uint64_t ttbr1);
/* platform_aarch64.c: the console UART's handover from entry.S's bootstrap
 * window. aarch64_platform_console_uart_phys is the physical address of the
 * console UART's registers, or 0 when it is a type platform_aarch64.c does not
 * drive. aarch64_platform_console_uart_moved gives the console its VA in the
 * tables paging_init just loaded, or 0 when it could not be mapped there, which
 * stops the console; a UART the bootstrap window did not reach is programmed
 * there and driven from then on. */
uint64_t aarch64_platform_console_uart_phys(void);
void aarch64_platform_console_uart_moved(uintptr_t va);

/* Set once paging_init has loaded the TTBR1 table holding the physmap. */
static uint8_t g_physmap_live;

/* A table frame's kernel address: through the physmap once it is live, before
 * that through entry.S's bootstrap window, which covers every frame
 * alloc_table hands out until then. `phys` may be a root handle: the ASID above the
 * output-address field is not part of the frame. */
static volatile uint64_t* table_ptr(uint64_t phys) {
    phys &= DESC_OA_MASK;
    if (g_physmap_live) {
        return (volatile uint64_t*)phys_to_virt(phys);
    }
    return ptr_cast(uint64_t, (phys | KERNEL_HIGHER_HALF_BASE));
}

static uint64_t entry_phys(uint64_t entry) {
    return entry & DESC_OA_MASK;
}

static int entry_is_table(uint64_t entry) {
    return (entry & (DESC_VALID | DESC_TABLE)) == (DESC_VALID | DESC_TABLE);
}

static int entry_is_block(uint64_t entry) {
    return (entry & (DESC_VALID | DESC_TABLE)) == DESC_VALID;
}

static int virt_is_upper(uint64_t virt) {
    return (virt >> 48) == 0xFFFFu;
}

static int virt_is_lower(uint64_t virt) {
    return (virt >> 48) == 0u;
}

static uint32_t l0_index(uint64_t virt) {
    return (uint32_t)((virt >> 39) & 0x1FFu);
}

static uint32_t l1_index(uint64_t virt) {
    return (uint32_t)((virt >> 30) & 0x1FFu);
}

static uint32_t l2_index(uint64_t virt) {
    return (uint32_t)((virt >> 21) & 0x1FFu);
}

static uint32_t l3_index(uint64_t virt) {
    return (uint32_t)((virt >> 12) & 0x1FFu);
}

/* The level-0 table a walk of `virt` starts from: the shared TTBR1 table for
 * an upper-half VA, root_table for a lower-half one, 0 for a non-canonical
 * VA. */
static uint64_t walk_l0(uint64_t root_table, uint64_t virt) {
    if (virt_is_upper(virt)) {
        return g_kernel_hi_l0;
    }
    if (virt_is_lower(virt)) {
        return root_table;
    }
    return 0;
}

static void zero_table(uint64_t phys) {
    volatile uint64_t* t = table_ptr(phys);
    for (uint32_t i = 0; i < ENTRIES_PER_TABLE; ++i) {
        t[i] = 0;
    }
}

static int alloc_table(uint64_t* out_phys) {
    uint64_t phys = g_physmap_live ? pfa_alloc_pages(1)
                                   : pfa_alloc_pages_below(1, KERNEL_BOOTSTRAP_WINDOW_BYTES);
    if (!phys) {
        return -1;
    }
    zero_table(phys);
    *out_phys = phys;
    return 0;
}

/* Store `desc`, which makes a newly built table reachable, into *entry. The
 * table's own stores -- its zeroing in alloc_table and any entries written
 * since -- are ordered before the descriptor: a table walker on any CPU,
 * including a speculative walk, may follow the descriptor as soon as it is
 * visible, and without the barrier it could read the frame's previous contents
 * as translations (ARM ARM D8.2.6; Linux's pmd_populate path orders the same
 * way). */
static void table_publish(volatile uint64_t* entry, uint64_t desc) {
    __asm__ volatile("dmb ishst" ::: "memory");
    *entry = desc;
}

/* Make table and descriptor stores visible to the table walker before a
 * translation that depends on them (ARM ARM D8.2.6). */
static void table_store_barrier(void) {
    __asm__ volatile("dsb ishst\n"
                     "isb" ::
                         : "memory");
}

static void tlb_invalidate_page(uint64_t virt) {
    uint64_t operand = (virt >> 12) & 0xFFFFFFFFFFFULL;
    __asm__ volatile("dsb ishst\n"
                     "tlbi vaae1is, %0\n"
                     "dsb ish\n"
                     "isb" ::"r"(operand)
                     : "memory");
}

static void tlb_invalidate_all(void) {
    __asm__ volatile("dsb ishst\n"
                     "tlbi vmalle1is\n"
                     "dsb ish\n"
                     "isb" ::
                         : "memory");
}

/* Drop every non-global entry tagged with `asid`, on every CPU, with any walk
 * cached for it: invalidation by ASID covers every level of the walk, not only
 * the leaf. Global (TTBR1) entries and other ASIDs' entries stay cached. */
static void tlb_invalidate_asid(uint32_t asid) {
    uint64_t operand = (uint64_t)asid << ROOT_ASID_SHIFT;
    __asm__ volatile("dsb ishst\n"
                     "tlbi aside1is, %0\n"
                     "dsb ish\n"
                     "isb" ::"r"(operand)
                     : "memory");
}

void paging_invalidate(uint64_t virt) {
    tlb_invalidate_page(virt);
}

/* Ranges longer than this drop the whole TLB instead of page by page. */
#define TLB_RANGE_PAGE_LIMIT 64u

/* TLBI ...IS is broadcast to every CPU in the inner-shareable domain, and the
 * DSB ISH after it completes only once every CPU has dropped the entries, so
 * no shootdown request is needed (ARM ARM D8.13.4). */
void paging_invalidate_range_all(uint64_t virt, uint64_t len) {
    uint64_t start = virt & ~0xFFFULL;
    uint64_t end = virt + len;
    if (len == 0u) {
        return;
    }
    if (end < virt || (end - start) / PAGE_SIZE_4K > TLB_RANGE_PAGE_LIMIT) {
        tlb_invalidate_all();
        return;
    }
    __asm__ volatile("dsb ishst" ::: "memory");
    for (uint64_t page = start; page < end; page += PAGE_SIZE_4K) {
        uint64_t operand = (page >> 12) & 0xFFFFFFFFFFFULL;
        __asm__ volatile("tlbi vaae1is, %0" ::"r"(operand) : "memory");
    }
    __asm__ volatile("dsb ish\n"
                     "isb" ::
                         : "memory");
}

/* Clean the data cache and invalidate the instruction cache to the point of
 * unification over [addr, addr + len), so instructions written through a data
 * mapping are what the next fetch sees (ARM ARM D7.5.9). Line sizes come from
 * CTR_EL0. */
void paging_sync_instruction_cache(const void* addr, uint64_t len) {
    uint64_t ctr;
    __asm__ volatile("mrs %0, ctr_el0" : "=r"(ctr));
    uint64_t dline = 4ULL << ((ctr >> 16) & 0xFu);
    uint64_t iline = 4ULL << (ctr & 0xFu);
    uint64_t start = (uint64_t)(uintptr_t)addr;
    uint64_t end = start + len;
    for (uint64_t p = start & ~(dline - 1u); p < end; p += dline) {
        __asm__ volatile("dc cvau, %0" ::"r"(p) : "memory");
    }
    __asm__ volatile("dsb ish" ::: "memory");
    for (uint64_t p = start & ~(iline - 1u); p < end; p += iline) {
        __asm__ volatile("ic ivau, %0" ::"r"(p) : "memory");
    }
    __asm__ volatile("dsb ish\n"
                     "isb" ::
                         : "memory");
}

/* Leaf attributes for a MEM_REGION_FLAG_* mask. Kernel mappings are never
 * executable at EL0 and user mappings never at EL1; device memory is never
 * executable. Callers add DESC_NG for a TTBR0 address (ttbr0_leaf_attrs). */
static uint64_t leaf_attrs(uint64_t flags) {
    uint64_t attrs = DESC_VALID | DESC_AF;
    if (flags & MEM_REGION_FLAG_DEVICE) {
        attrs |= DESC_ATTR_DEVICE | DESC_PXN | DESC_UXN;
    } else {
        attrs |= DESC_ATTR_NORMAL | DESC_SH_INNER;
    }
    if (!(flags & MEM_REGION_FLAG_WRITE)) {
        attrs |= DESC_AP_RDONLY;
    }
    if (flags & MEM_REGION_FLAG_USER) {
        attrs |= DESC_AP_EL0 | DESC_NG | DESC_PXN;
        if (!(flags & MEM_REGION_FLAG_EXEC)) {
            attrs |= DESC_UXN;
        }
    } else {
        attrs |= DESC_UXN;
        if (!(flags & MEM_REGION_FLAG_EXEC)) {
            attrs |= DESC_PXN;
        }
    }
    return attrs;
}

/* leaf_attrs for a leaf in a TTBR0 table: not global, so it is tagged with the
 * walking root's ASID. TTBR0 is per root -- even a supervisor mapping in the
 * low or user slot may differ between roots -- so a global entry there would
 * answer for every root. */
static uint64_t ttbr0_leaf_attrs(uint64_t flags) {
    return leaf_attrs(flags) | DESC_NG;
}

/* Whether a block already provides the translation a 4 KiB request asks for:
 * same frame, same memory type, writable when write is asked. Such a request
 * changes nothing worth splitting the block for. */
static int block_satisfies(uint64_t block, uint64_t block_size, uint64_t virt, uint64_t phys,
                           uint64_t flags) {
    uint64_t mapped = entry_phys(block) + (virt & (block_size - 1u));
    if (mapped != (phys & ~0xFFFULL)) {
        return 0;
    }
    uint64_t want_type = (flags & MEM_REGION_FLAG_DEVICE) ? DESC_ATTR_DEVICE : DESC_ATTR_NORMAL;
    if ((block & DESC_ATTR_MASK) != want_type) {
        return 0;
    }
    if ((flags & MEM_REGION_FLAG_WRITE) && (block & DESC_AP_RDONLY)) {
        return 0;
    }
    if ((flags & MEM_REGION_FLAG_USER) != 0) {
        return 0;
    }
    return 1;
}

/* Replace the block at *entry, which maps `block_size` bytes at `block_va`,
 * with a next-level table of equivalent blocks or pages, by break-before-make
 * (ARM ARM D8.16.1): the entry is invalidated and the TLB flushed before the
 * table is installed. Between the two, every access to the range faults, so a
 * block covering the running kernel image is refused: it would fault the CPU
 * performing the split. Returns 0 or -1. */
static int split_block(volatile uint64_t* entry, uint64_t block_va, uint64_t block_size) {
    uint64_t block = *entry;
    uint64_t base = entry_phys(block);
    uint64_t kernel_lo = (uint64_t)(uintptr_t)__kernel_start - KERNEL_HIGHER_HALF_BASE;
    uint64_t kernel_hi = (uint64_t)(uintptr_t)__kernel_end - KERNEL_HIGHER_HALF_BASE;
    if (base < kernel_hi && kernel_lo < base + block_size) {
        klog_printf("[paging] refusing to split the block holding the kernel va=%016llx\n",
                    (unsigned long long)block_va);
        return -1;
    }
    uint64_t next_size = block_size == LEVEL1_BLOCK ? LEVEL2_BLOCK : PAGE_SIZE_4K;
    uint64_t kind = next_size == PAGE_SIZE_4K ? DESC_PAGE : 0;
    uint64_t table = 0;
    if (alloc_table(&table) != 0) {
        return -1;
    }
    volatile uint64_t* t = table_ptr(table);
    uint64_t attrs = block & DESC_LEAF_ATTRS;
    for (uint32_t i = 0; i < ENTRIES_PER_TABLE; ++i) {
        t[i] = (base + (uint64_t)i * next_size) | attrs | DESC_VALID | kind;
    }
    *entry = 0;
    tlb_invalidate_all();
    table_publish(entry, table | DESC_VALID | DESC_TABLE);
    table_store_barrier();
    return 0;
}

/* The next-level table below *entry, allocating it when the entry is invalid.
 * A block is split first. Returns 0 with *out_phys set, or -1. */
static int ensure_table(volatile uint64_t* entry, uint64_t entry_va, uint64_t entry_size,
                        uint64_t* out_phys) {
    if (entry_is_table(*entry)) {
        *out_phys = entry_phys(*entry);
        return 0;
    }
    if (entry_is_block(*entry)) {
        if (split_block(entry, entry_va, entry_size) != 0) {
            return -1;
        }
        *out_phys = entry_phys(*entry);
        return 0;
    }
    uint64_t phys = 0;
    if (alloc_table(&phys) != 0) {
        return -1;
    }
    table_publish(entry, phys | DESC_VALID | DESC_TABLE);
    table_store_barrier();
    *out_phys = phys;
    return 0;
}

/* Maps the 4 KiB page at `va` (slot 511 of TTBR1) to `phys` below the
 * level-1 table hi_l1, with leaf_attrs(flags). Called only from paging_init,
 * before the TTBR1 table holding hi_l1 is loaded. Returns 0, or -1 when a
 * table frame could not be allocated. */
static int map_boot_page(uint64_t hi_l1, uint64_t va, uint64_t phys, uint64_t flags) {
    uint64_t l2 = 0;
    uint64_t l3 = 0;
    if (ensure_table(
            &table_ptr(hi_l1)[l1_index(va)], va & ~(LEVEL1_BLOCK - 1u), LEVEL1_BLOCK, &l2) != 0 ||
        ensure_table(&table_ptr(l2)[l2_index(va)], va & ~(LEVEL2_BLOCK - 1u), LEVEL2_BLOCK, &l3) !=
            0) {
        return -1;
    }
    table_ptr(l3)[l3_index(va)] = phys | leaf_attrs(flags) | DESC_PAGE;
    return 0;
}

/* Maps the image VAs [start, end), page-aligned, below hi_l1 to their load
 * addresses (VA - KERNEL_HIGHER_HALF_BASE) with leaf_attrs(flags)
 * (map_boot_page). Returns 0, or -1 when a table frame could not be
 * allocated. */
static int map_image_range(uint64_t hi_l1, uint64_t start, uint64_t end, uint64_t flags) {
    for (uint64_t va = start; va < end; va += PAGE_SIZE_4K) {
        if (map_boot_page(hi_l1, va, va - KERNEL_HIGHER_HALF_BASE, flags) != 0) {
            return -1;
        }
    }
    return 0;
}

/* Maps the console UART's register page(s) below hi_l1 at their
 * kernel_device_map address (arch/aarch64/device_map.h), exactly as
 * kernel_device_map would, so the console has a mapping the instant the new
 * TTBR1 is loaded; kernel_device_map later finds the pages present. Returns
 * the UART's VA in the new tables, or 0 when there is no UART the platform
 * drives, it lies outside the device span or in RAM, or a table frame could
 * not be allocated. */
static uintptr_t map_boot_console(uint64_t hi_l1) {
    uint64_t phys = aarch64_platform_console_uart_phys();
    uint64_t end = phys + PAGE_SIZE_4K;
    if (phys == 0u || end < phys || end > KERNEL_DEVICE_MAP_BYTES ||
        pfa_range_overlaps_ram(phys, PAGE_SIZE_4K)) {
        return 0;
    }
    for (uint64_t page = phys & ~(PAGE_SIZE_4K - 1u); page < end; page += PAGE_SIZE_4K) {
        if (map_boot_page(hi_l1,
                          KERNEL_DEVICE_MAP_VA + page,
                          page,
                          MEM_REGION_FLAG_READ | MEM_REGION_FLAG_WRITE | MEM_REGION_FLAG_DEVICE) !=
            0) {
            return 0;
        }
    }
    return (uintptr_t)(KERNEL_DEVICE_MAP_VA + phys);
}

/* One pass of the physmap build (paging_init): the level-1 table of the
 * physmap slot, and the physical span [floor, ceiling) of each RAM run that the
 * pass maps. A failed physmap_map_range records in fail_base the start of the
 * run it was mapping and in fail_phys the physical address it had reached. */
typedef struct {
    uint64_t l1;
    uint64_t floor;
    uint64_t ceiling;
    uint64_t fail_base;
    uint64_t fail_phys;
} physmap_pass_t;

/* The next-level physmap table below *entry, allocating it when the entry is
 * invalid. The physmap's level-1 and level-2 entries are invalid or tables,
 * never blocks. A new table's frame comes from [mapped_base, mapped_end), RAM
 * the physmap already maps, when that span has a free frame, and otherwise
 * from below the bootstrap window, which the physmap maps before any other RAM
 * and entry.S's window maps until the TTBR1 switch; table_ptr reaches the
 * frame through whichever is live. Returns 0 with *out_phys set, or -1 when no
 * frame could be allocated. */
static int physmap_table(volatile uint64_t* entry, uint64_t mapped_base, uint64_t mapped_end,
                         uint64_t* out_phys) {
    if (entry_is_table(*entry)) {
        *out_phys = entry_phys(*entry);
        return 0;
    }
    uint64_t phys = 0;
    if (mapped_end > mapped_base) {
        phys = pfa_alloc_pages_between(1, mapped_base, mapped_end);
    }
    if (!phys) {
        phys = pfa_alloc_pages_below(1, KERNEL_BOOTSTRAP_WINDOW_BYTES);
    }
    if (!phys) {
        return -1;
    }
    zero_table(phys);
    table_publish(entry, phys | DESC_VALID | DESC_TABLE);
    table_store_barrier();
    *out_phys = phys;
    return 0;
}

/* pfa_for_each_physmap_range callback: maps the part of the RAM run
 * [base, base + bytes) inside the pass's [floor, ceiling) and below
 * KERNEL_PHYSMAP_BYTES into the physmap below the pass's level-1 table, as
 * 4 KiB pages: Normal write-back, read/write, never executable, global.
 * Entries only go from invalid to valid, and a TLB never holds an entry that
 * generates a Translation fault (ARM ARM, TLB maintenance requirements), so no
 * TLB maintenance is needed whether or not the physmap is live. Each 2 MiB
 * chunk's leaves are made visible to the table walker (table_store_barrier)
 * before the next table is allocated, so a table frame taken from the part of
 * the run mapped so far (physmap_table) is reachable when it is zeroed; the
 * first tables of a run come from below the bootstrap window. Returns 0, or -1
 * when a table frame could not be allocated, with the pass's fail_base and
 * fail_phys set. */
static int physmap_map_range(uint64_t base, uint64_t bytes, void* opaque) {
    physmap_pass_t* pass = (physmap_pass_t*)opaque;
    uint64_t start = (base + PAGE_SIZE_4K - 1u) & ~(PAGE_SIZE_4K - 1u);
    uint64_t end = (base + bytes) & ~(PAGE_SIZE_4K - 1u);
    if (start < pass->floor) {
        start = pass->floor;
    }
    if (end > pass->ceiling) {
        end = pass->ceiling;
    }
    if (end > KERNEL_PHYSMAP_BYTES) {
        klog_printf("[paging] physmap: RAM above %016llx not mapped\n",
                    (unsigned long long)KERNEL_PHYSMAP_BYTES);
        end = KERNEL_PHYSMAP_BYTES;
    }
    uint64_t attrs = leaf_attrs(MEM_REGION_FLAG_WRITE) | DESC_PAGE;
    uint64_t phys = start;
    while (phys < end) {
        uint64_t va = KERNEL_PHYSMAP_BASE + phys;
        uint64_t l2 = 0;
        uint64_t l3 = 0;
        if (physmap_table(&table_ptr(pass->l1)[l1_index(va)], start, phys, &l2) != 0 ||
            physmap_table(&table_ptr(l2)[l2_index(va)], start, phys, &l3) != 0) {
            pass->fail_base = start;
            pass->fail_phys = phys;
            return -1;
        }
        volatile uint64_t* t3 = table_ptr(l3);
        uint64_t chunk_end = (phys & ~(LEVEL2_BLOCK - 1u)) + LEVEL2_BLOCK;
        if (chunk_end > end) {
            chunk_end = end;
        }
        for (; phys < chunk_end; phys += PAGE_SIZE_4K) {
            t3[l3_index(KERNEL_PHYSMAP_BASE + phys)] = phys | attrs;
        }
        table_store_barrier();
    }
    return 0;
}

/* Builds the kernel's own tables and switches both TTBRs to them, replacing
 * entry.S's bootstrap tables:
 *   - a TTBR1 level-0 table whose slot 511 maps the kernel image and nothing
 *     else, as 4 KiB pages by section (linker.ld): .text read-only and
 *     executable, .rodata read-only, .data, .bss and the boot stack
 *     read/write; none of it executable at EL0, only .text at EL1;
 *   - the physmap in TTBR1 slot KERNEL_PHYSMAP_TOP_INDEX, 4 KiB pages over
 *     every RAM run of boot_info's memory map (pfa_for_each_physmap_range),
 *     below the bootstrap window at this point;
 *   - the kernel root, whose low slot is the identity map of
 *     [0, KERNEL_BOOT_IDENTITY_BYTES) as 1 GiB blocks, exactly as the
 *     bootstrap built it.
 * The TTBR0 switch keeps every translation and block size, so it is a plain
 * register write. The TTBR1 switch changes every upper-half translation, so it
 * runs through aarch64_switch_ttbr1's identity alias. The bootstrap window is
 * gone from that instruction on, so whatever was reached through it moves
 * before anything can log, fault or allocate: the console UART is mapped at
 * its kernel_device_map address in the new tables before the switch
 * (map_boot_console) and handed its new VA as the first step after it, and
 * the frame allocator's tables move to the physmap next
 * (pfa_tables_to_physmap). Everything reached through the physmap until the
 * next step lies below the bootstrap window: the frame allocator's tables,
 * which pfa_init allocates there, and the tables of the physmap itself. The
 * memory map is read through the identity map, and the loader places it below
 * 4 GiB. The physmap then extends over the RAM at and above the window
 * through itself, on the boot CPU before any other CPU runs and before
 * anything else allocates, with its tables taken from that RAM as it is
 * mapped (physmap_map_range); the one line it may log goes to the console,
 * which needs no allocation. Table frames made before the switch come from
 * below the bootstrap window, and no table frame is ever freed. Returns 0, or
 * -1 when the memory map is missing or a frame could not be allocated before
 * the switch. A frame that cannot be allocated after the switch panics
 * ("physmap_extend_failed", a = the start of the run being mapped, b = the
 * physical address reached): no way back to the bootstrap tables exists, and
 * the allocator would hand out RAM the physmap does not map. */
int paging_init(const boot_info_t* boot_info) {
    uint64_t root = 0;
    uint64_t low_l1 = 0;
    uint64_t hi_l0 = 0;
    uint64_t hi_l1 = 0;
    physmap_pass_t low_pass = {0, 0, KERNEL_BOOTSTRAP_WINDOW_BYTES, 0, 0};
    if (alloc_table(&root) != 0 || alloc_table(&low_l1) != 0 || alloc_table(&hi_l0) != 0 ||
        alloc_table(&hi_l1) != 0 || alloc_table(&low_pass.l1) != 0) {
        klog_write("[paging] table alloc failed\n");
        return -1;
    }
    if (pfa_for_each_physmap_range(boot_info, physmap_map_range, &low_pass) != 0) {
        klog_write("[paging] physmap build failed\n");
        return -1;
    }
    uint64_t text = (uint64_t)(uintptr_t)__kernel_start;
    uint64_t rodata = (uint64_t)(uintptr_t)__kernel_rodata_start;
    uint64_t data = (uint64_t)(uintptr_t)__kernel_data_start;
    uint64_t end = ((uint64_t)(uintptr_t)__kernel_end + PAGE_SIZE_4K - 1u) & ~(PAGE_SIZE_4K - 1u);
    if (map_image_range(hi_l1, text, rodata, MEM_REGION_FLAG_READ | MEM_REGION_FLAG_EXEC) != 0 ||
        map_image_range(hi_l1, rodata, data, MEM_REGION_FLAG_READ) != 0 ||
        map_image_range(hi_l1, data, end, MEM_REGION_FLAG_READ | MEM_REGION_FLAG_WRITE) != 0) {
        klog_write("[paging] image table alloc failed\n");
        return -1;
    }
    uintptr_t console = map_boot_console(hi_l1);
    volatile uint64_t* low = table_ptr(low_l1);
    uint64_t device = ttbr0_leaf_attrs(MEM_REGION_FLAG_WRITE | MEM_REGION_FLAG_DEVICE);
    uint64_t normal = ttbr0_leaf_attrs(MEM_REGION_FLAG_WRITE | MEM_REGION_FLAG_EXEC);
    low[0] = device;
    for (uint32_t i = 1; i < IDENTITY_L1_COUNT; ++i) {
        low[i] = ((uint64_t)i * LEVEL1_BLOCK) | normal;
    }
    table_ptr(root)[LOW_L0_INDEX] = low_l1 | DESC_VALID | DESC_TABLE;
    table_ptr(hi_l0)[KERNEL_L0_INDEX] = hi_l1 | DESC_VALID | DESC_TABLE;
    table_ptr(hi_l0)[KERNEL_PHYSMAP_TOP_INDEX] = low_pass.l1 | DESC_VALID | DESC_TABLE;
    table_store_barrier();
    __asm__ volatile("msr ttbr0_el1, %0\n"
                     "isb" ::"r"(root)
                     : "memory");
    tlb_invalidate_all();
    void (*switch_ttbr1)(uint64_t) =
        (void (*)(uint64_t))((uintptr_t)aarch64_switch_ttbr1 - (uintptr_t)KERNEL_HIGHER_HALF_BASE);
    switch_ttbr1(hi_l0);
    aarch64_platform_console_uart_moved(console);
    g_physmap_live = 1;
    g_kernel_hi_l0 = hi_l0;
    g_kernel_root = root;
    pfa_tables_to_physmap();
    physmap_pass_t high_pass = {low_pass.l1, KERNEL_BOOTSTRAP_WINDOW_BYTES, UINT64_MAX, 0, 0};
    if (pfa_for_each_physmap_range(boot_info, physmap_map_range, &high_pass) != 0) {
        klog_write("[paging] physmap build failed\n");
        kpanic("physmap_extend_failed", high_pass.fail_base, high_pass.fail_phys);
    }
    klog_printf("[paging] ttbr0=%016llx ttbr1=%016llx\n[paging] higher-half=%016llx\n"
                "[paging] physmap=%016llx\n",
                (unsigned long long)root,
                (unsigned long long)hi_l0,
                (unsigned long long)KERNEL_HIGHER_HALF_BASE,
                (unsigned long long)KERNEL_PHYSMAP_BASE);
    return 0;
}

uint64_t paging_get_higher_half_base(void) {
    return KERNEL_HIGHER_HALF_BASE;
}

uint64_t paging_get_root_table(void) {
    return g_kernel_root;
}

/* This CPU's root: its TTBR0 value, ASID included. */
uint64_t paging_get_current_root_table(void) {
    uint64_t ttbr0;
    __asm__ volatile("mrs %0, ttbr0_el1" : "=r"(ttbr0));
    return ttbr0 & (DESC_OA_MASK | ((uint64_t)(ASID_COUNT - 1u) << ROOT_ASID_SHIFT));
}

/* Load root_table (frame and ASID) into TTBR0. The other roots' entries stay
 * cached under their own ASIDs; only a root on ASID_OVERFLOW drops that ASID's
 * entries, which another such root may have left. The kernel runs from TTBR1,
 * which a root switch does not touch, so no code or stack straddles the
 * switch. */
int paging_switch_root(uint64_t root_table) {
    if (!root_table) {
        return -1;
    }
    __asm__ volatile("msr ttbr0_el1, %0\n"
                     "isb" ::"r"(root_table)
                     : "memory");
    if (root_asid(root_table) == ASID_OVERFLOW) {
        tlb_invalidate_asid(ASID_OVERFLOW);
    }
    return 0;
}

static int verify_user_root(uint64_t root_table, int log_failures) {
    if (!root_table || !g_kernel_root) {
        return -1;
    }
    volatile uint64_t* root = table_ptr(root_table);
    for (uint32_t i = 0; i < ENTRIES_PER_TABLE; ++i) {
        if (i == LOW_L0_INDEX || i == USER_L0_INDEX) {
            continue;
        }
        if (root[i] & DESC_VALID) {
            if (log_failures) {
                klog_printf("[paging] verify fail: unexpected l0[%u]=%016llx\n",
                            (unsigned int)i,
                            (unsigned long long)root[i]);
            }
            return -1;
        }
    }
    /* The low slot, when present, carries no identity entries in a user root
     * (x86_64's IDENTITY_PD_COUNT baseline of 0). */
    if (root[LOW_L0_INDEX] & DESC_VALID) {
        volatile uint64_t* low = table_ptr(entry_phys(root[LOW_L0_INDEX]));
        for (uint32_t i = 0; i < ENTRIES_PER_TABLE; ++i) {
            if (low[i] & DESC_VALID) {
                if (log_failures) {
                    klog_printf("[paging] verify fail: low l1[%u]=%016llx\n",
                                (unsigned int)i,
                                (unsigned long long)low[i]);
                }
                return -1;
            }
        }
    }
    return 0;
}

/* A fresh TTBR0 table with the low and user slots empty. The kernel half needs
 * no copy: TTBR1 is shared. */
static int paging_create_address_space_locked(uint64_t* out_root_table) {
    if (!out_root_table || !g_kernel_root) {
        return -1;
    }
    uint64_t root = 0;
    if (alloc_table(&root) != 0) {
        return -1;
    }
    if (verify_user_root(root, 1) != 0) {
        pfa_free_pages(root, 1);
        return -1;
    }
    /* The root reaches a walker through a TTBR0 write, possibly on another CPU,
     * not through a descriptor: its zeroing has to be complete first. An ASID
     * handed out again was dropped from every TLB when its last root was
     * destroyed. */
    table_store_barrier();
    *out_root_table = root | ((uint64_t)asid_alloc() << ROOT_ASID_SHIFT);
    return 0;
}

int paging_create_address_space(uint64_t* out_root_table) {
    ksync_spinlock_lock(&g_paging_lock);
    int rc = paging_create_address_space_locked(out_root_table);
    ksync_spinlock_unlock(&g_paging_lock);
    return rc;
}

/* Free the table frames below `entry` down to `levels` further levels; leaf
 * frames (pages and blocks) are left to their owners. */
static void free_subtree(uint64_t entry, uint32_t levels) {
    if (!entry_is_table(entry)) {
        return;
    }
    uint64_t table = entry_phys(entry);
    if (levels > 1u) {
        volatile uint64_t* t = table_ptr(table);
        for (uint32_t i = 0; i < ENTRIES_PER_TABLE; ++i) {
            free_subtree(t[i], levels - 1u);
        }
    }
    pfa_free_pages(table, 1);
}

/* Free the user slot's level-1/2/3 tables, a private low slot's level-1/2/3
 * tables (paging_clone_low_slot_in_root gives the root its own at every level),
 * and the root, and release its ASID. Leaf frames belong to the region and
 * shared-memory owners, and in the low slot to the kernel's identity map. No
 * CPU runs on the root any more; its entries, and any walk cached through its
 * tables, are dropped on every CPU by invalidating its ASID before the tables
 * and the ASID are reused. A root on ASID_OVERFLOW drops the other overflow
 * roots' entries too, which a switch into one of them drops anyway. */
void paging_destroy_address_space(uint64_t root_table) {
    if (!root_table || root_table == g_kernel_root) {
        return;
    }
    tlb_invalidate_asid(root_asid(root_table));
    ksync_spinlock_lock(&g_paging_lock);
    if (root_asid(root_table) != ASID_OVERFLOW) {
        g_asid_used[root_asid(root_table)] = 0u;
    }
    ksync_spinlock_unlock(&g_paging_lock);
    volatile uint64_t* root = table_ptr(root_table);
    free_subtree(root[USER_L0_INDEX], 3u);
    uint64_t kernel_low = entry_phys(table_ptr(g_kernel_root)[LOW_L0_INDEX]);
    if ((root[LOW_L0_INDEX] & DESC_VALID) && entry_phys(root[LOW_L0_INDEX]) != kernel_low) {
        free_subtree(root[LOW_L0_INDEX], 3u);
    }
    pfa_free_pages(paging_root_frame(root_table), 1);
}

/* Deep-copy `src` (a level-`level` table) into a fresh table; leaves are
 * copied by value. Returns the new table's frame, or 0 on exhaustion, having
 * freed every table this call and its recursion allocated. */
static uint64_t clone_table(uint64_t src, uint32_t level) {
    uint64_t dst = 0;
    if (alloc_table(&dst) != 0) {
        return 0;
    }
    volatile uint64_t* s = table_ptr(src);
    volatile uint64_t* d = table_ptr(dst);
    for (uint32_t i = 0; i < ENTRIES_PER_TABLE; ++i) {
        uint64_t e = s[i];
        if (level < 3u && entry_is_table(e)) {
            uint64_t child = clone_table(entry_phys(e), level + 1u);
            if (!child) {
                /* The entries copied so far hold this copy's own tables. */
                free_subtree(dst | DESC_VALID | DESC_TABLE, 4u - level);
                return 0;
            }
            d[i] = child | (e & ~DESC_OA_MASK);
        } else {
            d[i] = e;
        }
    }
    return dst;
}

int paging_clone_low_slot_in_root(uint64_t root_table) {
    if (!root_table || !g_kernel_root) {
        return -1;
    }
    uint64_t src = table_ptr(g_kernel_root)[LOW_L0_INDEX];
    if (!entry_is_table(src)) {
        return -1;
    }
    uint64_t copy = clone_table(entry_phys(src), 1u);
    if (!copy) {
        return -1;
    }
    table_publish(&table_ptr(root_table)[LOW_L0_INDEX], copy | DESC_VALID | DESC_TABLE);
    table_store_barrier();
    return 0;
}

int paging_strip_low_slot_in_root(uint64_t root_table) {
    if (!root_table || root_table == g_kernel_root) {
        return -1;
    }
    volatile uint64_t* root = table_ptr(root_table);
    uint64_t low = root[LOW_L0_INDEX];
    if (!(low & DESC_VALID)) {
        return verify_user_root(root_table, 0);
    }
    root[LOW_L0_INDEX] = 0;
    /* Whether or not a CPU runs on the root now, its entries for the low slot
     * may still be cached under its ASID, and walks through the tables about
     * to be freed with them; invalidating the ASID drops both. */
    tlb_invalidate_asid(root_asid(root_table));
    uint64_t kernel_low = entry_phys(table_ptr(g_kernel_root)[LOW_L0_INDEX]);
    if (entry_phys(low) != kernel_low) {
        free_subtree(low, 3u);
    }
    return verify_user_root(root_table, 0);
}

static int paging_map_4k_in_root_locked(uint64_t root_table, uint64_t virt, uint64_t phys,
                                        uint64_t flags) {
    if (!root_table) {
        return -1;
    }
    uint64_t l0 = walk_l0(root_table, virt);
    if (!l0) {
        return -1;
    }
    uint8_t user_slot = (uint8_t)(virt_is_lower(virt) && l0_index(virt) == USER_L0_INDEX);
    if (user_slot != ((flags & MEM_REGION_FLAG_USER) != 0)) {
        return -1;
    }
    if ((flags & MEM_REGION_FLAG_USER) && (flags & MEM_REGION_FLAG_WRITE) &&
        (flags & MEM_REGION_FLAG_EXEC)) {
        return -1;
    }

    volatile uint64_t* t0 = table_ptr(l0);
    uint64_t l1 = 0;
    if (ensure_table(&t0[l0_index(virt)], 0, 0, &l1) != 0) {
        return -1;
    }
    volatile uint64_t* t1 = table_ptr(l1);
    volatile uint64_t* e1 = &t1[l1_index(virt)];
    if (entry_is_block(*e1) && block_satisfies(*e1, LEVEL1_BLOCK, virt, phys, flags)) {
        return 0;
    }
    uint64_t l2 = 0;
    if (ensure_table(e1, virt & ~(LEVEL1_BLOCK - 1u), LEVEL1_BLOCK, &l2) != 0) {
        return -1;
    }
    volatile uint64_t* t2 = table_ptr(l2);
    volatile uint64_t* e2 = &t2[l2_index(virt)];
    if (entry_is_block(*e2) && block_satisfies(*e2, LEVEL2_BLOCK, virt, phys, flags)) {
        return 0;
    }
    uint64_t l3 = 0;
    if (ensure_table(e2, virt & ~(LEVEL2_BLOCK - 1u), LEVEL2_BLOCK, &l3) != 0) {
        return -1;
    }
    volatile uint64_t* pte = &table_ptr(l3)[l3_index(virt)];
    uint64_t attrs = virt_is_lower(virt) ? ttbr0_leaf_attrs(flags) : leaf_attrs(flags);
    uint64_t desc = (phys & DESC_OA_MASK) | attrs | DESC_PAGE;
    if (*pte & DESC_VALID) {
        /* Remap of a live page: break before make (ARM ARM D8.16.1). Another
         * CPU that touches the page between the two takes a translation fault;
         * g_bbm_seq is odd for exactly that span, so the fault handler can wait
         * it out and retry (paging_fault_retry_after_remap). */
        __atomic_fetch_add(&g_bbm_seq, 1u, __ATOMIC_ACQ_REL);
        *pte = 0;
        tlb_invalidate_page(virt);
        *pte = desc;
        table_store_barrier();
        __atomic_fetch_add(&g_bbm_seq, 1u, __ATOMIC_RELEASE);
        return 0;
    }
    /* The frame's contents are ordered before the descriptor that makes it
     * reachable, as a table's are (table_publish): a caller that zeroes a
     * frame and maps it relies on no CPU reading the frame's previous
     * contents through the new translation (mm_anon_page_map_locked). */
    table_publish(pte, desc);
    table_store_barrier();
    return 0;
}

/* A remap that has not finished after this many polls is not a remap: the
 * writer holds g_paging_lock with interrupts off for a few stores. */
#define BBM_WAIT_POLLS (1u << 24)

/* The window's tables hang off the TTBR1 level-0 table every address space
 * shares, so no root can lack one. */
int paging_sync_linmem_window(uint64_t virt) {
    (void)virt;
    return 0;
}

int paging_fault_retry_after_remap(uint64_t virt) {
    for (uint32_t polls = 0; (__atomic_load_n(&g_bbm_seq, __ATOMIC_ACQUIRE) & 1u) != 0u; ++polls) {
        if (polls >= BBM_WAIT_POLLS) {
            return 0;
        }
    }
    return paging_virt_to_phys(virt) != 0u;
}

int paging_map_4k_in_root(uint64_t root_table, uint64_t virt, uint64_t phys, uint64_t flags) {
    ksync_spinlock_lock(&g_paging_lock);
    int rc = paging_map_4k_in_root_locked(root_table, virt, phys, flags);
    ksync_spinlock_unlock(&g_paging_lock);
    return rc;
}

static int paging_unmap_4k_in_root_locked(uint64_t root_table, uint64_t virt) {
    if (!root_table) {
        return -1;
    }
    uint64_t l0 = walk_l0(root_table, virt);
    if (!l0) {
        return -1;
    }
    volatile uint64_t* e0 = &table_ptr(l0)[l0_index(virt)];
    if (!entry_is_table(*e0)) {
        return -1;
    }
    volatile uint64_t* e1 = &table_ptr(entry_phys(*e0))[l1_index(virt)];
    if (entry_is_block(*e1) && split_block(e1, virt & ~(LEVEL1_BLOCK - 1u), LEVEL1_BLOCK) != 0) {
        return -1;
    }
    if (!entry_is_table(*e1)) {
        return -1;
    }
    volatile uint64_t* e2 = &table_ptr(entry_phys(*e1))[l2_index(virt)];
    if (entry_is_block(*e2) && split_block(e2, virt & ~(LEVEL2_BLOCK - 1u), LEVEL2_BLOCK) != 0) {
        return -1;
    }
    if (!entry_is_table(*e2)) {
        return -1;
    }
    volatile uint64_t* pte = &table_ptr(entry_phys(*e2))[l3_index(virt)];
    if (!(*pte & DESC_VALID)) {
        return -1;
    }
    *pte = 0;
    tlb_invalidate_page(virt);
    return 0;
}

int paging_unmap_4k_in_root(uint64_t root_table, uint64_t virt) {
    ksync_spinlock_lock(&g_paging_lock);
    int rc = paging_unmap_4k_in_root_locked(root_table, virt);
    ksync_spinlock_unlock(&g_paging_lock);
    return rc;
}

/* Each page's unmap already broadcasts its invalidation (TLBI VAAE1IS). */
int paging_unmap_pages_in_root(uint64_t root_table, const uint64_t* virts, uint32_t count) {
    uint32_t unmapped = 0;
    if (!root_table || !virts) {
        return -1;
    }
    ksync_spinlock_lock(&g_paging_lock);
    for (uint32_t i = 0; i < count; ++i) {
        if (paging_unmap_4k_in_root_locked(root_table, virts[i] & ~0xFFFULL) == 0) {
            unmapped++;
        }
    }
    ksync_spinlock_unlock(&g_paging_lock);
    return (int)unmapped;
}

/* The walk itself is paging_aarch64_collect_4k (paging_leaf.h), run through
 * paging_collect_4k_run (paging.h); it reads the tables
 * under g_paging_lock, so no table of the range is being installed or split
 * while it runs, and frees nothing. */
uint32_t paging_collect_4k_in_root(uint64_t root_table, uint64_t* cursor, uint64_t end,
                                   uint64_t* virts, uint64_t* frames, uint32_t max) {
    if (!cursor) {
        return 0;
    }
    if (!root_table || !virts || !frames) {
        *cursor = end;
        return 0;
    }
    ksync_spinlock_lock(&g_paging_lock);
    uint32_t n = paging_collect_4k_run(paging_aarch64_collect_4k,
                                       table_ptr,
                                       paging_root_frame(root_table),
                                       cursor,
                                       end,
                                       virts,
                                       frames,
                                       max);
    ksync_spinlock_unlock(&g_paging_lock);
    return n;
}

/* Each page's unmap already broadcasts its invalidation (TLBI VAAE1IS). */
int paging_unmap_range_in_root(uint64_t root_table, uint64_t virt, uint64_t len) {
    uint32_t unmapped = 0;
    if (!root_table) {
        return -1;
    }
    uint64_t start = virt & ~0xFFFULL;
    ksync_spinlock_lock(&g_paging_lock);
    for (uint64_t page = start; page < virt + len; page += PAGE_SIZE_4K) {
        if (paging_unmap_4k_in_root_locked(root_table, page) == 0) {
            unmapped++;
        }
    }
    ksync_spinlock_unlock(&g_paging_lock);
    return (int)unmapped;
}

int paging_map_4k(uint64_t virt, uint64_t phys, uint64_t flags) {
    return paging_map_4k_in_root(paging_get_current_root_table(), virt, phys, flags);
}

int paging_unmap_4k(uint64_t virt) {
    return paging_unmap_4k_in_root(paging_get_current_root_table(), virt);
}

/* The access a block or page descriptor grants (paging_virt_to_phys_access). */
static uint32_t leaf_access(uint64_t leaf) {
    return MEM_REGION_FLAG_READ | ((leaf & DESC_AP_RDONLY) ? 0u : MEM_REGION_FLAG_WRITE);
}

/* paging_virt_to_phys_in_root; a non-null out_access receives the leaf's access
 * (0 when unmapped).
 * TODO(#1069): the walk takes no lock and does not wait out a remap, so a leaf
 * in the invalid half of a break-before-make on another CPU reads as unmapped
 * and callers that take 0 as "never committed" fail or commit a second frame. */
static uint64_t virt_lookup(uint64_t root_table, uint64_t virt, uint32_t* out_access) {
    uint32_t access = 0;
    uint64_t phys = 0;
    if (root_table == 0) {
        root_table = paging_get_current_root_table();
    }
    uint64_t l0 = walk_l0(root_table, virt);
    uint64_t e = l0 ? table_ptr(l0)[l0_index(virt)] : 0;
    if (entry_is_table(e)) {
        e = table_ptr(entry_phys(e))[l1_index(virt)];
        if (entry_is_block(e)) {
            phys = (e & 0x0000FFFFC0000000ULL) | (virt & (LEVEL1_BLOCK - 1u));
            access = leaf_access(e);
        } else if (entry_is_table(e)) {
            e = table_ptr(entry_phys(e))[l2_index(virt)];
            if (entry_is_block(e)) {
                phys = (e & 0x0000FFFFFFE00000ULL) | (virt & (LEVEL2_BLOCK - 1u));
                access = leaf_access(e);
            } else if (entry_is_table(e)) {
                e = table_ptr(entry_phys(e))[l3_index(virt)];
                if (e & DESC_VALID) {
                    phys = entry_phys(e) | (virt & 0xFFFULL);
                    access = leaf_access(e);
                }
            }
        }
    }
    if (out_access) {
        *out_access = access;
    }
    return phys;
}

uint64_t paging_virt_to_phys_in_root(uint64_t root_table, uint64_t virt) {
    return virt_lookup(root_table, virt, 0);
}

uint64_t paging_virt_to_phys(uint64_t virt) {
    return virt_lookup(0, virt, 0);
}

uint64_t paging_virt_to_phys_access(uint64_t virt, uint32_t* out_access) {
    return virt_lookup(0, virt, out_access);
}

paging_pin_result_t paging_pin_user_page_in_root(uint64_t root_table, uint64_t virt,
                                                 uint32_t needed_flags, uint64_t* out_frame) {
    if (!root_table || !out_frame || !virt_is_lower(virt) || l0_index(virt) != USER_L0_INDEX) {
        return PAGING_PIN_DENIED;
    }
    paging_pin_result_t result = PAGING_PIN_UNMAPPED;
    ksync_spinlock_lock(&g_paging_lock);
    /* The user slot holds 4 KiB pages only (paging_map_4k_in_root), so a block
     * on the way down is not a user mapping; under the lock no leaf is in the
     * invalid half of a break-before-make remap. */
    uint64_t entry = table_ptr(root_table)[l0_index(virt)];
    uint64_t leaf = 0;
    if (entry_is_table(entry)) {
        entry = table_ptr(entry_phys(entry))[l1_index(virt)];
        if (entry_is_table(entry)) {
            entry = table_ptr(entry_phys(entry))[l2_index(virt)];
            if (entry_is_table(entry)) {
                leaf = table_ptr(entry_phys(entry))[l3_index(virt)];
            }
        }
    }
    uint64_t frame = 0;
    result = paging_aarch64_user_leaf_access(leaf, needed_flags, &frame);
    if (result == PAGING_PIN_OK) {
        /* One allocator critical section decides and counts; a frame it will
         * not count (device memory, firmware RAM, a full count) is refused. */
        if (pfa_try_pin_page(frame)) {
            *out_frame = frame;
        } else {
            result = PAGING_PIN_NOT_RAM;
        }
    }
    ksync_spinlock_unlock(&g_paging_lock);
    return result;
}

int paging_verify_user_root(uint64_t root_table, int log_failures) {
    return verify_user_root(root_table, log_failures ? 1 : 0);
}

int paging_verify_user_root_no_low_slot(uint64_t root_table, int log_failures) {
    if (verify_user_root(root_table, log_failures ? 1 : 0) != 0) {
        return -1;
    }
    volatile uint64_t* root = table_ptr(root_table);
    if (root[LOW_L0_INDEX] & DESC_VALID) {
        if (log_failures) {
            klog_printf("[paging] verify fail: low slot still present l0[0]=%016llx\n",
                        (unsigned long long)root[LOW_L0_INDEX]);
        }
        return -1;
    }
    return 0;
}

/* Diagnostic: the root's low and user slots, and every present level-1 entry
 * of the shared kernel half. */
void paging_dump_user_root_kernel_mappings(uint64_t root_table) {
    if (!root_table || !g_kernel_hi_l0) {
        return;
    }
    volatile uint64_t* root = table_ptr(root_table);
    uint64_t hi = table_ptr(g_kernel_hi_l0)[KERNEL_L0_INDEX];
    klog_printf("[paging] dump root=%016llx l0[0]=%016llx l0[1]=%016llx ttbr1 l0[511]=%016llx\n",
                (unsigned long long)root_table,
                (unsigned long long)root[LOW_L0_INDEX],
                (unsigned long long)root[USER_L0_INDEX],
                (unsigned long long)hi);
    if (!entry_is_table(hi)) {
        return;
    }
    volatile uint64_t* l1 = table_ptr(entry_phys(hi));
    for (uint32_t i = 0; i < ENTRIES_PER_TABLE; ++i) {
        if (l1[i] & DESC_VALID) {
            klog_printf(
                "[paging] dump: hi l1[%u]=%016llx\n", (unsigned int)i, (unsigned long long)l1[i]);
        }
    }
}
