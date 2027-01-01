/* paging.h - page-table management: map, unmap, walk, and root switch.
 *
 * The interface is architecture-neutral: mapping flags are MEM_REGION_FLAG_*
 * (memory.h), never raw page-table bits, and a root table is an opaque value
 * that names a root frame (paging_root_frame). On x86_64 the value is the
 * frame's physical address; on aarch64 it is the TTBR0 value, the frame plus
 * the root's ASID in bits 55:48. Callers compare roots for equality and pass
 * them back, and never treat one as an address. The implementation is per architecture
 * (arch/x86_64/paging.c, arch/aarch64/paging.c), and the descriptions below name the x86_64
 * structures -- PML4 slots, CR3, INVLPG -- where the contract depends on them.
 * aarch64 uses the same four-level slot geometry: a root is a TTBR0 table
 * (slot 0 low identity, slot 1 user), and PML4[511] is the TTBR1 table every
 * address space shares, so nothing of it is copied or verified per root. The
 * kernel virtual layout constants come from arch/vm_layout.h. */
#ifndef WASMOS_PAGING_H
#define WASMOS_PAGING_H

#include <stdint.h>
#include "arch/vm_layout.h"
#include "boot.h"

/* Build the kernel root page table and load it (CR3, or TTBR0 and TTBR1),
 * replacing entry.S's bootstrap tables.  Maps the kernel image alone at
 * KERNEL_HIGHER_HALF_BASE, by section (.text read-only and executable, .rodata
 * read-only, .data/.bss read/write, linker.ld), the physmap of every RAM run in
 * boot_info's memory map (physmap.h), and keeps a low identity map in the
 * kernel root only, so early code that still writes through low physical
 * addresses keeps working.  Moves the frame allocator's tables off the
 * bootstrap window right after the switch (pfa_tables_to_physmap).  Returns 0
 * on success, -1 if the memory map is missing or any page-table frame could
 * not be allocated.  Call once, after pfa_init and before any other paging
 * entry point; the kernel root's table frames are never freed. */
int paging_init(const boot_info_t* boot_info);

/* Value of KERNEL_HIGHER_HALF_BASE, for callers that convert physical addresses to the
 * kernel alias without including this header's constants. */
uint64_t paging_get_higher_half_base(void);

/* Physical address of the root frame `root_table` names. */
uint64_t paging_root_frame(uint64_t root_table);

/* Physical address of the kernel root PML4 established by paging_init, or 0 before it.
 * This is the root idle/kernel threads run on, not necessarily the live CR3. */
uint64_t paging_get_root_table(void);

/* Physical root-table address read straight out of this CPU's CR3.  Under SMP this is
 * the only trustworthy "current root": the global mirror maintained by
 * paging_switch_root is last-writer-wins across all CPUs. */
uint64_t paging_get_current_root_table(void);

/* Load root_table (a physical PML4 address) into CR3 and update the global mirror.
 * Returns 0 on success and -1 when root_table is 0; no other validation is performed,
 * so the caller owns the guarantee that the root maps the code that follows the switch.
 * Implemented naked so no prologue/spill straddles the CR3 write. */
int paging_switch_root(uint64_t root_table);

/* Allocate a fresh PML4 for a new process and seed it with only the shared kernel
 * mappings: PML4[511] is copied from the kernel root, PML4[0] is left empty at the
 * current IDENTITY_PD_COUNT baseline, and PML4[1] (the user slot) stays private and
 * empty.  On success writes the new root's physical address to *out_root_table and
 * returns 0.  Returns -1 on a NULL out_root_table, before paging_init, on allocation
 * failure, or when the freshly built root fails paging_verify_user_root; the partially
 * built root is freed in that case.  The caller owns the returned root and releases it
 * with paging_destroy_address_space. */
int paging_create_address_space(uint64_t* out_root_table);

/* Free the page-table structures of a user root: the PDPT/PD/PT frames below the user
 * slot PML4[1], a private low PDPT in PML4[0], and the root frame itself.  Leaf data
 * frames are deliberately left alone — region and shared-memory ownership frees those,
 * so calling this before mm_context_destroy leaks the mapped pages rather than double-
 * freeing them.  A 0 root_table and the kernel root are ignored. */
void paging_destroy_address_space(uint64_t root_table);

/* Deep-copy the kernel root's low identity mapping (PML4[0] and every PDPT/PD/PT below
 * it) into root_table, giving that address space a private, writable copy of the
 * identity window.  Large-page PD entries are shared by value; 4 KiB tables are
 * duplicated.  Returns 0 on success, -1 when root_table is 0, when the kernel root has
 * no low slot, or on allocation failure.  Any previous PML4[0] of root_table is
 * overwritten without being freed. */
int paging_clone_low_slot_in_root(uint64_t root_table);

