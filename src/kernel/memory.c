/* memory.c - Virtual memory context management and shared region allocator.
 * Each process has an mm_context_t with a list of mem_region_t entries and a PML4.
 * mm_handle_page_fault() demand-maps pages on first access.
 * Cross-process sharing is the transfer-buffer registry's job, not this file's. */
#include "memory.h"
#include "klog.h"
#include "paging.h"
#include "physmap.h"
#include "physmem.h"
#include "serial.h"
#include "list.h"
#include "sync/spinlock.h"
#include "string.h"
#include "wasmos_status.h"

#define PAGE_SIZE 0x1000ULL
#define MM_USER_LINEAR_BASE 0x0000008000000000ULL
#define MM_USER_STACK_BASE 0x0000008100000000ULL
#define MM_USER_HEAP_BASE 0x0000008200000000ULL
#define MM_USER_IPC_BASE 0x0000008300000000ULL
#define MM_USER_DEVICE_BASE 0x0000008400000000ULL
static const boot_info_t* g_boot_info;
static list_t g_contexts;
static ksync_spinlock_t g_contexts_lock;
static mm_context_t g_root_ctx;

static int mm_region_flags_valid(uint32_t flags);
static int mm_range_permitted_locked(mm_context_t* ctx, uint64_t cur, uint64_t end,
                                     uint32_t needed_flags);
static int mm_fault_map_locked(mm_context_t* ctx, uint64_t addr, uint32_t access);
static mem_region_t* mm_context_add_region_slot(mm_context_t* ctx, uint64_t base, uint64_t size,
                                                uint32_t flags, mem_region_type_t type);
static void mm_context_release_regions(mm_context_t* ctx);
static void mm_anon_region_free_locked(mm_context_t* ctx, mem_region_t* region, int unmap);
static uint8_t* mm_frame_ptr(uint64_t frame);
static mm_context_t* mm_context_get_locked(uint32_t id);
static uint64_t mm_region_virtual_base(mm_context_t* ctx, mem_region_type_t type, uint64_t pages) {
    (void)pages;
    if (!ctx) {
        return 0;
    }
    switch (type) {
    case MEM_REGION_WASM_LINEAR:
        return MM_USER_LINEAR_BASE;
    case MEM_REGION_STACK:
        return MM_USER_STACK_BASE;
    case MEM_REGION_HEAP:
        return MM_USER_HEAP_BASE;
    case MEM_REGION_IPC:
        return MM_USER_IPC_BASE;
    case MEM_REGION_DEVICE:
        return MM_USER_DEVICE_BASE;
    case MEM_REGION_CODE:
    default:
        return 0;
    }
}

/* Brings the whole memory subsystem up in order: locks, the frame allocator, the
 * kernel page tables, the context list, and finally context 0 with its default
 * regions.  Runs once on the BSP before any other mm_* call.
 *
 * boot_info is retained as a borrowed pointer for the life of the kernel, so it
 * must reference memory that survives ExitBootServices.
 *
 * Nothing here is fatal by itself — a failed paging_init, context-list init or
 * region allocation is logged and execution continues — so a caller that needs a
 * working subsystem has to check the state it depends on.  Context 0's regions
 * are created WITHOUT MEM_REGION_FLAG_USER: it is the kernel/supervisor context
 * and its regions are not reachable from ring 3. */
void mm_init(const boot_info_t* boot_info) {
    g_boot_info = boot_info;
    klog_write("[mm] init\n");
    ksync_spinlock_init(&g_contexts_lock);
    pfa_init(boot_info);
    if (paging_init(boot_info) != 0) {
        klog_write("[mm] paging init failed\n");
    } else {
        klog_write("[mm] paging init\n");
        /* Poisoning reaches frames through the physmap paging_init built. */
        pfa_poison_enable();
    }

    if (list_init(&g_contexts, (uint32_t)sizeof(mm_context_t), LIST_IMPL_ARRAY_CHUNK, 16) != 0) {
        klog_write("[mm] context list init failed\n");
    }

    if (mm_context_init(&g_root_ctx, 0) == 0) {
        g_root_ctx.root_table = paging_get_root_table();
        mm_context_alloc_region(
            &g_root_ctx, 16, MEM_REGION_FLAG_READ | MEM_REGION_FLAG_WRITE, MEM_REGION_WASM_LINEAR);
        mm_context_alloc_region(
            &g_root_ctx, 4, MEM_REGION_FLAG_READ | MEM_REGION_FLAG_WRITE, MEM_REGION_STACK);
        mm_context_alloc_region(
            &g_root_ctx, 8, MEM_REGION_FLAG_READ | MEM_REGION_FLAG_WRITE, MEM_REGION_HEAP);
        mm_context_alloc_region(
            &g_root_ctx, 2, MEM_REGION_FLAG_READ | MEM_REGION_FLAG_WRITE, MEM_REGION_IPC);
        mm_context_alloc_region(
            &g_root_ctx, 2, MEM_REGION_FLAG_READ | MEM_REGION_FLAG_WRITE, MEM_REGION_DEVICE);
    }

    klog_printf("[mm] ctx0 regions=0x%016llX\n", (unsigned long long)g_root_ctx.region_count);
}

/* Zero-initialises a caller-provided context and creates its region list.  It
 * does NOT create an address space: root_table is left 0 and must be filled in
 * by the caller (mm_context_create does it through paging_create_address_space).
 *
 * Returns 0 on success, -1 for a NULL ctx or a failed list_init.  ctx is fully
 * overwritten, so calling this on a live context leaks its regions and its
 * region list. */
int mm_context_init(mm_context_t* ctx, uint32_t id) {
    if (!ctx) {
        return -1;
    }
    memset(ctx, 0, sizeof(*ctx));
    ctx->id = id;
    ctx->root_table = 0;
    ctx->region_count = 0;
    ksync_spinlock_init(&ctx->regions_lock);
    if (list_init(&ctx->regions, (uint32_t)sizeof(mem_region_t), LIST_IMPL_ARRAY_CHUNK, 8) != 0) {
        return -1;
    }
    return 0;
}

/* Records a region descriptor only: `base` is a virtual address in ctx's address
 * space and nothing is allocated, mapped, or given a physical backing —
 * phys_base and backing_pages stay 0, so the region owns no frames and
 * mm_context_release_regions will not free any for it.  Use
 * mm_context_alloc_region for a region that needs backing.
 *
 * Returns 0 on success, -1 for a NULL ctx, a W+X user flag combination, or a
 * full region list. */
int mm_context_add_region(mm_context_t* ctx, uint64_t base, uint64_t size, uint32_t flags,
                          mem_region_type_t type) {
    if (!ctx) {
        return -1;
    }
    ksync_spinlock_lock(&ctx->regions_lock);
    int rc = mm_context_add_region_slot(ctx, base, size, flags, type) ? 0 : -1;
    ksync_spinlock_unlock(&ctx->regions_lock);
    return rc;
}

/* Copies the FIRST region of the given type into *out_region by value, so the
 * snapshot does not track later changes and cannot be used to mutate the
 * region.  Returns 0 on a hit, -1 for a NULL argument or no region of that type.
 * A type can occur many times in one context; this returns whichever
 * the list yields first. */
