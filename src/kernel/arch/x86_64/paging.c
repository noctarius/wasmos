/* paging.c - 4-level x86_64 page table management.
 * Provides map/unmap/walk operations for PML4/PDPT/PD/PT page tables, and
 * builds the kernel root with the physmap (physmap.h). Page tables themselves
 * are read and written through the physmap (table_ptr), and their frames come
 * from physmem.c. */
#include "paging.h"
#include "klog.h"
#include "physmap.h"
#include "physmem.h"
#include "sync/spinlock.h"
#include "memory.h"
#include "cpu_local.h"
#include "tlb_shootdown.h"
#include "arch/x86_64/paging_leaf.h"
#if WASMOS_SMP
#include "arch/x86_64/lapic.h"
#endif
#include <stdint.h>

/* Serialises every change to the page tables. The kernel half of every root
 * shares its intermediate tables, so two CPUs mapping into the same absent
 * range would each allocate a table and install it in the same entry, and the
 * second install discards the first CPU's mapping (and leaks its frame). Leaf
 * lock apart from the physical frame allocator, which never calls back into
 * paging. Lookups (paging_virt_to_phys*) read without it: tables are only ever
 * installed under it, never freed while shared. */
static ksync_spinlock_t g_paging_lock;

#define PAGE_SIZE_4K 0x1000ULL
#define PAGE_SIZE_2M 0x200000ULL
#define ENTRIES_PER_TABLE 512

/* Number of low identity-mapped PDs (1 GiB each) an address space gets.  0 means
 * user roots carry no low identity mapping at all; paging_init still builds one
 * for the kernel root so the first CR3 load can reach the higher-half alias. */
#define IDENTITY_PD_COUNT 0u
/* Upper bound used to size paging_init's scratch array of PD frames. */
#define IDENTITY_PD_COUNT_MAX 4u
/* The PDPT slot of PML4[511] that holds the kernel image (vm_layout.h). */
#define HIGHER_HALF_PDPT_INDEX 510
#define USER_PML4_INDEX 1

static uint64_t g_pml4_phys;
uint64_t g_current_pml4_phys;

/* The kernel image's section bounds (linker.ld), as higher-half VAs. */
extern uint8_t __kernel_start[];
extern uint8_t __kernel_rodata_start[];
extern uint8_t __kernel_data_start[];
extern uint8_t __kernel_end[];

/* Whether the image page directory's entry `pde` covers any of the kernel
 * image: those entries, and no others, are present (paging_init). */
static uint8_t is_image_pde(uint32_t pde) {
    uint64_t first = ((uint64_t)(uintptr_t)__kernel_start - KERNEL_HIGHER_HALF_BASE) >> 21;
    uint64_t last = ((uint64_t)(uintptr_t)__kernel_end - 1u - KERNEL_HIGHER_HALF_BASE) >> 21;
    return (uint8_t)(pde >= first && pde <= last);
}

static uint64_t entry_phys(uint64_t entry);
static volatile uint64_t* table_ptr(uint64_t phys_addr);

/* Whether PML4 index `pml4_idx` is one of the linear-memory window's
 * (vm_layout.h), whose tables the kernel root owns and user roots copy. */
static uint8_t is_linmem_top_index(uint64_t pml4_idx) {
    return (uint8_t)(pml4_idx >= WARP_LINMEM_TOP_INDEX &&
                     pml4_idx < WARP_LINMEM_TOP_INDEX + WARP_LINMEM_TOP_COUNT);
}

static uint8_t is_user_slot_virt(uint64_t virt) {
    return (uint8_t)(((virt >> 39) & 0x1FFULL) == USER_PML4_INDEX);
}

static int paging_verify_user_root_impl(uint64_t root_table, int log_failures) {
    if (!root_table || !g_pml4_phys) {
        return -1;
    }

    volatile uint64_t* root = table_ptr(root_table);
    volatile uint64_t* kernel = table_ptr(g_pml4_phys);

    if (root[511] != kernel[511]) {
        if (log_failures) {
            klog_write("[paging] verify fail: higher-half slot mismatch\n");
        }
        return -1;
    }
    if (!(root[KERNEL_PHYSMAP_TOP_INDEX] & PT_FLAG_PRESENT) ||
        root[KERNEL_PHYSMAP_TOP_INDEX] != kernel[KERNEL_PHYSMAP_TOP_INDEX]) {
        if (log_failures) {
            klog_write("[paging] verify fail: physmap slot mismatch\n");
        }
        return -1;
    }

    for (uint32_t i = 0; i < ENTRIES_PER_TABLE; ++i) {
        if (i == 0 || i == 511 || i == KERNEL_PHYSMAP_TOP_INDEX || i == USER_PML4_INDEX) {
            continue;
        }
        /* A linear-memory window entry is absent until a walk or fault copies
         * the kernel root's, and is never anything else. */
        if (is_linmem_top_index(i) && (!(root[i] & PT_FLAG_PRESENT) || root[i] == kernel[i])) {
            continue;
        }
        if (root[i] & PT_FLAG_PRESENT) {
            if (log_failures) {
                klog_printf("[paging] verify fail: unexpected pml4[%u]=%016llx\n",
                            (unsigned int)i,
                            (unsigned long long)root[i]);
            }
            return -1;
        }
    }

    uint64_t pdpt_high_phys = entry_phys(root[511]);
    volatile uint64_t* pdpt_high = table_ptr(pdpt_high_phys);
    for (uint32_t i = 0; i < ENTRIES_PER_TABLE; ++i) {
        uint8_t is_kernel_slot = (uint8_t)(i == HIGHER_HALF_PDPT_INDEX);
        uint8_t is_mmio_slot = (i == KERNEL_MMIO_PDPT_INDEX);
        uint8_t allowed = is_kernel_slot || is_mmio_slot;
        uint8_t present = (uint8_t)((pdpt_high[i] & PT_FLAG_PRESENT) != 0);
        if (present != allowed) {
            if (log_failures) {
                klog_printf("[paging] verify fail: pdpt_high[%u]=%016llx allowed=%u\n",
                            (unsigned int)i,
                            (unsigned long long)pdpt_high[i],
                            (unsigned int)allowed);
            }
            return -1;
        }
        if (!allowed || !present || is_mmio_slot) {
            continue;
        }
        uint64_t pd_phys = entry_phys(pdpt_high[i]);
        volatile uint64_t* pd = table_ptr(pd_phys);
        for (uint32_t pde = 0; pde < ENTRIES_PER_TABLE; ++pde) {
            uint8_t pde_allowed = is_image_pde(pde);
            uint8_t pde_present = (uint8_t)((pd[pde] & PT_FLAG_PRESENT) != 0);
            if (pde_present != pde_allowed) {
                if (log_failures) {
                    klog_printf("[paging] verify fail: pd_high[%u][%u]=%016llx allowed=%u\n",
                                (unsigned int)i,
                                (unsigned int)pde,
                                (unsigned long long)pd[pde],
                                (unsigned int)pde_allowed);
                }
                return -1;
            }
        }
    }

    if (root[0] & PT_FLAG_PRESENT) {
        uint64_t pdpt_low_phys = entry_phys(root[0]);
        volatile uint64_t* pdpt_low = table_ptr(pdpt_low_phys);
        for (uint32_t i = 0; i < ENTRIES_PER_TABLE; ++i) {
            uint8_t allowed = (uint8_t)(i < IDENTITY_PD_COUNT);
            uint8_t present = (uint8_t)((pdpt_low[i] & PT_FLAG_PRESENT) != 0);
            if (present != allowed) {
                if (log_failures) {
                    klog_printf("[paging] verify fail: pdpt_low[%u]=%016llx allowed=%u\n",
                                (unsigned int)i,
                                (unsigned long long)pdpt_low[i],
                                (unsigned int)allowed);
                }
                return -1;
            }
        }
    }

    return 0;
}

static void zero_page(uint64_t phys_addr) {
    volatile uint64_t* table = table_ptr(phys_addr);
    for (uint32_t i = 0; i < ENTRIES_PER_TABLE; ++i) {
        table[i] = 0;
    }
}