/* Map one 4 KiB page: virt -> phys, in the address space rooted at the physical address
 * root_table, allocating missing PDPT/PD/PT levels and exploding a covering 2 MiB large
 * page into 4 KiB entries when needed.  `flags` is a MEM_REGION_FLAG_* mask (memory.h),
 * not raw PTE bits: WRITE sets the writable bit, EXEC clears NX, USER sets the user bit.
 * Both addresses are truncated to 4 KiB granularity.  Refuses (returns -1) when the USER
 * flag disagrees with the slot — user VAs (PML4[1]) require it and every other VA
 * forbids it, which is what keeps the kernel higher-half alias out of ring-3 reach — and
 * when a user mapping asks for WRITE and EXEC together (W^X).  Remapping an already
 * present PTE is allowed and replaces it in place; the old translation is then gone
 * from every CPU on return (paging_invalidate_range_all).  Mapping an absent page
 * invalidates on the calling CPU only, which suffices: no CPU caches an absent
 * translation.
 * Returns 0 on success, -1 on a 0 root_table, a rejected flag combination, or a failed
 * table allocation. */
int paging_map_4k_in_root(uint64_t root_table, uint64_t virt, uint64_t phys, uint64_t flags);

/* Clear the PTE for one 4 KiB page in root_table and invalidate it on EVERY CPU: on
 * return no CPU can reach the old frame through this VA, so the caller may free it.
 * A covering 2 MiB large page is first exploded into 4 KiB entries so only the
 * requested page is removed.  Does not free the physical frame that was mapped.
 * Returns 0 on success, -1 when root_table is 0, when any level is absent, or when the
 * large-page split fails. */
int paging_unmap_4k_in_root(uint64_t root_table, uint64_t virt);

/* paging_unmap_4k_in_root over every page of [virt, virt + len), with one cross-CPU
 * invalidation for the whole range rather than one per page.  Pages that are not
 * mapped are skipped.  Returns the number of pages unmapped, or -1 for a 0
 * root_table. */
int paging_unmap_range_in_root(uint64_t root_table, uint64_t virt, uint64_t len);

/* paging_unmap_4k_in_root for each of the `count` page addresses in `virts`,
 * which need not be adjacent or ordered: every page's translation is
 * invalidated on every CPU before the call returns, so no CPU can reach any of
 * the old frames through these VAs.  The cost is proportional to `count`,
 * whatever the distance between the pages.  How the invalidations are issued
 * is the architecture's: x86_64 sends one shootdown covering the span from the
 * lowest to the highest page, which drops the whole TLB of every CPU when the
 * span is long; aarch64 broadcasts one TLBI per page.  Pages that are not mapped are skipped.
 * Returns the number of pages unmapped, or -1 for a 0 root_table or a NULL virts. */
int paging_unmap_pages_in_root(uint64_t root_table, const uint64_t* virts, uint32_t count);

/* The present 4 KiB leaves of root_table in [*cursor, end), lowest address
 * first: writes up to `max` of them, page address to virts[i] and the frame the
 * leaf names to frames[i], returns how many it wrote, and moves *cursor past
 * the last page it looked at, so the next call carries on from there.  *cursor
 * is truncated to 4 KiB.  Once the range is exhausted *cursor is `end`; a
 * *cursor at or above `end` is set to `end` and nothing is walked.
 *
 * One call does a bounded amount of work: it stops after `max` leaves or after
 * PAGING_COLLECT_STEP_BUDGET steps (an entry looked at in a table above the
 * leaves, or a leaf entry read), whichever comes first.  A call may therefore
 * return 0 with *cursor still below `end` -- the budget ran out over absent
 * entries or empty tables -- and a caller that wants every leaf of the range
 * loops while *cursor < end, not while the call returns leaves.
 *
 * The walk descends only into present tables: an absent entry at any level
 * skips the whole span below it, so the total cost is proportional to the
 * tables present in the range -- the ones holding mapped pages and any empty
 * ones a range keeps after its pages were unmapped (no unmap frees a table) --
 * and not to the number of pages the range spans.  A large-page or block leaf
 * is neither descended into nor reported.  Nothing is changed and nothing is
 * freed; each call runs under the page-table lock, so a caller may hold any
 * lock taken before it (memory.c's region lock) and must free the frames it
 * gets after the call, unmapping them first (paging_unmap_pages_in_root) while
 * the address space is live.  Only the lower half of the address space, the
 * root's own tables, is walked: a range reaching above KERNEL_LOW_ALIAS_LIMIT
 * ends there.  Returns 0 for a NULL cursor, and 0 with *cursor = end for a 0
 * root_table or a NULL virts or frames. */
uint32_t paging_collect_4k_in_root(uint64_t root_table, uint64_t* cursor, uint64_t end,
                                   uint64_t* virts, uint64_t* frames, uint32_t max);