int mm_context_region_for_type(mm_context_t* ctx, mem_region_type_t type,
                               mem_region_t* out_region) {
    if (!ctx || !out_region) {
        return -1;
    }
    int rc = -1;
    ksync_spinlock_lock(&ctx->regions_lock);
    list_iter_t it;
    mem_region_t* region = (mem_region_t*)list_first(&ctx->regions, &it);
    while (region) {
        if (region->type == type) {
            *out_region = *region;
            rc = 0;
            break;
        }
        region = (mem_region_t*)list_next(&it);
    }
    ksync_spinlock_unlock(&ctx->regions_lock);
    return rc;
}

/* Copies the region at a zero-based iteration position into *out_region.  The
 * position is the list's current traversal order, not a stable handle: adding or
 * removing any region can renumber the rest, so an enumeration must not be
 * interleaved with mutation.  Returns 0 on a hit, -1 for a NULL argument or an
 * index past the end. */
int mm_context_region_at(mm_context_t* ctx, uint32_t index, mem_region_t* out_region) {
    uint32_t current = 0;
    list_iter_t it;
    mem_region_t* region = 0;
    if (!ctx || !out_region) {
        return -1;
    }
    int rc = -1;
    ksync_spinlock_lock(&ctx->regions_lock);
    region = (mem_region_t*)list_first(&ctx->regions, &it);
    while (region) {
        if (current == index) {
            *out_region = *region;
            rc = 0;
            break;
        }
        current++;
        region = (mem_region_t*)list_next(&it);
    }
    ksync_spinlock_unlock(&ctx->regions_lock);
    return rc;
}
/* The region containing `addr`, or 0. The caller holds ctx->regions_lock for as
 * long as it uses the result. */
static mem_region_t* mm_find_region_for_addr(mm_context_t* ctx, uint64_t addr) {
    if (!ctx) {
        return 0;
    }
    list_iter_t it;
    mem_region_t* region = (mem_region_t*)list_first(&ctx->regions, &it);
    while (region) {
        uint64_t end = region->base + region->size;
        if (addr >= region->base && addr < end) {
            return region;
        }
        region = (mem_region_t*)list_next(&it);
    }
    return 0;
}

static int mm_region_flags_valid(uint32_t flags) {
    if ((flags & MEM_REGION_FLAG_USER) && (flags & MEM_REGION_FLAG_WRITE) &&
        (flags & MEM_REGION_FLAG_EXEC)) {
        return 0;
    }
    return 1;
}

static uint64_t mm_page_align_up(uint64_t size) {
    if (size == 0) {
        return 0;
    }
    return (size + PAGE_SIZE - 1ULL) & ~(PAGE_SIZE - 1ULL);
}

/* Appends a region; the caller holds ctx->regions_lock. */
static mem_region_t* mm_context_add_region_slot(mm_context_t* ctx, uint64_t base, uint64_t size,
                                                uint32_t flags, mem_region_type_t type) {
    mem_region_t* region = 0;
    if (!ctx || !mm_region_flags_valid(flags)) {
        return 0;
    }
    region = (mem_region_t*)list_alloc(&ctx->regions);
    if (!region) {
        return 0;
    }
    memset(region, 0, sizeof(*region));
    region->base = base;
    region->phys_base = 0;
    region->size = size;
    region->flags = flags;
    region->type = type;
    ctx->region_count++;
    return region;
}

static void mm_context_release_regions(mm_context_t* ctx) {
    list_iter_t it;
    mem_region_t* region = 0;
    if (!ctx) {
        return;
    }
    ksync_spinlock_lock(&ctx->regions_lock);
    region = (mem_region_t*)list_first(&ctx->regions, &it);
    while (region) {
        if (region->flags & MEM_REGION_FLAG_ANON) {
            mm_anon_region_free_locked(ctx, region, 0);
        }
        if (region->phys_base != 0 && region->size != 0) {
            if (!(region->flags & MEM_REGION_FLAG_PHYS_EXTERNAL) && region->backing_pages != 0) {
                /* Free only the owned backing (backing_pages), which for a
                 * WASM_LINEAR region under the slot model is the original
                 * placeholder — NOT region->size, which tracks the (grown)
                 * guest VA extent whose real backing the linmem slot owns. */
                pfa_free_pages(region->phys_base, region->backing_pages);
            }
        }
        region = (mem_region_t*)list_next(&it);
    }
    list_destroy(&ctx->regions);
    ctx->region_count = 0;
    ksync_spinlock_unlock(&ctx->regions_lock);
}

/* The frame backing the page at `page_base` in `region`: its contiguous
 * backing, phys_base + (page VA - region->base).  0 for a region without
 * backing -- phys_base 0, as mm_context_add_region leaves it -- which a caller
 * must refuse rather than map: the arithmetic would hand the process physical
 * page 0 onwards. */
static uint64_t mm_region_backing_page(const mem_region_t* region, uint64_t page_base) {
    if (region->phys_base == 0) {
        return 0;
    }
    return region->phys_base + (page_base - region->base);
}

/* Pages one unmap-and-free step of mm_anon_region_free_locked handles: one
 * cross-CPU invalidation covers that many pages. */
#define MM_ANON_FREE_BATCH 32u

/* Gives the untouched page at page_base of the MEM_REGION_FLAG_ANON `region` a
 * zeroed frame of its own, maps it and records the page in
 * region->anon_pages; the caller holds ctx->regions_lock and found no
 * translation for the page.  The frame is zeroed before it is mapped: it may
 * have held another process's data, and paging_map_4k_in_root orders the
 * zeroing before the translation that exposes it.
 *
 * The frame is taken before the record.  A touch that finds no free frame
 * therefore asks kmem for nothing: with no frame the record could only come
 * from kmem's early arena, which has no reclaim, and a process retrying the
 * touch would use the arena up (kmem.c).
 *
 * Returns 0, or -1 when no frame is free, the record cannot be allocated or the
 * mapping fails; the frame and the record are released again then. */
static int mm_anon_page_map_locked(mm_context_t* ctx, mem_region_t* region, uint64_t page_base) {
    uint64_t frame = pfa_alloc_pages(1);
    if (!frame) {
        return -1;
    }
    uint64_t* record = (uint64_t*)list_alloc(&region->anon_pages);
    if (!record) {
        pfa_free_pages(frame, 1);
        return -1;
    }
    memset(mm_frame_ptr(frame), 0, PAGE_SIZE);
    if (paging_map_4k_in_root(ctx->root_table, page_base, frame, region->flags) < 0) {
        (void)list_remove(&region->anon_pages, record);
        pfa_free_pages(frame, 1);
        return -1;
    }
    *record = page_base;
    return 0;
}

/* Frees the frame of every touched page of the MEM_REGION_FLAG_ANON `region`
 * and drops its record of them.  The pages come from region->anon_pages, so
 * the cost is proportional to the pages that were touched, not to the size of
 * the reservation: one translation per touched page and one
 * paging_unmap_pages_in_root per MM_ANON_FREE_BATCH of them.  With `unmap`
 * non-zero each batch is unmapped and invalidated on every CPU before its
 * frames are freed; with `unmap` zero the address space is being destroyed and
 * no CPU runs in it.  The caller holds ctx->regions_lock. */
static void mm_anon_region_free_locked(mm_context_t* ctx, mem_region_t* region, int unmap) {
    uint64_t pages[MM_ANON_FREE_BATCH];
    uint64_t frames[MM_ANON_FREE_BATCH];
    uint32_t held = 0;
    list_iter_t it;
    uint64_t* record = ctx->root_table != 0 ? (uint64_t*)list_first(&region->anon_pages, &it) : 0;
    while (record) {
        uint64_t frame = paging_virt_to_phys_in_root(ctx->root_table, *record);
        if (frame != 0) {
            pages[held] = *record;
            frames[held] = frame & ~(PAGE_SIZE - 1ULL);
            held++;
        }
        record = (uint64_t*)list_next(&it);
        if (held == MM_ANON_FREE_BATCH || (!record && held != 0)) {
            if (unmap) {
                (void)paging_unmap_pages_in_root(ctx->root_table, pages, held);
            }
            for (uint32_t i = 0; i < held; ++i) {
                pfa_free_pages(frames[i], 1);
            }
            held = 0;
        }
    }
    list_destroy(&region->anon_pages);
}