/* A zeroed table frame. Before paging_init loads the kernel root, table_ptr
 * reaches a frame through entry.S's identity map, so the frame comes from below
 * KERNEL_BOOT_IDENTITY_BYTES; afterwards through the physmap, which reaches
 * every frame. */
static int alloc_table(uint64_t* out_phys) {
    if (!out_phys) {
        return -1;
    }

    uint64_t phys = g_current_pml4_phys == 0 ? pfa_alloc_pages_below(1, KERNEL_BOOT_IDENTITY_BYTES)
                                             : pfa_alloc_pages(1);
    if (!phys) {
        return -1;
    }

    zero_page(phys);
    *out_phys = phys;
    return 0;
}

#define WRITE_CR3(value) __asm__ volatile("mov %0, %%cr3" : : "r"(value) : "memory")

static void invlpg(uint64_t virt) {
    __asm__ volatile("invlpg (%0)" : : "r"(virt) : "memory");
}

/* invlpg is a per-CPU instruction: this flushes the entry on the executing CPU
 * only.  paging_invalidate_range_all reaches the other CPUs. */
void paging_invalidate(uint64_t virt) {
    invlpg(virt);
}

/* Ranges longer than this drop the whole TLB instead of going page by page. */
#define TLB_LOCAL_PAGE_LIMIT 64u
#define X86_CR4_PGE (1ULL << 7)

/* Drop every translation on this CPU, global ones included. A CR3 reload
 * keeps global entries; clearing CR4.PGE flushes them too (SDM Vol. 3A
 * 4.10.4.1), and restoring it re-enables global pages. */
static void tlb_flush_all_local(void) {
    uint64_t cr4;
    __asm__ volatile("mov %%cr4, %0" : "=r"(cr4));
    if (cr4 & X86_CR4_PGE) {
        __asm__ volatile("mov %0, %%cr4" : : "r"(cr4 & ~X86_CR4_PGE) : "memory");
        __asm__ volatile("mov %0, %%cr4" : : "r"(cr4) : "memory");
        return;
    }
    uint64_t cr3;
    __asm__ volatile("mov %%cr3, %0" : "=r"(cr3));
    WRITE_CR3(cr3);
}

void arch_tlb_invalidate_local(uint64_t va, uint64_t len) {
    uint64_t start = va & ~0xFFFULL;
    uint64_t end = va + len;
    if (end < va || (end - start) / 0x1000ULL > TLB_LOCAL_PAGE_LIMIT) {
        tlb_flush_all_local();
        return;
    }
    for (uint64_t page = start; page < end; page += 0x1000ULL) {
        invlpg(page);
    }
}

/* The shootdown signal is the NMI: a target spinning with interrupts masked
 * still takes it (tlb_shootdown.h). x86_nmi_handler services the request. */
void arch_tlb_shootdown_signal(uint32_t cpu) {
#if WASMOS_SMP
    if (cpu < WASMOS_MAX_CPUS) {
        lapic_send_nmi(g_cpus[cpu].arch.apic_id);
    }
#else
    (void)cpu;
#endif
}

uint32_t arch_tlb_shootdown_self(void) {
    return cpu_local()->cpu_id;
}

uint64_t paging_root_frame(uint64_t root_table) {
    return root_table;
}

void paging_invalidate_range_all(uint64_t virt, uint64_t len) {
#if WASMOS_SMP
    tlb_shootdown_range(virt, len);
#else
    arch_tlb_invalidate_local(virt, len);
#endif
}

/* x86_64 instruction fetch snoops data writes, so freshly written code needs no
 * cache maintenance. The out-of-line call keeps the compiler from sinking the
 * caller's code stores past it. */
void paging_sync_instruction_cache(const void* addr, uint64_t len) {
    (void)addr;
    (void)len;
}

static uint64_t entry_phys(uint64_t entry) {
    return entry & PT_ADDR_MASK;
}

/* Address a page table by its physical frame.  Before the first CR3 load
 * entry.S's identity map of [0, KERNEL_BOOT_IDENTITY_BYTES) is active, so the
 * physical address is used directly; afterwards every table is reached through
 * the physmap, which is present in every root. */
static volatile uint64_t* table_ptr(uint64_t phys_addr) {
    if (g_current_pml4_phys == 0) {
        return ptr_cast(uint64_t, phys_addr);
    }
    return (volatile uint64_t*)phys_to_virt(phys_addr);
}

static int ensure_table(uint64_t* entry, uint64_t* out_phys, uint64_t table_flags) {
    if (*entry & PT_FLAG_PRESENT) {
        if ((*entry & table_flags) != table_flags) {
            *entry |= table_flags;
        }
        *out_phys = entry_phys(*entry);
        return 0;
    }
    uint64_t phys = 0;
    if (alloc_table(&phys) != 0) {
        return -1;
    }
    *entry = phys | PT_FLAG_PRESENT | PT_FLAG_WRITE | table_flags;
    *out_phys = phys;
    return 0;
}

/* Brings `root`'s entry for linear-memory window index `pml4_idx` in line with
 * the kernel root's, which owns the window's page-directory-pointer tables
 * (vm_layout.h). With `create`, the kernel root's table is made first when it
 * has none; that needs g_paging_lock. Without it the copy is lock-free: a
 * window entry of the kernel root is written once, under the lock, and never
 * changes or goes, so every CPU copying it stores the same value. The entry is
 * made with Accessed already set (Intel SDM Vol. 3A §4.8): the processor sets
 * that bit only in the copy it walks, which would otherwise leave copies that
 * differ and fail paging_verify_user_root's identity check.
 *
 * Returns 0 when root[pml4_idx] is present afterwards, -1 when the kernel root
 * has no table there (and `create` is clear) or one could not be allocated. */
static int sync_linmem_top(volatile uint64_t* root, uint64_t pml4_idx, int create) {
    volatile uint64_t* kernel = table_ptr(g_pml4_phys);
    uint64_t entry = __atomic_load_n(&kernel[pml4_idx], __ATOMIC_ACQUIRE);
    if (!(entry & PT_FLAG_PRESENT)) {
        uint64_t pdpt_phys = 0;
        if (!create || alloc_table(&pdpt_phys) != 0) {
            return -1;
        }
        /* Release: a lock-free reader that sees the entry sees the zeroed table. */
        entry = pdpt_phys | PT_FLAG_PRESENT | PT_FLAG_WRITE | PT_FLAG_ACCESSED;
        __atomic_store_n(&kernel[pml4_idx], entry, __ATOMIC_RELEASE);
    }
    if (root != kernel) {
        __atomic_store_n(&root[pml4_idx], entry, __ATOMIC_RELEASE);
    }
    return 0;
}

int paging_sync_linmem_window(uint64_t virt) {
    uint64_t pml4_idx = (virt >> 39) & 0x1FF;
    if (!g_pml4_phys || !is_linmem_top_index(pml4_idx) || (virt >> 48) != 0xFFFFu) {
        return 0;
    }
    uint64_t root_table = paging_get_current_root_table();
    if (!root_table) {
        return 0;
    }
    volatile uint64_t* root = table_ptr(root_table);
    if (root[pml4_idx] & PT_FLAG_PRESENT) {
        return 0;
    }
    return sync_linmem_top(root, pml4_idx, 0) == 0 ? 1 : 0;
}

/* Ensure that a Page Directory entry points to a valid 4 KiB Page Table.
 *
 * Three cases:
 *   1. Entry is absent (not present): allocate a new PT and install it.
 *   2. Entry already points to a PT (no PT_FLAG_LARGE_PAGE): already fine;
 *      merge any missing table_flags into the existing entry and return.
 *   3. Entry covers a 2 MiB large page (PT_FLAG_LARGE_PAGE set): the large
 *      page must be "exploded" into 512 × 4 KiB PT entries so that a single
 *      4 KiB page within the 2 MiB region can be remapped independently.
 *      The decomposition preserves W and NX bits from the original large-page
 *      entry so the new 4 KiB pages have the same access permissions. */