/* Steps one paging_collect_4k_in_root call takes at most: with the
 * page-table lock held and interrupts masked, a call over 4 GiB of empty
 * page tables returns after this many instead of reading a million entries. */
#define PAGING_COLLECT_STEP_BUDGET 1024u

/* The first address of the next (1 << shift)-byte span after the one holding
 * `va`, or `end` when that is not below `end` or the step wraps past the top of
 * the address space.  The page-table walks step over an absent entry with it. */
static inline uint64_t paging_span_next(uint64_t va, uint32_t shift, uint64_t end) {
    uint64_t next = (va | ((1ULL << shift) - 1ULL)) + 1ULL;
    return (next <= va || next > end) ? end : next;
}

/* An architecture's walk (arch/<arch>/paging_leaf.h): the present 4 KiB leaves
 * of the tree rooted at the table frame root_frame in [*cursor, end), at most
 * `max` of them and at most `budget` steps, as paging_collect_4k_in_root
 * describes; `table` turns a table frame's physical address into a pointer to
 * its 512 entries. */
typedef uint32_t (*paging_collect_walk_fn)(volatile uint64_t* (*table)(uint64_t phys),
                                           uint64_t root_frame, uint64_t* cursor, uint64_t end,
                                           uint64_t* virts, uint64_t* frames, uint32_t max,
                                           uint32_t budget);

/* paging_collect_4k_in_root around an architecture's walk, for a non-zero
 * root and non-NULL arguments: clamps the range to the lower half, runs `walk`
 * with PAGING_COLLECT_STEP_BUDGET, and leaves *cursor at `end` once the
 * clamped range is exhausted, or when it started at or above it.  The caller
 * holds the page-table lock. */
static inline uint32_t paging_collect_4k_run(paging_collect_walk_fn walk,
                                             volatile uint64_t* (*table)(uint64_t phys),
                                             uint64_t root_frame, uint64_t* cursor, uint64_t end,
                                             uint64_t* virts, uint64_t* frames, uint32_t max) {
    uint64_t limit = end < KERNEL_LOW_ALIAS_LIMIT ? end : KERNEL_LOW_ALIAS_LIMIT;
    uint32_t n = 0;
    if ((*cursor & ~0xFFFULL) < limit) {
        n = walk(table, root_frame, cursor, limit, virts, frames, max, PAGING_COLLECT_STEP_BUDGET);
    }
    if (*cursor >= limit) {
        *cursor = end;
    }
    return n;
}

/* Remove the low identity mapping (PML4[0]) from a user root, the last step before that
 * address space runs ring-3 code with no identity window.  Reloads CR3 when root_table
 * is the live root, and frees the low PDPT frame unless it is the one the kernel root
 * uses.  Returns the result of the user-root verification (0 = still well-formed), or
 * -1 for a 0 root_table or the kernel root, which is never stripped.  Frees only the
 * PDPT frame — the PD/PT frames below it are leaked if the low slot was a private
 * clone. */
int paging_strip_low_slot_in_root(uint64_t root_table);

/* paging_map_4k_in_root / paging_unmap_4k_in_root against this CPU's live CR3. */
int paging_map_4k(uint64_t virt, uint64_t phys, uint64_t flags);
int paging_unmap_4k(uint64_t virt);

/* Invalidate the TLB entry covering `virt` on the calling CPU (INVLPG).  Needed after
 * writing a PTE by hand; the map/unmap helpers already do it for the page they touch. */
void paging_invalidate(uint64_t virt);

/* Invalidate every page of [virt, virt + len) on EVERY CPU, and return only once
 * no CPU can still use a translation of the range it cached before the call.
 * The unmap and remap helpers above already call it; it is required after
 * removing or changing a PTE by hand.  Adding a mapping where none was present
 * needs only paging_invalidate.
 *
 * The caller has already written the page tables. Callable with spinlocks held
 * and interrupts masked, never from an NMI or other exception handler. len is
 * rounded out to whole pages; len 0 does nothing. During a panic it
 * invalidates on the calling CPU only and returns. */
void paging_invalidate_range_all(uint64_t virt, uint64_t len);

/* Make `len` bytes of instructions just written at `addr` through a data
 * mapping visible to instruction fetch, before any CPU executes them. Callers
 * are code loaders (WARP JIT and AOT). A no-op on x86_64, where instruction
 * fetch is coherent with data writes; an architecture with split, non-coherent
 * caches cleans the data cache and invalidates the instruction cache here. */
void paging_sync_instruction_cache(const void* addr, uint64_t len);

/* Read-only page-table walk: physical address backing `virt` (root_table 0 =
 * current root), including in-page offset, or 0 if unmapped.  Handles large
 * pages.  Used to recover scattered phys from a dedicated-VA linmem pointer. */