/* Demand-maps every page of [user_addr, user_addr + size) that has no
 * translation yet, from its region's contiguous backing or, for an anonymous
 * region, with a fresh zeroed frame; the caller holds
 * ctx->regions_lock.  Each page's region must carry USER and READ, and WRITE
 * when needed_flags asks for it.  Returns 0 once the range is mapped, -1 for an
 * address in no region, a region without those flags, a region without
 * backing, or an anonymous page that could not get a frame (no free frame, no
 * record for it, or a failed mapping); mm_user_page_pin_locked turns the -1
 * into a packed code. */
static int mm_ensure_user_range_mapped_locked(mm_context_t* ctx, uint64_t user_addr, uint64_t size,
                                              uint32_t needed_flags) {
    if (ctx->root_table == 0 || user_addr == 0 || size == 0) {
        return -1;
    }
    uint64_t end = user_addr + size;
    if (end < user_addr) {
        return -1;
    }
    uint64_t cur = user_addr;
    while (cur < end) {
        mem_region_t* region = mm_find_region_for_addr(ctx, cur);
        if (!region) {
            return -1;
        }
        if (!(region->flags & MEM_REGION_FLAG_USER) || !(region->flags & MEM_REGION_FLAG_READ) ||
            ((needed_flags & MEM_REGION_FLAG_WRITE) && !(region->flags & MEM_REGION_FLAG_WRITE))) {
            return -1;
        }
        uint64_t page_base = cur & ~(PAGE_SIZE - 1ULL);
        /* Idempotent: leave any page that is already mapped alone.  For a
         * WASM_LINEAR region under the unified linmem model the live backing is
         * the scattered linmem slot (and any overlay physical frames), not the
         * region's contiguous placeholder phys_base; remapping to the
         * placeholder here would silently detach the interpreter's window from
         * its real pages.  Only genuinely unmapped pages fall back to the
         * placeholder (lazy backing for stack/heap/IPC regions). */
        if (paging_virt_to_phys_in_root(ctx->root_table, page_base) != 0) {
            cur = page_base + PAGE_SIZE;
            continue;
        }
        if (region->flags & MEM_REGION_FLAG_ANON) {
            if (mm_anon_page_map_locked(ctx, region, page_base) != 0) {
                return -1;
            }
            cur = page_base + PAGE_SIZE;
            continue;
        }
        uint64_t phys_page = mm_region_backing_page(region, page_base);
        if (!phys_page ||
            paging_map_4k_in_root(ctx->root_table, page_base, phys_page, region->flags) < 0) {
            return -1;
        }
        cur = page_base + PAGE_SIZE;
    }
    return 0;
}

/* Permission check for a user virtual range, answering 0 for PERMITTED and -1
 * for refused — inverted relative to a boolean predicate, so read the polarity
 * carefully.
 *
 * user_addr is a virtual address in the target context, never a physical or
 * higher-half address.  The whole range must lie within regions that carry
 * MEM_REGION_FLAG_USER and every bit set in needed_flags; a range spanning
 * several regions is checked region by region, and a gap between them is
 * refused.  A zero context_id (the kernel context), a zero address, a zero size,
 * a context without an address space, and an address+size that wraps are all
 * refused.
 *
 * This is a check against the REGION table, not the page tables: it says the
 * access is allowed, not that the pages are currently mapped.  It maps nothing;
 * it walks the regions under the context's regions_lock. */
int mm_user_range_permitted(uint32_t context_id, uint64_t user_addr, uint64_t size,
                            uint32_t needed_flags) {
    if (context_id == 0 || user_addr == 0 || size == 0) {
        return -1;
    }

    mm_context_t* ctx = mm_context_get(context_id);
    if (!ctx || ctx->root_table == 0) {
        return -1;
    }

    uint64_t end = user_addr + size;
    if (end < user_addr) {
        return -1;
    }

    ksync_spinlock_lock(&ctx->regions_lock);
    int rc = mm_range_permitted_locked(ctx, user_addr, end, needed_flags);
    ksync_spinlock_unlock(&ctx->regions_lock);
    return rc;
}

/* mm_user_range_permitted's region walk over [cur, end); the caller holds
 * ctx->regions_lock. */
static int mm_range_permitted_locked(mm_context_t* ctx, uint64_t cur, uint64_t end,
                                     uint32_t needed_flags) {
    while (cur < end) {
        mem_region_t* region = mm_find_region_for_addr(ctx, cur);
        if (!region) {
            return -1;
        }
        if (!(region->flags & MEM_REGION_FLAG_USER)) {
            return -1;
        }
        if ((needed_flags & MEM_REGION_FLAG_READ) && !(region->flags & MEM_REGION_FLAG_READ)) {
            return -1;
        }
        if ((needed_flags & MEM_REGION_FLAG_WRITE) && !(region->flags & MEM_REGION_FLAG_WRITE)) {
            return -1;
        }
        if ((needed_flags & MEM_REGION_FLAG_EXEC) && !(region->flags & MEM_REGION_FLAG_EXEC)) {
            return -1;
        }

        uint64_t page_base = cur & ~(PAGE_SIZE - 1ULL);
        cur = page_base + PAGE_SIZE;
    }

    return 0;
}

/* Demand-maps the page containing `addr` from the region table, turning a
 * not-present fault inside a declared region into a mapping.
 *
 * addr is the faulting virtual address in context_id's address space and
 * error_code is the x86 page-fault error code pushed by the CPU.  A fault whose
 * PRESENT bit is set is a protection violation, not a missing page, and is
 * refused so the caller reports it; the U/S, W/R and I/D bits are checked
 * against the region's flags, so a ring-3 fault on a supervisor region, a write
 * to a read-only region and an instruction fetch from a non-EXEC region are all
 * refused too.
 *
 * The frame installed is region->phys_base + (page VA - region->base), i.e. the
 * region's contiguous backing, and nothing is allocated for it; a fault in a
 * region without backing (phys_base 0) is refused rather than resolved to
 * physical page 0 onwards.  The exception is a MEM_REGION_FLAG_ANON region,
 * whose page gets a zeroed frame of its own here; with no free frame the fault
 * is refused.
 *
 * Returns 0 once the page is mapped, writing the page-aligned VA to
 * *out_mapped_base when it is non-NULL, and -1 when the fault is not one this
 * function may resolve.  Runs in the fault handler; holds the context's
 * regions_lock from the region lookup through the mapping. */
int mm_handle_page_fault(uint32_t context_id, uint64_t addr, uint32_t access,
                         uint64_t* out_mapped_base) {
    mm_context_t* ctx = mm_context_get(context_id);
    if (!ctx) {
        return -1;
    }

    if (access & MM_FAULT_PRESENT) {
        return -1;
    }

    /* Held from the lookup through the mapping: the page installed is computed
     * from one binding of the region, never from one binding's bounds and
     * another's backing, and never from a backing a rebind has already freed. */
    ksync_spinlock_lock(&ctx->regions_lock);
    int rc = mm_fault_map_locked(ctx, addr, access);
    ksync_spinlock_unlock(&ctx->regions_lock);
    if (rc < 0) {
        return -1;
    }
    if (out_mapped_base) {
        *out_mapped_base = addr & ~(PAGE_SIZE - 1ULL);
    }
    return 0;
}