static int ensure_pt_for_pd(uint64_t* pd_entry, uint64_t table_flags) {
    if (*pd_entry & PT_FLAG_PRESENT) {
        if ((*pd_entry & PT_FLAG_LARGE_PAGE) == 0) {
            /* Case 2: PT already present; propagate any new flags. */
            if ((*pd_entry & table_flags) != table_flags) {
                *pd_entry |= table_flags;
            }
            return 0;
        }
        /* Case 3: explode 2 MiB large page into 512 × 4 KiB entries.
         * base = physical address of the start of the 2 MiB region. */
        uint64_t base = *pd_entry & PT_ADDR_MASK_2M;
        uint64_t pt_phys = 0;
        if (alloc_table(&pt_phys) != 0) {
            return -1;
        }
        volatile uint64_t* pt = table_ptr(pt_phys);
        uint64_t flags = PT_FLAG_PRESENT;
        if (*pd_entry & PT_FLAG_WRITE) {
            flags |= PT_FLAG_WRITE;
        }
        if (*pd_entry & PT_FLAG_NX) {
            flags |= PT_FLAG_NX;
        }
        flags |= table_flags;
        for (uint32_t i = 0; i < ENTRIES_PER_TABLE; ++i) {
            pt[i] = (base + ((uint64_t)i * PAGE_SIZE_4K)) | flags;
        }
        /* The PD entry now references a table: its protection moves to the 512
         * PTEs, and the entry itself carries none (no NX), so a later 4 KiB
         * remap of one page can make that page executable. */
        *pd_entry = pt_phys | PT_FLAG_PRESENT | PT_FLAG_WRITE | table_flags;
        return 0;
    }

    /* Case 1: entry absent — allocate a fresh PT. */
    uint64_t pt_phys = 0;
    if (alloc_table(&pt_phys) != 0) {
        return -1;
    }
    *pd_entry = pt_phys | PT_FLAG_PRESENT | PT_FLAG_WRITE | table_flags;
    return 0;
}

/* Maps the RAM run [base, base + bytes) into the physmap below `pdpt`: a 2 MiB
 * page for every 2 MiB chunk the run covers whole and no earlier run has
 * touched, 4 KiB pages for the rest. Read/write and never executable. Called
 * only from paging_init, before the kernel root is loaded, so table_ptr is the
 * identity map and no TLB holds a physmap entry. Returns 0, or -1 when a table
 * frame could not be allocated. */
typedef struct {
    uint64_t pdpt_phys;
} physmap_build_t;

static int physmap_map_range(uint64_t base, uint64_t bytes, void* opaque) {
    physmap_build_t* build = (physmap_build_t*)opaque;
    volatile uint64_t* pdpt = table_ptr(build->pdpt_phys);
    uint64_t start = (base + PAGE_SIZE_4K - 1u) & ~(PAGE_SIZE_4K - 1u);
    uint64_t end = (base + bytes) & ~(PAGE_SIZE_4K - 1u);
    if (end > KERNEL_PHYSMAP_BYTES) {
        klog_printf("[paging] physmap: RAM above %016llx not mapped\n",
                    (unsigned long long)KERNEL_PHYSMAP_BYTES);
        end = KERNEL_PHYSMAP_BYTES;
    }
    const uint64_t leaf = PT_FLAG_PRESENT | PT_FLAG_WRITE | PT_FLAG_NX;
    uint64_t phys = start;
    while (phys < end) {
        uint64_t pd_phys = 0;
        if (ensure_table((uint64_t*)&pdpt[(phys >> 30) & 0x1FFu], &pd_phys, 0) != 0) {
            return -1;
        }
        volatile uint64_t* pd = table_ptr(pd_phys);
        uint64_t pd_idx = (phys >> 21) & 0x1FFu;
        if ((phys & (PAGE_SIZE_2M - 1u)) == 0 && end - phys >= PAGE_SIZE_2M &&
            !(pd[pd_idx] & PT_FLAG_PRESENT)) {
            pd[pd_idx] = phys | leaf | PT_FLAG_LARGE_PAGE;
            phys += PAGE_SIZE_2M;
            continue;
        }
        if (pd[pd_idx] & PT_FLAG_LARGE_PAGE) {
            /* An earlier run mapped this whole chunk already. */
            phys = (phys & ~(PAGE_SIZE_2M - 1u)) + PAGE_SIZE_2M;
            continue;
        }
        if (ensure_pt_for_pd((uint64_t*)&pd[pd_idx], 0) != 0) {
            return -1;
        }
        volatile uint64_t* pt = table_ptr(entry_phys(pd[pd_idx]));
        uint64_t chunk_end = (phys & ~(PAGE_SIZE_2M - 1u)) + PAGE_SIZE_2M;
        if (chunk_end > end) {
            chunk_end = end;
        }
        for (; phys < chunk_end; phys += PAGE_SIZE_4K) {
            pt[(phys >> 12) & 0x1FFu] = phys | leaf;
        }
    }
    return 0;
}

/* Maps the image VAs [start, end), page-aligned, into the image page directory
 * at pd_phys as 4 KiB pages of their load addresses
 * (VA - KERNEL_HIGHER_HALF_BASE), present with the PT_FLAG_* bits `bits`.
 * Called only from paging_init, before the kernel root is loaded, so table_ptr
 * is the identity map. Returns 0, or -1 when a table frame could not be
 * allocated. */
static int map_image_range(uint64_t pd_phys, uint64_t start, uint64_t end, uint64_t bits) {
    volatile uint64_t* pd = table_ptr(pd_phys);
    for (uint64_t va = start; va < end; va += PAGE_SIZE_4K) {
        if (ensure_pt_for_pd((uint64_t*)&pd[(va >> 21) & 0x1FFu], 0) != 0) {
            return -1;
        }
        volatile uint64_t* pt = table_ptr(entry_phys(pd[(va >> 21) & 0x1FFu]));
        pt[(va >> 12) & 0x1FFu] = (va - KERNEL_HIGHER_HALF_BASE) | PT_FLAG_PRESENT | bits;
    }
    return 0;
}

/* Builds the kernel root from scratch and installs it in CR3, publishing it as
 * both g_pml4_phys and g_current_pml4_phys.  Runs once on the BSP while the
 * firmware identity map is still the active mapping, which is what lets
 * table_ptr address the freshly allocated frames by physical address.
 *
 * The kernel image (PML4 slot 511, PDPT slot 510) is mapped and nothing else
 * there: 4 KiB pages by section (map_image_range): .text read-only and
 * executable, .rodata read-only, .data, .bss and the boot stack read/write,
 * both never executable.
 * The physmap (PML4 slot KERNEL_PHYSMAP_TOP_INDEX) maps every RAM run of
 * boot_info's memory map (pfa_for_each_physmap_range); every later table_ptr
 * access goes through it.
 *
 * With IDENTITY_PD_COUNT == 0 a low identity PD is still built, because the
 * instruction stream is executing from a low VA at the moment CR3 is loaded.
 * The `mov cr3` and the `jmp` to the higher-half address of the label that
 * follows are emitted as one asm block so no compiler-generated low-VA
 * instruction can sit between them.  The kernel root then keeps that low slot
 * (see the TODO at the label); user roots do not. Right after the switch,
 * before anything logs or allocates, the frame allocator's tables leave
 * entry.S's bootstrap window, which the new root does not map
 * (pfa_tables_to_physmap).
 *
 * Returns 0 on success, -1 if any table frame could not be allocated.  Frames
 * already taken on a failure path are not returned to the allocator; a failure
 * here is fatal to boot anyway. */