uint64_t paging_virt_to_phys_in_root(uint64_t root_table, uint64_t virt);

/* Outcome of paging_pin_user_page_in_root. */
typedef enum {
    PAGING_PIN_OK = 0,   /* *out_frame holds one reference taken for the caller */
    PAGING_PIN_UNMAPPED, /* the page has no translation in the root */
    PAGING_PIN_DENIED,   /* not a user-slot address, or the leaf entry lacks user access or,
                          * for MEM_REGION_FLAG_WRITE, write access */
    PAGING_PIN_NOT_RAM   /* the leaf names a frame that takes no reference
                          * (pfa_try_pin_page): device memory, firmware RAM the frame
                          * allocator never handed out, or a frame whose count is full */
} paging_pin_result_t;

/* Resolve the user page containing `virt` in root_table and take one reference on
 * the frame behind it (pfa_try_pin_page), as one step with respect to every map and
 * unmap of that root: the walk and the pin run under the page-table lock.  An
 * owner unmaps a page before it frees the frame (paging_unmap_4k_in_root), so a
 * frame pinned here is live, and stays allocated until the caller drops the
 * reference with pfa_free_pages(*out_frame, 1), whatever happens to the mapping in
 * between.  That is what lets kernel code touch the frame through the physmap
 * (physmap.h) without running on the root.
 *
 * needed_flags is a MEM_REGION_FLAG_READ / MEM_REGION_FLAG_WRITE mask; the leaf
 * entry itself must grant the access to user mode, so a page mapped read-only
 * inside a writable region is refused for WRITE.  *out_frame is the page-aligned
 * physical address and is written only for PAGING_PIN_OK.  Never blocks; takes
 * the page-table lock and, beneath it, the frame allocator's. */
paging_pin_result_t paging_pin_user_page_in_root(uint64_t root_table, uint64_t virt,
                                                 uint32_t needed_flags, uint64_t* out_frame);

/* paging_virt_to_phys_in_root against this CPU's live CR3.  0 means "not mapped", which
 * is indistinguishable from a legitimate mapping of physical frame 0. */
uint64_t paging_virt_to_phys(uint64_t virt);

/* paging_virt_to_phys, also answering the access the translation grants, from one
 * walk: *out_access is MEM_REGION_FLAG_READ, with MEM_REGION_FLAG_WRITE when a store
 * through `virt` is permitted (x86_64: the R/W bit of every entry of the walk, with
 * CR0.WP set; AArch64: AP[2] clear in the leaf, the kernel sets no APTable
 * restriction), and 0 when `virt` is not mapped.  A linear-memory alias copies a
 * page's access with it (linmem_slot_alias). */
uint64_t paging_virt_to_phys_access(uint64_t virt, uint32_t* out_access);

/* After a translation fault at `virt` on this CPU's live root: wait out a remap
 * of a live page that another CPU has in progress -- aarch64 replaces a valid
 * leaf entry break-before-make, so it is invalid for a moment -- and answer 1
 * when `virt` is mapped now, in which case the faulting access is simply
 * retried; 0 otherwise. x86_64 replaces a live entry in place and answers 0. */
int paging_fault_retry_after_remap(uint64_t virt);

/* After a kernel not-present fault at `virt` on this CPU's live root: when
 * `virt` lies in the linear-memory window (vm_layout.h) and the live root lacks
 * the window entry the kernel root has made there, copy it and answer 1, so
 * the faulting access is retried; 0 otherwise. Lock-free, so it is safe from
 * the fault path. x86_64 only has work here: a user root copies the window's
 * entries, made in the kernel root as slots are first used. aarch64's TTBR1
 * tables are shared by every address space and it answers 0. */
int paging_sync_linmem_window(uint64_t virt);

/* Check that a user root still has the shape paging_create_address_space produced:
 * PML4[511] identical to the kernel root's, no present PML4 slot other than 0, 1, 511
 * and the linear-memory window's (each absent or identical to the kernel root's),
 * exactly the kernel and MMIO slots present in the shared higher-half PDPT, and no low
 * PDPT entry beyond IDENTITY_PD_COUNT.  Returns 0 when the root is well-formed and -1 otherwise;
 * a non-zero log_failures prints the first offending entry.  Read-only. */
int paging_verify_user_root(uint64_t root_table, int log_failures);

/* paging_verify_user_root plus the requirement that PML4[0] is absent — the state a
 * root must be in before it runs ring-3 code.  Returns 0 when both hold, -1 otherwise. */
int paging_verify_user_root_no_low_slot(uint64_t root_table, int log_failures);

/* Print PML4[0], PML4[1], PML4[511] and every present entry of the shared higher-half
 * PDPT of root_table through klog.  Diagnostic only; a 0 root_table is ignored. */
void paging_dump_user_root_kernel_mappings(uint64_t root_table);

#endif