/* mm_handle_page_fault's lookup and mapping; the caller holds ctx->regions_lock.
 * Returns 0 once the page is mapped, -1 otherwise. */
static int mm_fault_map_locked(mm_context_t* ctx, uint64_t addr, uint32_t access) {
    mem_region_t* region = mm_find_region_for_addr(ctx, addr);
    if (!region) {
        return -1;
    }
    if ((access & MM_FAULT_USER) && !(region->flags & MEM_REGION_FLAG_USER)) {
        return -1;
    }

    if ((access & MM_FAULT_WRITE) && !(region->flags & MEM_REGION_FLAG_WRITE)) {
        return -1;
    }
    if ((access & MM_FAULT_EXEC) && !(region->flags & MEM_REGION_FLAG_EXEC)) {
        return -1;
    }

    uint64_t page_base = addr & ~(PAGE_SIZE - 1ULL);
    if (region->flags & MEM_REGION_FLAG_ANON) {
        /* Two threads can fault on one untouched page; the second finds the
         * first one's frame and must not replace it. */
        if (paging_virt_to_phys_in_root(ctx->root_table, page_base) != 0) {
            return 0;
        }
        return mm_anon_page_map_locked(ctx, region, page_base);
    }
    /* A region carries a process-visible virtual base and a separate physical
     * backing base, so the faulting page resolves to phys_base + (VA offset into
     * the region) and is wired into the owning context's private root table. */
    uint64_t phys_page = mm_region_backing_page(region, page_base);
    if (!phys_page) {
        return -1;
    }
    return paging_map_4k_in_root(ctx->root_table, page_base, phys_page, region->flags) < 0 ? -1 : 0;
}

/* Allocates `pages` physically contiguous frames and records a region of the
 * given type over them at the type's fixed VA (which takes
 * the next slice of the rolling shared window).  Nothing is mapped; the pages
 * arrive through mm_handle_page_fault on first touch.
 *
 * The region OWNS these frames: backing_pages is set to `pages`, which is what
 * mm_context_release_regions later frees — exactly once, and independently of
 * region->size, which can grow past the backing under the linmem slot model.
 *
 * MEM_REGION_CODE has no fixed VA and is therefore always refused.  One region
 * per type is the implicit model; calling this twice for the same type creates
 * two regions at the same base.
 *
 * Returns 0 on success, -1 for a NULL ctx, a zero page count, frame exhaustion,
 * a type with no VA, or a full region list; the frames are released again on the
 * failure paths. */
int mm_context_alloc_region(mm_context_t* ctx, uint64_t pages, uint32_t flags,
                            mem_region_type_t type) {
    if (!ctx || pages == 0) {
        return -1;
    }
    uint64_t phys = pfa_alloc_pages(pages);
    if (!phys) {
        return -1;
    }
    uint64_t virt = mm_region_virtual_base(ctx, type, pages);
    if (!virt) {
        pfa_free_pages(phys, pages);
        return -1;
    }
    ksync_spinlock_lock(&ctx->regions_lock);
    mem_region_t* added = mm_context_add_region_slot(ctx, virt, pages * PAGE_SIZE, flags, type);
    if (added) {
        added->phys_base = phys;
        added->backing_pages = pages;
    }
    ksync_spinlock_unlock(&ctx->regions_lock);
    if (!added) {
        pfa_free_pages(phys, pages);
        return -1;
    }
    return 0;
}

/* The lowest page-aligned address in [window_base, window_end) where `bytes`
 * plus one trailing guard page overlap no region of ctx, or 0.  The caller
 * holds ctx->regions_lock. */
static uint64_t mm_window_find_gap_locked(mm_context_t* ctx, uint64_t window_base,
                                          uint64_t window_end, uint64_t bytes) {
    uint64_t candidate = window_base;
    for (;;) {
        uint64_t need_end = candidate + bytes + PAGE_SIZE;
        if (need_end < candidate || candidate + bytes > window_end) {
            return 0;
        }
        list_iter_t it;
        mem_region_t* region = (mem_region_t*)list_first(&ctx->regions, &it);
        uint64_t next = 0;
        while (region) {
            uint64_t region_end = mm_page_align_up(region->base + region->size);
            if (region->size != 0 && region->base < need_end && region_end > candidate) {
                /* Past this region and its own guard page. */
                next = region_end + PAGE_SIZE;
                break;
            }
            region = (mem_region_t*)list_next(&it);
        }
        if (next == 0) {
            return candidate;
        }
        if (next <= candidate) {
            return 0;
        }
        candidate = next;
    }
}

/* mm_user_region_place and mm_user_region_reserve: records a region of `pages`
 * pages at the lowest gap of the window.  phys_base and backing_pages are
 * stored as given; `flags` already carries PHYS_EXTERNAL or ANON. */
static int32_t mm_window_region_add(uint32_t context_id, uint64_t window_base, uint64_t window_size,
                                    uint64_t pages, uint64_t phys_base, uint64_t backing_pages,
                                    uint32_t flags, mem_region_type_t type, uint64_t* out_base) {
    if (context_id == 0 || pages == 0 || !out_base || window_base == 0 ||
        (window_base & (PAGE_SIZE - 1ULL)) != 0 || (window_size & (PAGE_SIZE - 1ULL)) != 0 ||
        window_base + window_size < window_base || pages > window_size / PAGE_SIZE ||
        !mm_region_flags_valid(flags)) {
        return WASMOS_INVAL;
    }
    mm_context_t* ctx = mm_context_get(context_id);
    if (!ctx || ctx->root_table == 0) {
        return WASMOS_INVAL;
    }
    int32_t rc = 0;
    ksync_spinlock_lock(&ctx->regions_lock);
    uint64_t base =
        mm_window_find_gap_locked(ctx, window_base, window_base + window_size, pages * PAGE_SIZE);
    if (base == 0) {
        rc = WASMOS_ERR_KERNEL_NO_WINDOW;
    } else {
        mem_region_t* added = mm_context_add_region_slot(ctx, base, pages * PAGE_SIZE, flags, type);
        if (!added) {
            rc = WASMOS_NOMEM;
        } else if ((flags & MEM_REGION_FLAG_ANON) &&
                   list_init(&added->anon_pages, (uint32_t)sizeof(uint64_t), LIST_IMPL_LINKED, 0) !=
                       0) {
            (void)list_remove(&ctx->regions, added);
            ctx->region_count--;
            rc = WASMOS_NOMEM;
        } else {
            added->phys_base = phys_base;
            added->backing_pages = backing_pages;
            *out_base = base;
        }
    }
    ksync_spinlock_unlock(&ctx->regions_lock);
    return rc;
}

/* Contract on the declaration in memory.h. */
int32_t mm_user_region_place(uint32_t context_id, uint64_t window_base, uint64_t window_size,
                             uint64_t pages, uint64_t phys_base, int owned, uint32_t flags,
                             mem_region_type_t type, uint64_t* out_base) {
    if (phys_base == 0 || (phys_base & (PAGE_SIZE - 1ULL)) != 0 || (flags & MEM_REGION_FLAG_ANON)) {
        return WASMOS_INVAL;
    }
    return mm_window_region_add(context_id,
                                window_base,
                                window_size,
                                pages,
                                phys_base,
                                owned ? pages : 0,
                                owned ? flags : (flags | MEM_REGION_FLAG_PHYS_EXTERNAL),
                                type,
                                out_base);
}