int paging_init(const boot_info_t* boot_info) {
    uint64_t pml4_phys = 0;
    uint64_t pdpt_low_phys = 0;
    uint64_t pdpt_high_phys = 0;
    uint64_t pdpt_physmap_phys = 0;
    uint64_t pd_phys[IDENTITY_PD_COUNT_MAX] = {0};
    uint64_t pd_high_phys = 0;
    uint8_t bootstrap_low_slot = 0;
    uint32_t identity_pd_count = IDENTITY_PD_COUNT;

    if (alloc_table(&pml4_phys) != 0 || alloc_table(&pdpt_low_phys) != 0 ||
        alloc_table(&pdpt_high_phys) != 0 || alloc_table(&pdpt_physmap_phys) != 0) {
        klog_write("[paging] table alloc failed\n");
        return -1;
    }
    physmap_build_t build = {pdpt_physmap_phys};
    if (pfa_for_each_physmap_range(boot_info, physmap_map_range, &build) != 0) {
        klog_write("[paging] physmap build failed\n");
        return -1;
    }

    if (identity_pd_count == 0) {
        /* When dropping low identity mappings entirely, keep a temporary single
         * low PD alive only long enough to switch CR3 and jump execution into
         * the higher-half alias. */
        identity_pd_count = 1;
        bootstrap_low_slot = 1;
    }

    for (uint32_t i = 0; i < identity_pd_count; ++i) {
        if (alloc_table(&pd_phys[i]) != 0) {
            klog_write("[paging] pd alloc failed\n");
            return -1;
        }
    }
    if (alloc_table(&pd_high_phys) != 0) {
        klog_write("[paging] high pd alloc failed\n");
        return -1;
    }
    uint64_t text = (uint64_t)(uintptr_t)__kernel_start;
    uint64_t rodata = (uint64_t)(uintptr_t)__kernel_rodata_start;
    uint64_t data = (uint64_t)(uintptr_t)__kernel_data_start;
    uint64_t end = ((uint64_t)(uintptr_t)__kernel_end + PAGE_SIZE_4K - 1u) & ~(PAGE_SIZE_4K - 1u);
    if (map_image_range(pd_high_phys, text, rodata, 0) != 0 ||
        map_image_range(pd_high_phys, rodata, data, PT_FLAG_NX) != 0 ||
        map_image_range(pd_high_phys, data, end, PT_FLAG_WRITE | PT_FLAG_NX) != 0) {
        klog_write("[paging] image table alloc failed\n");
        return -1;
    }

    volatile uint64_t* pml4 = table_ptr(pml4_phys);
    volatile uint64_t* pdpt_low = table_ptr(pdpt_low_phys);
    volatile uint64_t* pdpt_high = table_ptr(pdpt_high_phys);

    if (identity_pd_count > 0) {
        pml4[0] = pdpt_low_phys | PT_FLAG_PRESENT | PT_FLAG_WRITE;
    } else {
        pml4[0] = 0;
    }
    pml4[511] = pdpt_high_phys | PT_FLAG_PRESENT | PT_FLAG_WRITE;
    pml4[KERNEL_PHYSMAP_TOP_INDEX] = pdpt_physmap_phys | PT_FLAG_PRESENT | PT_FLAG_WRITE;

    for (uint32_t pdpt_idx = 0; pdpt_idx < identity_pd_count; ++pdpt_idx) {
        volatile uint64_t* pd = table_ptr(pd_phys[pdpt_idx]);
        pdpt_low[pdpt_idx] = pd_phys[pdpt_idx] | PT_FLAG_PRESENT | PT_FLAG_WRITE;

        uint64_t phys_base = ((uint64_t)pdpt_idx) * (1ULL << 30);
        for (uint32_t pde_idx = 0; pde_idx < ENTRIES_PER_TABLE; ++pde_idx) {
            uint64_t phys = phys_base + ((uint64_t)pde_idx) * PAGE_SIZE_2M;
            pd[pde_idx] = phys | PT_FLAG_PRESENT | PT_FLAG_WRITE | PT_FLAG_LARGE_PAGE;
        }
    }
    pdpt_high[HIGHER_HALF_PDPT_INDEX] = pd_high_phys | PT_FLAG_PRESENT | PT_FLAG_WRITE;

    g_pml4_phys = pml4_phys;
    g_current_pml4_phys = g_pml4_phys;

    if (bootstrap_low_slot) {
        uint64_t high_target = addr_cast(uint64_t, &&paging_init_after_bootstrap);
        if (high_target < KERNEL_HIGHER_HALF_BASE) {
            high_target += KERNEL_HIGHER_HALF_BASE;
        }
        __asm__ volatile("mov %0, %%cr3\n"
                         "jmp *%1\n"
                         :
                         : "r"(g_pml4_phys), "r"(high_target)
                         : "memory");
    } else {
        WRITE_CR3(g_pml4_phys);
    }

paging_init_after_bootstrap:
    pfa_tables_to_physmap();
    if (bootstrap_low_slot) {
        /* TODO(#177): The kernel root keeps this low identity slot for good, because
         * early bring-up (boot_shadow_alloc_low and friends) still writes
         * through low physical addresses after the CR3 handoff.  Until those
         * callers use the physmap, the kernel root is weaker than the
         * user roots, which already honour IDENTITY_PD_COUNT = 0. */
    }

    klog_printf("[paging] cr3=%016llx\n[paging] higher-half=%016llx\n[paging] physmap=%016llx\n",
                (unsigned long long)g_pml4_phys,
                (unsigned long long)KERNEL_HIGHER_HALF_BASE,
                (unsigned long long)KERNEL_PHYSMAP_BASE);
    return 0;
}

uint64_t paging_get_higher_half_base(void) {
    return KERNEL_HIGHER_HALF_BASE;
}

/* Physical frame of the kernel root, or 0 before paging_init has run. */
uint64_t paging_get_root_table(void) {
    return g_pml4_phys;
}

/* Reads the executing CPU's live CR3.  Under SMP this is the only authoritative
 * source of "which root am I on": g_current_pml4_phys is a single global updated
 * by whichever CPU switched last. */
uint64_t paging_get_current_root_table(void) {
    uint64_t cr3 = 0;
    __asm__ volatile("mov %%cr3, %0" : "=r"(cr3));
    return cr3;
}

/* Load root_table into CR3 and mirror it in g_current_pml4_phys.  Returns 0, or
 * -1 for a zero root_table.  Naked so the compiler cannot wrap the CR3 write in
 * a frame or spill around it.  The mirror is a single global, last-writer-wins,
 * so under SMP it is not necessarily this CPU's root — read CR3 directly
 * (paging_get_current_root_table) wherever that distinction matters. */
__attribute__((naked)) int paging_switch_root(uint64_t root_table) {
    __asm__ volatile("test %rdi, %rdi\n"
                     "jz 1f\n"
                     "mov %rdi, g_current_pml4_phys(%rip)\n"
                     "mov %rdi, %cr3\n"
                     "xor %eax, %eax\n"
                     "ret\n"
                     "1:\n"
                     "mov $-1, %eax\n"
                     "ret\n");
}

/* Allocates a fresh root frame and seeds it with the shared kernel mappings.
 *
 * Slots 511 and KERNEL_PHYSMAP_TOP_INDEX are copied by VALUE from the kernel
 * root, so the child and the kernel share the same image-window and physmap
 * PDPT frames — the child does not own them and paging_destroy_address_space
 * must not free them.  Slot 0 is either empty
 * (IDENTITY_PD_COUNT == 0) or a privately allocated PDPT whose first
 * IDENTITY_PD_COUNT entries are copied from the kernel's.  Slot 1 (the user
 * slot) is left empty for paging_map_4k_in_root to populate on demand.
 *
 * *out_root_table receives a PHYSICAL frame address on success.  Returns 0 on
 * success, -1 on a NULL out pointer, before paging_init, on frame exhaustion, or
 * when the assembled root fails paging_verify_user_root_impl (in which case the
 * frames taken here are released again). */