/* Contract on the declaration in memory.h. */
int32_t mm_user_region_place_at(uint32_t context_id, uint64_t base, uint64_t pages,
                                uint64_t phys_base, uint32_t flags, mem_region_type_t type) {
    if (context_id == 0 || base == 0 || pages == 0 || phys_base == 0 ||
        ((base | phys_base) & (PAGE_SIZE - 1ULL)) != 0 || pages > (~0ULL - base) / PAGE_SIZE ||
        (flags & (MEM_REGION_FLAG_ANON | MEM_REGION_FLAG_PHYS_EXTERNAL)) != 0 ||
        !mm_region_flags_valid(flags)) {
        return WASMOS_INVAL;
    }
    mm_context_t* ctx = mm_context_get(context_id);
    if (!ctx || ctx->root_table == 0) {
        return WASMOS_INVAL;
    }
    const uint64_t end = base + pages * PAGE_SIZE;
    int32_t rc = 0;
    ksync_spinlock_lock(&ctx->regions_lock);
    list_iter_t it;
    mem_region_t* region = (mem_region_t*)list_first(&ctx->regions, &it);
    while (region) {
        uint64_t region_end = mm_page_align_up(region->base + region->size);
        if (region->size != 0 && region->base < end && region_end > base) {
            rc = WASMOS_ERR_KERNEL_NO_WINDOW;
            break;
        }
        region = (mem_region_t*)list_next(&it);
    }
    if (rc == 0) {
        mem_region_t* added = mm_context_add_region_slot(ctx, base, pages * PAGE_SIZE, flags, type);
        if (!added) {
            rc = WASMOS_NOMEM;
        } else {
            added->phys_base = phys_base;
            added->backing_pages = pages;
        }
    }
    ksync_spinlock_unlock(&ctx->regions_lock);
    return rc;
}

/* Contract on the declaration in memory.h. */
int32_t mm_user_region_reserve(uint32_t context_id, uint64_t window_base, uint64_t window_size,
                               uint64_t pages, uint32_t flags, mem_region_type_t type,
                               uint64_t* out_base) {
    if (flags & MEM_REGION_FLAG_PHYS_EXTERNAL) {
        return WASMOS_INVAL;
    }
    return mm_window_region_add(context_id,
                                window_base,
                                window_size,
                                pages,
                                0,
                                0,
                                flags | MEM_REGION_FLAG_ANON,
                                type,
                                out_base);
}

/* Contract on the declaration in memory.h. */
int32_t mm_user_region_remove(uint32_t context_id, uint64_t base, uint64_t size) {
    if (context_id == 0 || base == 0 || size == 0) {
        return WASMOS_INVAL;
    }
    mm_context_t* ctx = mm_context_get(context_id);
    if (!ctx) {
        return WASMOS_INVAL;
    }
    const uint64_t bytes = mm_page_align_up(size);
    uint64_t free_phys = 0;
    uint64_t free_pages = 0;
    int32_t rc = WASMOS_NOENT;
    ksync_spinlock_lock(&ctx->regions_lock);
    list_iter_t it;
    mem_region_t* region = (mem_region_t*)list_first(&ctx->regions, &it);
    while (region) {
        if (region->base == base && mm_page_align_up(region->size) == bytes &&
            (region->flags & MEM_REGION_FLAG_USER)) {
            break;
        }
        region = (mem_region_t*)list_next(&it);
    }
    if (region) {
        /* Unmapped while the record still exists and the lock is held, so no
         * fault can map a page of the region back in behind the unmap.  Every
         * frame is freed only after its page is invalidated on every CPU. */
        if (region->flags & MEM_REGION_FLAG_ANON) {
            mm_anon_region_free_locked(ctx, region, 1);
        } else if (ctx->root_table != 0) {
            (void)paging_unmap_range_in_root(ctx->root_table, base, bytes);
        }
        if (region->phys_base != 0 && region->backing_pages != 0 &&
            !(region->flags & MEM_REGION_FLAG_PHYS_EXTERNAL)) {
            free_phys = region->phys_base;
            free_pages = region->backing_pages;
        }
        (void)list_remove(&ctx->regions, region);
        ctx->region_count--;
        rc = 0;
    }
    ksync_spinlock_unlock(&ctx->regions_lock);
    if (free_pages != 0) {
        pfa_free_pages(free_phys, free_pages);
    }
    return rc;
}

/* Repoints a context's WASM_LINEAR region at a different, physically CONTIGUOUS
 * backing — the runtime's own linear-memory allocation — leaving the region's
 * user VA unchanged.  mm_context_bind_wasm_linear_scattered is the counterpart
 * for backing that is not contiguous.
 *
 * phys_base is a page-aligned PHYSICAL address that the CALLER owns: the region
 * is marked MEM_REGION_FLAG_PHYS_EXTERNAL, so mm_context_release_regions will
 * not free it, and freeing it while the region still refers to it leaves the
 * guest mapped over reusable frames.
 *
 * Any previously owned (non-external) backing at a different address IS freed
 * here, so the previous owner must not free it again.  Every page of the old and
 * new extents is unmapped first, which drops mappings the guest had already
 * faulted in; they are re-established on the next fault.
 *
 * Rebinding to exactly the current external backing is a no-op returning 0.
 * Returns -1 for a zero context, a zero or misaligned phys_base, a zero size, an
 * unknown context, or a context with no WASM_LINEAR region. */
static int mm_rebind_wasm_linear_locked(mm_context_t* ctx, uint64_t phys_base, uint64_t size);

int mm_context_rebind_wasm_linear(uint32_t context_id, uint64_t phys_base, uint64_t size) {
    if (context_id == 0 || phys_base == 0 || size == 0 || (phys_base & (PAGE_SIZE - 1ULL)) != 0) {
        return -1;
    }
    mm_context_t* ctx = mm_context_get(context_id);
    if (!ctx) {
        return -1;
    }
    /* Held across the unmap, the free and the update, so no fault in between
     * maps the old backing or pairs the old bounds with the new backing. */
    ksync_spinlock_lock(&ctx->regions_lock);
    int rc = mm_rebind_wasm_linear_locked(ctx, phys_base, size);
    ksync_spinlock_unlock(&ctx->regions_lock);
    return rc;
}

/* mm_context_rebind_wasm_linear's body; the caller holds ctx->regions_lock. */
static int mm_rebind_wasm_linear_locked(mm_context_t* ctx, uint64_t phys_base, uint64_t size) {
    mem_region_t* region = 0;
    list_iter_t it;
    uint64_t old_phys = 0;
    uint64_t old_size = 0;
    uint32_t old_flags = 0;
    uint64_t unmap_bytes = 0;

    region = (mem_region_t*)list_first(&ctx->regions, &it);
    while (region) {
        if (region->type == MEM_REGION_WASM_LINEAR) {
            break;
        }
        region = (mem_region_t*)list_next(&it);
    }
    if (!region) {
        return -1;
    }

    old_phys = region->phys_base;
    old_size = region->size;
    old_flags = region->flags;
    if (old_phys == phys_base && old_size == size && (old_flags & MEM_REGION_FLAG_PHYS_EXTERNAL)) {
        return 0;
    }

    unmap_bytes = mm_page_align_up(old_size);
    if (mm_page_align_up(size) > unmap_bytes) {
        unmap_bytes = mm_page_align_up(size);
    }
    /* Gone from every CPU running this process before the old frames are
     * freed below. */
    (void)paging_unmap_range_in_root(ctx->root_table, region->base, unmap_bytes);

    if (old_phys != 0 && !(old_flags & MEM_REGION_FLAG_PHYS_EXTERNAL) && old_phys != phys_base) {
        uint64_t old_pages = (old_size + PAGE_SIZE - 1ULL) / PAGE_SIZE;
        if (old_pages != 0) {
            pfa_free_pages(old_phys, old_pages);
        }
    }

    region->phys_base = phys_base;
    region->size = size;
    region->flags |= MEM_REGION_FLAG_PHYS_EXTERNAL;
    return 0;
}

/* Bind the WASM_LINEAR user-region VA to a SCATTERED kernel backing (a
 * reserved-VA linmem slot, whose pages are not physically contiguous).  Maps
 * region page P of the range [from_page, to_page) to the frame backing
 * slot_va_base + P*PAGE_SIZE, so the user-region alias tracks the slot-VA view
 * page for page.  The single-phys_base mm_context_rebind_wasm_linear cannot
 * describe scattered backing, which is why both exist.
 * Returns 0 on success, -1 on a bad argument, a missing WASM_LINEAR region, an
 * unmapped slot page, or a failed mapping (internal status, not a packed code). */
static int mm_bind_wasm_linear_scattered_locked(mm_context_t* ctx, uint64_t slot_va_base,
                                                uint64_t from_page, uint64_t to_page);

int mm_context_bind_wasm_linear_scattered(uint32_t context_id, uint64_t slot_va_base,
                                          uint64_t from_page, uint64_t to_page) {
    if (context_id == 0 || slot_va_base == 0 || to_page <= from_page ||
        (slot_va_base & (PAGE_SIZE - 1ULL)) != 0) {
        return -1;
    }
    mm_context_t* ctx = mm_context_get(context_id);
    if (!ctx) {
        return -1;
    }
    ksync_spinlock_lock(&ctx->regions_lock);
    int rc = mm_bind_wasm_linear_scattered_locked(ctx, slot_va_base, from_page, to_page);
    ksync_spinlock_unlock(&ctx->regions_lock);
    return rc;
}

/* mm_context_bind_wasm_linear_scattered's body; the caller holds
 * ctx->regions_lock. */
static int mm_bind_wasm_linear_scattered_locked(mm_context_t* ctx, uint64_t slot_va_base,
                                                uint64_t from_page, uint64_t to_page) {
    mem_region_t* region = 0;
    list_iter_t it;
    uint64_t new_size = 0;

    region = (mem_region_t*)list_first(&ctx->regions, &it);
    while (region) {
        if (region->type == MEM_REGION_WASM_LINEAR) {
            break;
        }
        region = (mem_region_t*)list_next(&it);
    }
    if (!region) {
        return -1;
    }

    new_size = to_page * PAGE_SIZE;

    /* Point the WASM_LINEAR user-VA window at the linmem slot's scattered frames,
     * page for page (region page P -> slot frame P), for the [from_page, to_page)
     * tail only.  Binding just the freshly committed tail keeps a grow from
     * clobbering overlays (framebuffer / DMA / net ring) that earlier
     * hostcalls mapped over lower pages.  The slot OWNS these frames and frees
     * them via its own decommit at reap; this region must never free them.
     *
     * The region's original placeholder is deliberately NOT freed here, and the
     * region is NOT marked PHYS_EXTERNAL.  The placeholder (phys_base /
     * backing_pages) stays owned by the region and is freed exactly once by
     * mm_context_release_regions at teardown.  Freeing it here mid-life returns
     * its pages to the allocator, where a later linmem slot commit reuses them,
     * and the slot's decommit then double-frees them. */
    for (uint64_t p = from_page; p < to_page; ++p) {
        uint64_t off = p * PAGE_SIZE;
        uint64_t phys = paging_virt_to_phys(slot_va_base + off) & ~(PAGE_SIZE - 1ULL);
        if (phys == 0) {
            return -1;
        }
        (void)paging_unmap_4k_in_root(ctx->root_table, region->base + off);
        if (paging_map_4k_in_root(ctx->root_table,
                                  region->base + off,
                                  phys,
                                  MEM_REGION_FLAG_READ | MEM_REGION_FLAG_WRITE |
                                      MEM_REGION_FLAG_USER) != 0) {
            return -1;
        }
    }

    /* Grow the VA extent for bounds checks; backing_pages stays the placeholder
     * count so release frees only that, never the slot-owned live pages. */
    if (new_size > region->size) {
        region->size = new_size;
    }
    return 0;
}

/* The fixed user VA at which every context's WASM_LINEAR region starts.  A
 * compile-time constant shared by all contexts, so a guest linear-memory offset
 * converts to a user VA by adding it — but only in that context's address
 * space. */
uint64_t mm_user_wasm_linear_base(void) {
    return MM_USER_LINEAR_BASE;
}

static mm_context_t* mm_context_get_locked(uint32_t id) {
    if (id == g_root_ctx.id) {
        return &g_root_ctx;
    }
    list_iter_t it;
    mm_context_t* ctx = (mm_context_t*)list_first(&g_contexts, &it);
    while (ctx) {
        if (ctx->id == id) {
            return ctx;
        }
        ctx = (mm_context_t*)list_next(&it);
    }
    return 0;
}

/* Looks up a context by id, returning a pointer to the LIVE record rather than a
 * copy, so writes through it change the context.  Id 0 resolves to the static
 * root context.  Returns 0 when no context has that id.
 *
 * The lock is released before returning, so the pointer is only as stable as the
 * caller's own guarantee that the context is not concurrently destroyed;
 * mm_context_destroy invalidates it.  The list grows by whole chunks and does
 * not relocate existing entries, so an unrelated context being created does not
 * move it. */
mm_context_t* mm_context_get(uint32_t id) {
    ksync_spinlock_lock(&g_contexts_lock);
    mm_context_t* ctx = mm_context_get_locked(id);
    ksync_spinlock_unlock(&g_contexts_lock);
    return ctx;
}

/* Creates a context with its own address space and the standard user regions —
 * 64 KiB of WASM_LINEAR, 8 KiB of stack, 16 KiB of heap, all USER|READ|WRITE —
 * and verifies the resulting root against the shared-kernel layout before
 * publishing it.
 *
 * Returns the live context, or 0 when the id is already taken, the list is full,
 * an address space or region cannot be created, or the root fails verification.
 * Every failure after the first step unwinds fully: regions released, address
 * space destroyed, list entry removed.
 *
 * Id 0 is special-cased to the static root context and is returned as an
 * existing context rather than refused as a duplicate.  Holds g_contexts_lock
 * for the whole construction, so it must not be called from anything already
 * holding it. */