static int paging_create_address_space_locked(uint64_t* out_root_table) {
    if (!out_root_table || !g_pml4_phys) {
        return -1;
    }
    uint64_t root = 0;
    uint64_t child_pdpt_low = 0;
    if (alloc_table(&root) != 0) {
        return -1;
    }
    volatile uint64_t* dst = table_ptr(root);
    volatile uint64_t* src = table_ptr(g_pml4_phys);
    volatile uint64_t* src_pdpt_low = 0;
    volatile uint64_t* dst_pdpt_low = 0;
    if (IDENTITY_PD_COUNT > 0) {
        if (!(src[0] & PT_FLAG_PRESENT) || alloc_table(&child_pdpt_low) != 0) {
            pfa_free_pages(root, 1);
            return -1;
        }
        src_pdpt_low = table_ptr(entry_phys(src[0]));
        dst_pdpt_low = table_ptr(child_pdpt_low);
        for (uint32_t i = 0; i < IDENTITY_PD_COUNT; ++i) {
            dst_pdpt_low[i] = src_pdpt_low[i];
        }
    }

    /* A child address space starts with only the shared kernel mappings: the
     * kernel image and MMIO slot in slot 511, the physmap in slot
     * KERNEL_PHYSMAP_TOP_INDEX,
     * and a private copy of the low identity PDPT in slot 0 only when
     * IDENTITY_PD_COUNT > 0. At the current baseline of 0, slot 0 is empty.
     * Slot 1 stays private for process-owned mappings. */
    dst[0] = (IDENTITY_PD_COUNT > 0) ? (child_pdpt_low | PT_FLAG_PRESENT | PT_FLAG_WRITE) : 0;
    dst[511] = src[511];
    dst[KERNEL_PHYSMAP_TOP_INDEX] = src[KERNEL_PHYSMAP_TOP_INDEX];
    /* The linear-memory window entries the kernel root has made so far; one
     * made later is copied when a walk or fault here meets it. */
    for (uint32_t i = WARP_LINMEM_TOP_INDEX; i < WARP_LINMEM_TOP_INDEX + WARP_LINMEM_TOP_COUNT;
         ++i) {
        dst[i] = __atomic_load_n(&src[i], __ATOMIC_ACQUIRE);
    }
    if (paging_verify_user_root_impl(root, 1) != 0) {
        pfa_free_pages(child_pdpt_low, 1);
        pfa_free_pages(root, 1);
        return -1;
    }
    *out_root_table = root;
    return 0;
}

int paging_create_address_space(uint64_t* out_root_table) {
    ksync_spinlock_lock(&g_paging_lock);
    int rc = paging_create_address_space_locked(out_root_table);
    ksync_spinlock_unlock(&g_paging_lock);
    return rc;
}

/* Frees a low-slot PDPT that a user root owns, with every PD and PT frame below
 * it that the root owns too: paging_clone_low_slot_in_root gives each its own.
 * A PD or PT whose frame is the one the kernel root's low slot has at the same
 * index is the kernel's, shared by value, and is left alone -- which is what
 * paging_create_address_space's IDENTITY_PD_COUNT copy installs.  Leaf frames,
 * 4 KiB or 2 MiB, are never freed: in the low slot they are the kernel's
 * identity map.  The caller has already established that `pdpt_phys` itself is
 * not the kernel's low PDPT. */
static void free_private_low_slot(uint64_t pdpt_phys) {
    volatile uint64_t* kernel_pml4 = table_ptr(g_pml4_phys);
    volatile uint64_t* kpdpt =
        (kernel_pml4[0] & PT_FLAG_PRESENT) ? table_ptr(entry_phys(kernel_pml4[0])) : 0;
    volatile uint64_t* pdpt = table_ptr(pdpt_phys);
    for (uint32_t i = 0; i < ENTRIES_PER_TABLE; ++i) {
        if (!(pdpt[i] & PT_FLAG_PRESENT) || (pdpt[i] & PT_FLAG_LARGE_PAGE)) {
            continue;
        }
        uint64_t pd_phys = entry_phys(pdpt[i]);
        uint64_t kpd_phys = 0;
        if (kpdpt && (kpdpt[i] & PT_FLAG_PRESENT) && !(kpdpt[i] & PT_FLAG_LARGE_PAGE)) {
            kpd_phys = entry_phys(kpdpt[i]);
        }
        if (pd_phys == kpd_phys) {
            continue;
        }
        volatile uint64_t* pd = table_ptr(pd_phys);
        volatile uint64_t* kpd = kpd_phys ? table_ptr(kpd_phys) : 0;
        for (uint32_t j = 0; j < ENTRIES_PER_TABLE; ++j) {
            if (!(pd[j] & PT_FLAG_PRESENT) || (pd[j] & PT_FLAG_LARGE_PAGE)) {
                continue;
            }
            uint64_t pt_phys = entry_phys(pd[j]);
            if (kpd && (kpd[j] & PT_FLAG_PRESENT) && !(kpd[j] & PT_FLAG_LARGE_PAGE) &&
                entry_phys(kpd[j]) == pt_phys) {
                continue;
            }
            pfa_free_pages(pt_phys, 1);
        }
        pfa_free_pages(pd_phys, 1);
    }
    pfa_free_pages(pdpt_phys, 1);
}

/* Frees the page-table STRUCTURE owned by a user root: every PT and PD below
 * the user slot (PML4 index 1), that slot's PDPT, a private low PDPT in slot 0
 * when it is not the kernel's own, and finally the root frame itself.
 *
 * Leaf frames stay untouched — the mapped data pages belong to the memory-region
 * and shared-memory owners, which release them separately, and 2 MiB leaf PDEs
 * are skipped for the same reason.  Slot 511 is deliberately not walked: it is
 * an alias of the kernel's higher-half PDPT.
 *
 * A zero root, and the kernel root itself, are ignored.  Each frame freed here
 * is freed exactly once, so calling this twice for the same root trips the
 * allocator's double-free panic.
 *
 * A private low slot goes with free_private_low_slot, which also frees the PD
 * and PT frames paging_clone_low_slot_in_root installed below it. */
void paging_destroy_address_space(uint64_t root_table) {
    if (!root_table || root_table == g_pml4_phys) {
        return;
    }

    volatile uint64_t* pml4 = table_ptr(root_table);
    volatile uint64_t* kernel = table_ptr(g_pml4_phys);
    if (pml4[USER_PML4_INDEX] & PT_FLAG_PRESENT) {
        uint64_t pdpt_phys = entry_phys(pml4[USER_PML4_INDEX]);
        volatile uint64_t* pdpt = table_ptr(pdpt_phys);
        for (uint32_t pdpt_idx = 0; pdpt_idx < ENTRIES_PER_TABLE; ++pdpt_idx) {
            if (!(pdpt[pdpt_idx] & PT_FLAG_PRESENT)) {
                continue;
            }
            uint64_t pd_phys = entry_phys(pdpt[pdpt_idx]);
            volatile uint64_t* pd = table_ptr(pd_phys);
            for (uint32_t pd_idx = 0; pd_idx < ENTRIES_PER_TABLE; ++pd_idx) {
                if (!(pd[pd_idx] & PT_FLAG_PRESENT)) {
                    continue;
                }
                if (pd[pd_idx] & PT_FLAG_LARGE_PAGE) {
                    /* Do not free mapped leaf frames here. Memory-region/shared
                     * ownership tears those down, while paging teardown owns only
                     * the page-table structures. */
                    continue;
                } else {
                    uint64_t pt_phys = entry_phys(pd[pd_idx]);
                    volatile uint64_t* pt = table_ptr(pt_phys);
                    (void)pt;
                    pfa_free_pages(pt_phys, 1);
                }
            }
            pfa_free_pages(pd_phys, 1);
        }
        pfa_free_pages(pdpt_phys, 1);
    }
    if ((pml4[0] & PT_FLAG_PRESENT) && (!kernel || entry_phys(pml4[0]) != entry_phys(kernel[0]))) {
        free_private_low_slot(entry_phys(pml4[0]));
    }
    pfa_free_pages(root_table, 1);
}