mm_context_t* mm_context_create(uint32_t id) {
    ksync_spinlock_lock(&g_contexts_lock);
    if (id == g_root_ctx.id) {
        ksync_spinlock_unlock(&g_contexts_lock);
        return &g_root_ctx;
    }
    if (mm_context_get_locked(id)) {
        ksync_spinlock_unlock(&g_contexts_lock);
        return 0;
    }
    mm_context_t* ctx = (mm_context_t*)list_alloc(&g_contexts);
    if (!ctx) {
        ksync_spinlock_unlock(&g_contexts_lock);
        return 0;
    }
    if (mm_context_init(ctx, id) != 0) {
        (void)list_remove(&g_contexts, ctx);
        ksync_spinlock_unlock(&g_contexts_lock);
        return 0;
    }
    if (paging_create_address_space(&ctx->root_table) != 0) {
        list_destroy(&ctx->regions);
        (void)list_remove(&g_contexts, ctx);
        ksync_spinlock_unlock(&g_contexts_lock);
        return 0;
    }
    /* wasm3 instantiates modules with one wasm page (64 KiB) of initial linear
     * memory.  The user-VA mirror region must cover that whole range, otherwise
     * host calls that reconcile the user view (wasm_copy_*_user_sync_views)
     * reject pointers whose offset lands above the region — e.g. a service whose
     * stack sits high in linear memory failing svc_register.  16 * 4 KiB frames
     * == 64 KiB, matching the wasm3 initial memory (and the root context). */
    if (mm_context_alloc_region(ctx,
                                16,
                                MEM_REGION_FLAG_READ | MEM_REGION_FLAG_WRITE | MEM_REGION_FLAG_USER,
                                MEM_REGION_WASM_LINEAR) != 0) {
        mm_context_release_regions(ctx);
        paging_destroy_address_space(ctx->root_table);
        (void)list_remove(&g_contexts, ctx);
        ksync_spinlock_unlock(&g_contexts_lock);
        return 0;
    }
    if (mm_context_alloc_region(ctx,
                                2,
                                MEM_REGION_FLAG_READ | MEM_REGION_FLAG_WRITE | MEM_REGION_FLAG_USER,
                                MEM_REGION_STACK) != 0) {
        mm_context_release_regions(ctx);
        paging_destroy_address_space(ctx->root_table);
        (void)list_remove(&g_contexts, ctx);
        ksync_spinlock_unlock(&g_contexts_lock);
        return 0;
    }
    if (mm_context_alloc_region(ctx,
                                4,
                                MEM_REGION_FLAG_READ | MEM_REGION_FLAG_WRITE | MEM_REGION_FLAG_USER,
                                MEM_REGION_HEAP) != 0) {
        mm_context_release_regions(ctx);
        paging_destroy_address_space(ctx->root_table);
        (void)list_remove(&g_contexts, ctx);
        ksync_spinlock_unlock(&g_contexts_lock);
        return 0;
    }
    if (paging_verify_user_root(ctx->root_table, 1) != 0) {
        klog_write("[mm] verify user root failed\n");
        paging_dump_user_root_kernel_mappings(ctx->root_table);
        mm_context_release_regions(ctx);
        paging_destroy_address_space(ctx->root_table);
        (void)list_remove(&g_contexts, ctx);
        ksync_spinlock_unlock(&g_contexts_lock);
        return 0;
    }
    ksync_spinlock_unlock(&g_contexts_lock);
    return ctx;
}

/* Tears a context down: frees the frames its regions own, drops its shared-region
 * references, frees the page-table structure, and removes the list entry.  Any
 * mm_context_t* previously handed out for this id becomes dangling.
 *
 * The root context (id 0) is refused, since the kernel's own address space must
 * not be destroyed.  Returns 0 on success, -1 for id 0 and for an unknown id.
 *
 * It does not check whether a CPU is currently running on this root; the caller
 * must have switched away first.  Holds g_contexts_lock throughout. */
int mm_context_destroy(uint32_t id) {
    ksync_spinlock_lock(&g_contexts_lock);
    if (id == g_root_ctx.id || id == 0) {
        ksync_spinlock_unlock(&g_contexts_lock);
        return -1;
    }
    mm_context_t* ctx = mm_context_get_locked(id);
    if (!ctx) {
        ksync_spinlock_unlock(&g_contexts_lock);
        return -1;
    }
    mm_context_release_regions(ctx);
    paging_destroy_address_space(ctx->root_table);
    (void)list_remove(&g_contexts, ctx);
    ksync_spinlock_unlock(&g_contexts_lock);
    return 0;
}

/* Loads the context's root into the executing CPU's CR3, which flushes that
 * CPU's non-global TLB entries.  Returns 0 on success and -1 for an unknown
 * context or one without an address space (paging_switch_root itself only fails
 * on a zero root).  Affects this CPU only. */
int mm_context_activate(uint32_t id) {
    mm_context_t* ctx = mm_context_get(id);
    if (!ctx || ctx->root_table == 0) {
        return -1;
    }
    /* Scheduling flips CR3 between the kernel root context and the selected
     * process context. The kernel mappings stay shared; the private user slot
     * changes with the owning mm_context. */
    return paging_switch_root(ctx->root_table);
}

/* The context's root (paging.h: an opaque value naming the root frame), for
 * paging_switch_root or the paging_*_in_root family.  Returns 0 for an unknown context and for one
 * whose address space has not been created — the two are indistinguishable. */
uint64_t mm_context_root_table(uint32_t id) {
    mm_context_t* ctx = mm_context_get(id);
    if (!ctx) {
        return 0;
    }
    return ctx->root_table;
}

#ifdef WASMOS_MM_TEST_SEAMS
/* Supplied by the host test: backs the fake physical map with host memory. */
void* mm_test_phys_ptr(uint64_t phys);
#endif

/* Kernel pointer to the frame `frame`, which the caller holds a reference on. */
static uint8_t* mm_frame_ptr(uint64_t frame) {
#ifdef WASMOS_MM_TEST_SEAMS
    return (uint8_t*)mm_test_phys_ptr(frame);
#else
    return (uint8_t*)phys_to_virt(frame);
#endif
}

/* Pins the frame behind the user page containing `addr` for mm_user_access; the
 * caller holds ctx->regions_lock.  A page that is not mapped yet is demand-mapped
 * from its region's backing first, and the pin is tried once more.  Returns 0
 * with *out_frame holding one reference, or the packed code mm_user_access
 * reports. */
static int32_t mm_user_page_pin_locked(mm_context_t* ctx, uint64_t addr, uint32_t needed_flags,
                                       uint64_t* out_frame) {
    for (int mapped = 0;; mapped = 1) {
        switch (paging_pin_user_page_in_root(ctx->root_table, addr, needed_flags, out_frame)) {
        case PAGING_PIN_OK:
            return 0;
        case PAGING_PIN_DENIED:
            return WASMOS_ERR_KERNEL_BAD_POINTER;
        case PAGING_PIN_NOT_RAM:
            return WASMOS_ERR_KERNEL_USER_PAGE_UNAVAILABLE;
        case PAGING_PIN_UNMAPPED:
            break;
        }
        if (mapped) {
            /* Mapped a moment ago and gone again: an unmap by another thread
             * of the process won the race. */
            return WASMOS_ERR_KERNEL_USER_PAGE_UNAVAILABLE;
        }
        if (mm_ensure_user_range_mapped_locked(ctx, addr, 1, needed_flags) != 0) {
            /* Either the regions changed since the range was checked, or the
             * page has nothing to map: a region without backing, or an
             * anonymous page with no frame to be had. */
            return mm_range_permitted_locked(
                       ctx, addr, addr + 1, needed_flags | MEM_REGION_FLAG_READ) != 0
                       ? WASMOS_ERR_KERNEL_BAD_POINTER
                       : WASMOS_ERR_KERNEL_USER_PAGE_UNAVAILABLE;
        }
    }
}

/* The validated accessor for user memory (contract: memory.h).
 *
 * Order of work: the whole range is checked against the regions first, so a
 * refused range reaches no callback.  Then, page by page: regions_lock is taken,
 * the page is demand-mapped if needed and its frame pinned under the page-table
 * lock, regions_lock is dropped, the callback runs on the physmap pointer with no
 * mm lock held, and the reference is dropped.  One frame is held at a time, so
 * the range has no size limit.  The accessor allocates nothing for itself; a
 * page of an anonymous region that it is the first to touch -- on a read too --
 * gets its zeroed frame and its record here, as on a fault. */
int32_t mm_user_access(uint32_t context_id, uint64_t user_addr, uint64_t size,
                       uint32_t needed_flags, mm_user_access_fn fn, void* arg) {
    const uint32_t access_mask = MEM_REGION_FLAG_READ | MEM_REGION_FLAG_WRITE;
    if (context_id == 0 || user_addr == 0 || size == 0 || !fn ||
        (needed_flags & access_mask) == 0 || (needed_flags & ~access_mask) != 0) {
        return WASMOS_ERR_KERNEL_BAD_POINTER;
    }
    mm_context_t* ctx = mm_context_get(context_id);
    if (!ctx || ctx->root_table == 0) {
        return WASMOS_ERR_KERNEL_BAD_POINTER;
    }
    uint64_t end = user_addr + size;
    if (end < user_addr) {
        return WASMOS_ERR_KERNEL_BAD_POINTER;
    }

    ksync_spinlock_lock(&ctx->regions_lock);
    int permitted =
        mm_range_permitted_locked(ctx, user_addr, end, needed_flags | MEM_REGION_FLAG_READ);
    ksync_spinlock_unlock(&ctx->regions_lock);
    if (permitted != 0) {
        trace_do(klog_printf("[mm-user] refused ctx=%u addr=%016llx size=%016llx flags=%x\n",
                             context_id,
                             (unsigned long long)user_addr,
                             (unsigned long long)size,
                             needed_flags));
        return WASMOS_ERR_KERNEL_BAD_POINTER;
    }

    uint64_t cur = user_addr;
    while (cur < end) {
        uint64_t page_end = (cur & ~(PAGE_SIZE - 1ULL)) + PAGE_SIZE;
        /* page_end is 0 for the last page of the address space. */
        uint64_t len = (page_end != 0 && page_end < end ? page_end : end) - cur;
        uint64_t frame = 0;

        ksync_spinlock_lock(&ctx->regions_lock);
        int32_t rc = mm_user_page_pin_locked(ctx, cur, needed_flags, &frame);
        ksync_spinlock_unlock(&ctx->regions_lock);
        if (rc != 0) {
            trace_do(klog_printf("[mm-user] page ctx=%u addr=%016llx flags=%x rc=%d\n",
                                 context_id,
                                 (unsigned long long)cur,
                                 needed_flags,
                                 (int)rc));
            return rc;
        }

        rc = fn(arg, mm_frame_ptr(frame) + (cur & (PAGE_SIZE - 1ULL)), cur - user_addr, len);
        pfa_free_pages(frame, 1);
        if (rc != 0) {
            return rc;
        }
        cur += len;
    }
    return 0;
}

/* memmove: the kernel buffer may be the physmap alias of the frame `piece`
 * lies in (memory.h). */
static int32_t mm_user_read_piece(void* arg, void* piece, uint64_t offset, uint64_t len) {
    memmove((uint8_t*)arg + offset, piece, (size_t)len);
    return 0;
}

int32_t mm_user_read(uint32_t context_id, void* dst, uint64_t user_src, uint64_t size) {
    if (!dst) {
        return WASMOS_ERR_KERNEL_BAD_POINTER;
    }
    return mm_user_access(
        context_id, user_src, size, MEM_REGION_FLAG_READ, mm_user_read_piece, dst);
}

typedef struct {
    const uint8_t* src;
} mm_user_write_args_t;

static int32_t mm_user_write_piece(void* arg, void* piece, uint64_t offset, uint64_t len) {
    memmove(piece, ((const mm_user_write_args_t*)arg)->src + offset, (size_t)len);
    return 0;
}

int32_t mm_user_write(uint32_t context_id, uint64_t user_dst, const void* src, uint64_t size) {
    if (!src) {
        return WASMOS_ERR_KERNEL_BAD_POINTER;
    }
    mm_user_write_args_t args = {.src = (const uint8_t*)src};
    return mm_user_access(
        context_id, user_dst, size, MEM_REGION_FLAG_WRITE, mm_user_write_piece, &args);
}

/* Overlays an arbitrary PHYSICAL range onto a window of a context's WASM_LINEAR
 * region — the mechanism behind zero-copy device and shared-buffer views into
 * guest linear memory.
 *
 * virt is a user virtual address, phys a physical base, and all three of virt,
 * phys and size must be 4 KiB aligned.  [virt, virt+size) must lie entirely
 * inside the context's WASM_LINEAR region; nothing outside that region can be
 * targeted.  W+X user flags are refused.
 *
 * Each page is unmapped and then mapped to the new frame, so the guest's
 * previous view of that page is replaced.  Neither the old nor the new frames
 * are allocated or freed here: the caller owns `phys`, and the region's own
 * placeholder backing stays owned by the region.  Removing the overlay means
 * remapping, not unmapping, since the region's page-fault path would otherwise
 * restore the placeholder frame.
 *
 * Returns 0 once every page is mapped and -1 on a bad argument, an unknown
 * context, a missing or too-small WASM_LINEAR region, or a mapping failure —
 * after which the overlay is applied only up to the failing page. */
int mm_context_map_physical(uint32_t context_id, uint64_t virt, uint64_t phys, uint64_t size,
                            uint32_t flags) {
    if (context_id == 0 || virt == 0 || phys == 0 || size == 0) {
        return -1;
    }
    if ((virt & 0xFFFULL) != 0 || (phys & 0xFFFULL) != 0 || (size & 0xFFFULL) != 0) {
        return -1;
    }
    if (!mm_region_flags_valid(flags)) {
        return -1;
    }

    mm_context_t* ctx = mm_context_get(context_id);
    if (!ctx || ctx->root_table == 0) {
        return -1;
    }

    mem_region_t linear = {0};
    if (mm_context_region_for_type(ctx, MEM_REGION_WASM_LINEAR, &linear) != 0) {
        return -1;
    }

    uint64_t region_end = linear.base + linear.size;
    if (virt < linear.base || virt + size > region_end) {
        return -1;
    }

    uint64_t pages = size / PAGE_SIZE;
    if (pages == 0) {
        return -1;
    }

    uint64_t current_virt = virt;
    uint64_t current_phys = phys;
    for (uint64_t i = 0; i < pages; ++i) {
        (void)paging_unmap_4k_in_root(ctx->root_table, current_virt);
        int map_rc = paging_map_4k_in_root(ctx->root_table, current_virt, current_phys, flags);
        if (map_rc != 0) {
            return -1;
        }
        current_virt += PAGE_SIZE;
        current_phys += PAGE_SIZE;
    }
    return 0;
}

int mm_physmap_set_exec(uint64_t phys, uint64_t pages, int exec) {
    if (pages == 0 || phys + pages * PAGE_SIZE > KERNEL_PHYSMAP_BYTES) {
        return -1;
    }
    uint64_t flags = MEM_REGION_FLAG_READ | MEM_REGION_FLAG_WRITE;
    if (exec) {
        flags |= MEM_REGION_FLAG_EXEC;
    }
    for (uint64_t i = 0; i < pages; ++i) {
        uint64_t page_phys = phys + i * PAGE_SIZE;
        if (paging_map_4k((uint64_t)(uintptr_t)phys_to_virt(page_phys), page_phys, flags) != 0) {
            return -1;
        }
    }
    return 0;
}