/* Gives root_table a PRIVATE deep copy of the kernel root's low slot (PML4
 * index 0): a fresh PDPT, a fresh PD per present PDPT entry, and a fresh PT per
 * present 4 KiB PDE.  2 MiB PDEs are copied verbatim, so the leaf frames they
 * describe stay shared with the kernel root; only the table frames are new.
 *
 * The copy is a snapshot — later changes to the kernel's low slot do not
 * propagate — which is what lets paging_strip_low_slot_in_root drop this slot
 * from one root without disturbing the kernel's.
 *
 * dst[0] is overwritten, so any subtree previously installed there is dropped
 * without being freed.  Returns 0 on success, -1 when either root is missing,
 * when the kernel root has no low slot, or on frame exhaustion.  Each new table
 * is linked into its parent as soon as it is allocated, so on exhaustion the
 * partial copy is one tree, which free_private_low_slot releases whole before
 * dst is touched. */
int paging_clone_low_slot_in_root(uint64_t root_table) {
    if (!root_table || !g_pml4_phys) {
        return -1;
    }
    volatile uint64_t* dst = table_ptr(root_table);
    volatile uint64_t* src = table_ptr(g_pml4_phys);
    if (!(src[0] & PT_FLAG_PRESENT)) {
        return -1;
    }
    uint64_t src_pdpt_phys = entry_phys(src[0]);
    volatile uint64_t* src_pdpt = table_ptr(src_pdpt_phys);
    uint64_t new_pdpt_phys = 0;
    if (alloc_table(&new_pdpt_phys) != 0) {
        return -1;
    }
    volatile uint64_t* new_pdpt = table_ptr(new_pdpt_phys);

    for (uint32_t pdpt_i = 0; pdpt_i < ENTRIES_PER_TABLE; ++pdpt_i) {
        uint64_t pdpt_entry = src_pdpt[pdpt_i];
        if (!(pdpt_entry & PT_FLAG_PRESENT)) {
            continue;
        }

        uint64_t src_pd_phys = entry_phys(pdpt_entry);
        uint64_t new_pd_phys = 0;
        if (alloc_table(&new_pd_phys) != 0) {
            free_private_low_slot(new_pdpt_phys);
            return -1;
        }
        new_pdpt[pdpt_i] = (new_pd_phys & ~0xFFFULL) | (pdpt_entry & 0xFFFULL);
        volatile uint64_t* src_pd = table_ptr(src_pd_phys);
        volatile uint64_t* new_pd = table_ptr(new_pd_phys);

        for (uint32_t pd_i = 0; pd_i < ENTRIES_PER_TABLE; ++pd_i) {
            uint64_t pd_entry = src_pd[pd_i];
            if (!(pd_entry & PT_FLAG_PRESENT)) {
                continue;
            }
            if (pd_entry & PT_FLAG_LARGE_PAGE) {
                new_pd[pd_i] = pd_entry;
                continue;
            }

            uint64_t src_pt_phys = entry_phys(pd_entry);
            uint64_t new_pt_phys = 0;
            if (alloc_table(&new_pt_phys) != 0) {
                free_private_low_slot(new_pdpt_phys);
                return -1;
            }
            volatile uint64_t* src_pt = table_ptr(src_pt_phys);
            volatile uint64_t* new_pt = table_ptr(new_pt_phys);
            for (uint32_t pt_i = 0; pt_i < ENTRIES_PER_TABLE; ++pt_i) {
                new_pt[pt_i] = src_pt[pt_i];
            }
            new_pd[pd_i] = (new_pt_phys & ~0xFFFULL) | (pd_entry & 0xFFFULL);
        }
    }

    dst[0] = (new_pdpt_phys & ~0xFFFULL) | (src[0] & 0xFFFULL);
    return 0;
}

/* Installs a 4 KiB mapping virt -> phys in root_table.
 *
 * root_table and phys are PHYSICAL frame addresses; virt is a virtual address in
 * root_table's address space, not necessarily the running one — the walk goes
 * through the physmap, so mapping into a foreign root does not require
 * switching CR3.  Both are truncated to 4 KiB granularity.
 *
 * flags are MEM_REGION_FLAG_* bits, not raw PTE bits.  The user bit and the VA
 * must agree: PML4 slot 1 is the user slot and requires MEM_REGION_FLAG_USER,
 * every other slot forbids it.  W^X is enforced for user mappings (WRITE and
 * EXEC together are refused), and NX is set on every mapping without
 * MEM_REGION_FLAG_EXEC.  MEM_REGION_FLAG_USER also propagates PT_FLAG_USER into
 * the intermediate PML4E/PDPTE/PDE, which is required by the hardware.
 *
 * Missing intermediate tables are allocated; a 2 MiB PDE covering virt is
 * exploded into a PT first, preserving its W/NX bits.  An already-present leaf
 * PTE is replaced in place (used for shared-memory overlays over wasm linear
 * pages), so this is a map-or-remap, and the old physical frame is not freed.
 *
 * The TLB entry is invalidated on the calling CPU only.
 *
 * Returns 0 on success, -1 on a zero root, a flags/VA user-bit mismatch, a W^X
 * violation, or table-frame exhaustion. */
static int paging_map_4k_in_root_locked(uint64_t root_table, uint64_t virt, uint64_t phys,
                                        uint64_t flags) {
    if (!root_table) {
        return -1;
    }

    uint64_t pml4_idx = (virt >> 39) & 0x1FF;
    uint64_t pdpt_idx = (virt >> 30) & 0x1FF;
    uint64_t pd_idx = (virt >> 21) & 0x1FF;
    uint64_t pt_idx = (virt >> 12) & 0x1FF;

    uint8_t user_slot = is_user_slot_virt(virt);
    if (user_slot && !(flags & MEM_REGION_FLAG_USER)) {
        return -1;
    }
    if (!user_slot && (flags & MEM_REGION_FLAG_USER)) {
        return -1;
    }
    if ((flags & MEM_REGION_FLAG_USER) && (flags & MEM_REGION_FLAG_WRITE) &&
        (flags & MEM_REGION_FLAG_EXEC)) {
        /* Enforce W^X policy for user mappings. */
        return -1;
    }

    uint64_t table_flags = 0;
    if (flags & MEM_REGION_FLAG_USER) {
        table_flags |= PT_FLAG_USER;
    }

    volatile uint64_t* pml4 = table_ptr(root_table);
    /* The window's tables are the kernel root's, shared by every root: one made
     * here in a user root would be private to it. */
    if (is_linmem_top_index(pml4_idx) && !(pml4[pml4_idx] & PT_FLAG_PRESENT) &&
        sync_linmem_top(pml4, pml4_idx, 1) != 0) {
        return -1;
    }
    uint64_t pdpt_phys = 0;
    if (ensure_table((uint64_t*)&pml4[pml4_idx], &pdpt_phys, table_flags) != 0) {
        return -1;
    }

    volatile uint64_t* pdpt = table_ptr(pdpt_phys);
    uint64_t pd_phys = 0;
    if (ensure_table((uint64_t*)&pdpt[pdpt_idx], &pd_phys, table_flags) != 0) {
        return -1;
    }

    volatile uint64_t* pd = table_ptr(pd_phys);
    if (ensure_pt_for_pd((uint64_t*)&pd[pd_idx], table_flags) != 0) {
        return -1;
    }

    uint64_t pt_phys = entry_phys(pd[pd_idx]);
    volatile uint64_t* pt = table_ptr(pt_phys);

    uint64_t map_flags = PT_FLAG_PRESENT;
    if (flags & MEM_REGION_FLAG_WRITE) {
        map_flags |= PT_FLAG_WRITE;
    }
    if (flags & MEM_REGION_FLAG_USER) {
        map_flags |= PT_FLAG_USER;
    }
    if (!(flags & MEM_REGION_FLAG_EXEC)) {
        map_flags |= PT_FLAG_NX;
    }
    if (flags & MEM_REGION_FLAG_DEVICE) {
        /* PAT index 3 (PCD|PWT) is UC in the power-on PAT, which the kernel
         * does not reprogram. */
        map_flags |= PT_FLAG_PCD | PT_FLAG_PWT;
    }
    if (pt[pt_idx] & PT_FLAG_PRESENT) {
        /* Allow explicit remap updates (e.g. shared-memory overlays on wasm
         * linear pages) by replacing present 4K PTEs in place. The old
         * translation may be cached on any CPU running this root. */
        pt[pt_idx] = (phys & ~0xFFFULL) | map_flags;
        paging_invalidate_range_all(virt, 0x1000ULL);
        return 0;
    }
    pt[pt_idx] = (phys & ~0xFFFULL) | map_flags;
    invlpg(virt);
    return 0;
}

int paging_map_4k_in_root(uint64_t root_table, uint64_t virt, uint64_t phys, uint64_t flags) {
    ksync_spinlock_lock(&g_paging_lock);
    int rc = paging_map_4k_in_root_locked(root_table, virt, phys, flags);
    ksync_spinlock_unlock(&g_paging_lock);
    return rc;
}

/* Resolve the physical address backing `virt` in `root_table` (0 = current
 * root) via a read-only page-table walk.  Returns the full physical address
 * including the in-page offset, or 0 if any level is not present.  Handles
 * 1 GiB / 2 MiB large pages.  Masks the phys field explicitly (bits 12..51) so
 * a set NX/high bit on a data PTE cannot leak into the result.  Used by the
 * WARP linmem chokepoint to recover scattered physical pages from a dedicated-
 * VA pointer without maintaining a per-page phys list.  A non-null out_access
 * receives the access the walk grants (paging_virt_to_phys_access): stores are
 * permitted only when every entry of it carries R/W (Intel SDM Vol. 3A 4.6.1,
 * CR0.WP set), and it is 0 when unmapped. */
static uint64_t virt_lookup(uint64_t root_table, uint64_t virt, uint32_t* out_access) {
    if (out_access) {
        *out_access = 0;
    }
    if (root_table == 0) {
        /* Under SMP the current root must come from this CPU's live CR3, not
         * the last writer to the shared g_current_pml4_phys mirror.  WARP's
         * dedicated linmem VA window resolves backing phys pages through this
         * helper during ring-3 setup, so using the mirror can walk another
         * CPU's address space and make ring-3 dual-map setup fail. */
        root_table = paging_get_current_root_table();
    }
    if (root_table == 0) {
        return 0;
    }
    const uint64_t PHYS_MASK = 0x000FFFFFFFFFF000ULL; /* bits 12..51 */
    uint64_t pml4_idx = (virt >> 39) & 0x1FF;
    uint64_t pdpt_idx = (virt >> 30) & 0x1FF;
    uint64_t pd_idx = (virt >> 21) & 0x1FF;
    uint64_t pt_idx = (virt >> 12) & 0x1FF;

    volatile uint64_t* pml4 = table_ptr(root_table);
    if (!(pml4[pml4_idx] & PT_FLAG_PRESENT) &&
        (!is_linmem_top_index(pml4_idx) || sync_linmem_top(pml4, pml4_idx, 0) != 0)) {
        return 0;
    }
    uint64_t write = pml4[pml4_idx] & PT_FLAG_WRITE;
    volatile uint64_t* pdpt = table_ptr(pml4[pml4_idx] & PHYS_MASK);
    uint64_t pdpte = pdpt[pdpt_idx];
    uint64_t phys = 0;
    if (!(pdpte & PT_FLAG_PRESENT)) {
        return 0;
    }
    write &= pdpte;
    if (pdpte & PT_FLAG_LARGE_PAGE) { /* 1 GiB page */
        phys = (pdpte & 0x000FFFFFC0000000ULL) | (virt & 0x3FFFFFFFULL);
    } else {
        volatile uint64_t* pd = table_ptr(pdpte & PHYS_MASK);
        uint64_t pde = pd[pd_idx];
        if (!(pde & PT_FLAG_PRESENT)) {
            return 0;
        }
        write &= pde;
        if (pde & PT_FLAG_LARGE_PAGE) { /* 2 MiB page */
            phys = (pde & 0x000FFFFFFFE00000ULL) | (virt & 0x1FFFFFULL);
        } else {
            volatile uint64_t* pt = table_ptr(pde & PHYS_MASK);
            uint64_t pte = pt[pt_idx];
            if (!(pte & PT_FLAG_PRESENT)) {
                return 0;
            }
            write &= pte;
            phys = (pte & PHYS_MASK) | (virt & 0xFFFULL);
        }
    }
    if (out_access) {
        *out_access = MEM_REGION_FLAG_READ | (write ? MEM_REGION_FLAG_WRITE : 0u);
    }
    return phys;
}

uint64_t paging_virt_to_phys_in_root(uint64_t root_table, uint64_t virt) {
    return virt_lookup(root_table, virt, 0);
}

paging_pin_result_t paging_pin_user_page_in_root(uint64_t root_table, uint64_t virt,
                                                 uint32_t needed_flags, uint64_t* out_frame) {
    if (!root_table || !out_frame || !is_user_slot_virt(virt)) {
        return PAGING_PIN_DENIED;
    }
    paging_pin_result_t result = PAGING_PIN_UNMAPPED;
    ksync_spinlock_lock(&g_paging_lock);
    /* The user slot holds 4 KiB leaves only (paging_map_4k_in_root), and its
     * table entries carry USER and WRITE, so the leaf decides the access. */
    volatile uint64_t* table = table_ptr(root_table);
    uint64_t entry = table[(virt >> 39) & 0x1FF];
    for (int shift = 30; shift >= 12 && (entry & PT_FLAG_PRESENT); shift -= 9) {
        if (entry & PT_FLAG_LARGE_PAGE) {
            entry = 0;
            break;
        }
        table = table_ptr(entry_phys(entry));
        entry = table[(virt >> shift) & 0x1FF];
    }
    uint64_t frame = 0;
    result = paging_x86_64_user_leaf_access(entry, needed_flags, &frame);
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

/* x86_64 replaces a present entry in place (paging_map_4k_in_root), so a remap
 * never leaves a translation gap to wait out. */
int paging_fault_retry_after_remap(uint64_t virt) {
    (void)virt;
    return 0;
}

/* paging_virt_to_phys_in_root against the executing CPU's live CR3. */
uint64_t paging_virt_to_phys(uint64_t virt) {
    return virt_lookup(0, virt, 0);
}

uint64_t paging_virt_to_phys_access(uint64_t virt, uint32_t* out_access) {
    return virt_lookup(0, virt, out_access);
}

/* Removes the low identity slot (PML4 index 0) from a user root and, when that
 * slot is private, frees it with free_private_low_slot, PD and PT frames
 * included — a root still pointing at the kernel's own low PDPT just has the
 * entry cleared.
 *
 * If root_table happens to be the active root, CR3 is rewritten to flush the
 * stale TLB entries on this CPU before returning.
 *
 * Returns 0 when the root is absent-low-slot AND passes the shared-kernel-layout
 * verification, -1 otherwise, including for a zero root or the kernel root
 * (which must keep its low slot). */
int paging_strip_low_slot_in_root(uint64_t root_table) {
    if (!root_table || root_table == g_pml4_phys) {
        return -1;
    }
    volatile uint64_t* pml4 = table_ptr(root_table);
    if (!(pml4[0] & PT_FLAG_PRESENT)) {
        return paging_verify_user_root_impl(root_table, 0);
    }
    uint64_t pdpt_low_phys = entry_phys(pml4[0]);
    uint64_t kernel_pdpt_low_phys = 0;
    if (g_pml4_phys) {
        volatile uint64_t* kernel_pml4 = table_ptr(g_pml4_phys);
        if (kernel_pml4[0] & PT_FLAG_PRESENT) {
            kernel_pdpt_low_phys = entry_phys(kernel_pml4[0]);
        }
    }
    pml4[0] = 0;
    if (paging_get_current_root_table() == root_table) {
        WRITE_CR3(root_table);
    }
    if (pdpt_low_phys && pdpt_low_phys != kernel_pdpt_low_phys) {
        free_private_low_slot(pdpt_low_phys);
    }
    return paging_verify_user_root_impl(root_table, 0);
}

/* Clears the leaf PTE for virt in root_table and invalidates it on the calling
 * CPU.  The physical frame is NOT freed and the now-possibly-empty PT/PD/PDPT
 * are not reclaimed; frame ownership lives with the caller that mapped it.
 *
 * A 2 MiB PDE covering virt is exploded into a PT first — which ALLOCATES a
 * table frame — so that a single 4 KiB hole can be punched into it.
 *
 * Returns 0 on success, -1 for a zero root or when any level along the walk,
 * including the leaf, is not present. */
static int paging_unmap_4k_in_root_locked(uint64_t root_table, uint64_t virt) {
    if (!root_table) {
        return -1;
    }

    uint64_t pml4_idx = (virt >> 39) & 0x1FF;
    uint64_t pdpt_idx = (virt >> 30) & 0x1FF;
    uint64_t pd_idx = (virt >> 21) & 0x1FF;
    uint64_t pt_idx = (virt >> 12) & 0x1FF;

    volatile uint64_t* pml4 = table_ptr(root_table);
    if (!(pml4[pml4_idx] & PT_FLAG_PRESENT) &&
        (!is_linmem_top_index(pml4_idx) || sync_linmem_top(pml4, pml4_idx, 0) != 0)) {
        return -1;
    }
    volatile uint64_t* pdpt = table_ptr(entry_phys(pml4[pml4_idx]));
    if (!(pdpt[pdpt_idx] & PT_FLAG_PRESENT)) {
        return -1;
    }
    volatile uint64_t* pd = table_ptr(entry_phys(pdpt[pdpt_idx]));
    if (!(pd[pd_idx] & PT_FLAG_PRESENT)) {
        return -1;
    }
    if (pd[pd_idx] & PT_FLAG_LARGE_PAGE) {
        if (ensure_pt_for_pd((uint64_t*)&pd[pd_idx], 0) != 0) {
            return -1;
        }
    }
    volatile uint64_t* pt = table_ptr(entry_phys(pd[pd_idx]));
    if (!(pt[pt_idx] & PT_FLAG_PRESENT)) {
        return -1;
    }
    pt[pt_idx] = 0;
    invlpg(virt);
    return 0;
}

int paging_unmap_4k_in_root(uint64_t root_table, uint64_t virt) {
    ksync_spinlock_lock(&g_paging_lock);
    int rc = paging_unmap_4k_in_root_locked(root_table, virt);
    if (rc == 0) {
        paging_invalidate_range_all(virt, 0x1000ULL);
    }
    ksync_spinlock_unlock(&g_paging_lock);
    return rc;
}

/* Every listed page is cleared first, with only the local INVLPG each, and
 * then one paging_invalidate_range_all covers the span from the lowest to the
 * highest page unmapped; a span above the per-page limit drops the whole TLB
 * (arch_tlb_invalidate_local), so its cost does not grow with the span. */
int paging_unmap_pages_in_root(uint64_t root_table, const uint64_t* virts, uint32_t count) {
    uint32_t unmapped = 0;
    uint64_t lowest = ~0ULL;
    uint64_t highest = 0;
    if (!root_table || !virts) {
        return -1;
    }
    ksync_spinlock_lock(&g_paging_lock);
    for (uint32_t i = 0; i < count; ++i) {
        uint64_t page = virts[i] & ~0xFFFULL;
        if (paging_unmap_4k_in_root_locked(root_table, page) == 0) {
            unmapped++;
            lowest = page < lowest ? page : lowest;
            highest = page > highest ? page : highest;
        }
    }
    if (unmapped != 0u) {
        paging_invalidate_range_all(lowest, highest - lowest + 0x1000ULL);
    }
    ksync_spinlock_unlock(&g_paging_lock);
    return (int)unmapped;
}

/* The walk itself is paging_x86_64_collect_4k (paging_leaf.h), run through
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
    uint32_t n = paging_collect_4k_run(
        paging_x86_64_collect_4k, table_ptr, root_table, cursor, end, virts, frames, max);
    ksync_spinlock_unlock(&g_paging_lock);
    return n;
}

/* Every present page is cleared first, with only the local INVLPG each, and
 * then the whole range goes in one paging_invalidate_range_all. */
int paging_unmap_range_in_root(uint64_t root_table, uint64_t virt, uint64_t len) {
    uint32_t unmapped = 0;
    if (!root_table) {
        return -1;
    }
    uint64_t start = virt & ~0xFFFULL;
    ksync_spinlock_lock(&g_paging_lock);
    for (uint64_t page = start; page < virt + len; page += 0x1000ULL) {
        if (paging_unmap_4k_in_root_locked(root_table, page) == 0) {
            unmapped++;
        }
    }
    if (unmapped != 0u) {
        paging_invalidate_range_all(start, virt + len - start);
    }
    ksync_spinlock_unlock(&g_paging_lock);
    return (int)unmapped;
}

/* paging_map_4k_in_root against the executing CPU's live CR3, so on a user CR3
 * this maps into that process's address space, not the kernel root's. */
int paging_map_4k(uint64_t virt, uint64_t phys, uint64_t flags) {
    return paging_map_4k_in_root(paging_get_current_root_table(), virt, phys, flags);
}

/* paging_unmap_4k_in_root against the executing CPU's live CR3. */
int paging_unmap_4k(uint64_t virt) {
    return paging_unmap_4k_in_root(paging_get_current_root_table(), virt);
}

/* Checks that root_table still carries exactly the shared-kernel layout every
 * user root is required to have: PML4[511] bit-identical to the kernel root's,
 * no populated PML4 slot other than 0, 1, 511 and the linear-memory window's (each
 * absent or identical to the kernel root's), the higher-half PDPT populated only in
 * the kernel and MMIO slots, the image's PD present exactly over the entries that
 * cover the kernel image, and — when slot 0 exists — its PDPT populated
 * exactly over the first IDENTITY_PD_COUNT entries.
 *
 * Returns 0 when the layout matches and -1 on the first mismatch; a non-zero
 * log_failures emits the offending index and entry through klog. */
int paging_verify_user_root(uint64_t root_table, int log_failures) {
    return paging_verify_user_root_impl(root_table, log_failures ? 1 : 0);
}

/* paging_verify_user_root plus the post-strip requirement that PML4[0] is
 * absent.  Returns 0 only when both hold. */
int paging_verify_user_root_no_low_slot(uint64_t root_table, int log_failures) {
    if (paging_verify_user_root_impl(root_table, log_failures ? 1 : 0) != 0) {
        return -1;
    }
    if (!root_table) {
        return -1;
    }
    volatile uint64_t* root = table_ptr(root_table);
    if (root[0] & PT_FLAG_PRESENT) {
        if (log_failures) {
            klog_printf("[paging] verify fail: low slot still present pml4[0]=%016llx\n",
                        (unsigned long long)root[0]);
        }
        return -1;
    }
    return 0;
}

/* Diagnostic dump of the kernel-visible part of a root: the three interesting
 * PML4 entries and every present higher-half PDPT entry.  Writes to klog only
 * and changes no state; a zero root is ignored. */
void paging_dump_user_root_kernel_mappings(uint64_t root_table) {
    if (!root_table) {
        return;
    }
    volatile uint64_t* root = table_ptr(root_table);
    klog_printf("[paging] dump root=%016llx pml4[0]=%016llx pml4[1]=%016llx pml4[511]=%016llx\n",
                (unsigned long long)root_table,
                (unsigned long long)root[0],
                (unsigned long long)root[1],
                (unsigned long long)root[511]);
    if (!(root[511] & PT_FLAG_PRESENT)) {
        klog_write("[paging] dump: pml4[511] not present\n");
        return;
    }
    volatile uint64_t* pdpt_high = table_ptr(entry_phys(root[511]));
    for (uint32_t i = 0; i < ENTRIES_PER_TABLE; ++i) {
        if (!(pdpt_high[i] & PT_FLAG_PRESENT)) {
            continue;
        }
        klog_printf("[paging] dump: pdpt_high[%u]=%016llx\n",
                    (unsigned int)i,
                    (unsigned long long)pdpt_high[i]);
    }
}
