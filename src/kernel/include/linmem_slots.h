/* linmem_slots.h - Reserved-VA, lazy-commit linear-memory slot allocator.
 *
 * Backs a WASM module's linear memory in a dedicated kernel higher-half VA slot
 * (the paging.h WARP_LINMEM_* window): the VA is reserved once, and scattered
 * physical pages are committed on demand as the block grows, so the base is
 * pinned for the module's lifetime and never relocates.  The window is the
 * kernel half's top-level entries [256, 510) (vm_layout.h); its tables are
 * shared by every address space (aarch64: TTBR1; x86_64: copied into a root as
 * a walk or fault meets them, paging.c), so a slot VA is dereferenceable from
 * any CR3 without a switch, and the mapping is SUPERVISOR-only (unreachable
 * from ring 3).  The pool's own state grows with the slots held, so allocation
 * failure is its only refusal.
 *
 * The non-relocating linear-memory mechanism behind the WARP kernel shim
 * (warp/shim.cpp).  Callers layer their own per-block header and per-process
 * bookkeeping on top; this primitive only owns the slot pool and the
 * map/zero/unmap of scattered pages. */
#ifndef WASMOS_LINMEM_SLOTS_H
#define WASMOS_LINMEM_SLOTS_H

#include <stdint.h>

#include "arch/vm_layout.h"

#ifdef __cplusplus
extern "C" {
#endif

#define LINMEM_SLOT_NONE 0xFFFFFFFFu

/* Number of slots the VA window holds.  The pool's state grows on demand, so
 * this bounds slot indices, not memory: concurrent holders are limited by the
 * memory their pages need long before the window. */
uint32_t linmem_slot_count(void);

/* Cap the slots linmem_slot_alloc hands out to indices below `limit` (clamped to
 * the pool size); returns the limit in effect.  Slots already reserved above it
 * stay valid until released.  Set from the boot command line (linmem.slots=N),
 * which is how a test exhausts the pool without running dozens of apps. */
uint32_t linmem_slot_set_limit(uint32_t limit);

/* Slots currently reserved, the limit linmem_slot_alloc stops at, and the pool
 * size.  A snapshot taken under the pool lock; any argument may be NULL. */
void linmem_slot_stats(uint32_t* used, uint32_t* limit, uint32_t* total);

/* Reserve the lowest free slot index, or -1 when the limit is reached or the
 * pool's state cannot grow (allocation failure).  Slots are recycled by
 * linmem_slot_release. */
int linmem_slot_alloc(void);

/* Return a reserved slot to the pool.  Does NOT unmap pages; call
 * linmem_slot_decommit first if any were committed. */
void linmem_slot_release(uint32_t slot);

/* Kernel VA base of a slot index. */
uint64_t linmem_slot_va(uint32_t slot);

/* Commit (map + zero) scattered physical pages into slot-VA pages [from,to);
 * a page already mapped keeps its frame.  SUPERVISOR-only mapping.  Returns 0 on
 * success, or -1 if a frame could not be allocated or mapped (pages already
 * committed earlier in this call stay mapped; the caller treats a partial
 * failure as fatal for the slot). */
int linmem_slot_commit(uint64_t va_base, uint64_t from_page, uint64_t to_page);

/* Map the committed frames of another slot's pages, starting at src_from_page,
 * into pages [from,to) of the slot at dst_va_base: one linear memory seen
 * through the slots of several WARP instances (a dylink.0 link set,
 * docs/architecture/41-dynamic-libraries.md).  Each alias grants the access its
 * source page grants, so a page the source maps read-only is aliased read-only
 * (paging_virt_to_phys_access); a page already aliased to the same frame keeps
 * its frame and reference and takes the source page's access.  Each alias
 * holds a reference of
 * its own on a frame the allocator handed out (pfa_page_in_use), so the frame
 * stays allocated while the alias maps it, whatever the source slot does with
 * it; a firmware frame is aliased without one.  Returns 0, or -1 when a source
 * page is not committed or a destination page holds another frame. */
int linmem_slot_alias(uint64_t dst_va_base, uint64_t from_page, uint64_t to_page,
                      uint64_t src_va_base, uint64_t src_from_page);

/* Re-point alias page `page` of the slot at va_base at frame `phys` (0 unmaps
 * it), read-only unless `writable`, in the CURRENT root, taking the alias's
 * reference on the new frame.  The old translation is gone from every CPU when
 * it returns.  Returns the frame the page held, its reference still held, so a
 * caller that also maps it elsewhere (a ring-3 window) drops that mapping first
 * and then the reference with linmem_slot_alias_put; 0 when the page held none
 * or already held `phys` with that access.  The same frame with the other
 * access is mapped anew and returned like another frame, so the caller's put
 * leaves its reference count as it was.  A mapping that fails leaves the page
 * unmapped. */
uint64_t linmem_slot_alias_set(uint64_t va_base, uint64_t page, uint64_t phys, int writable);

/* Drop the reference linmem_slot_alias_set returned with a frame (nothing for a
 * frame the allocator does not own, or 0). */
void linmem_slot_alias_put(uint64_t phys);

/* Unmap pages [from,to) of a slot on every CPU and drop the references their
 * aliases hold: how a slot drops what linmem_slot_alias and
 * linmem_slot_alias_set mapped.  Frames the slot holds no reference on are not
 * freed. */
void linmem_slot_unmap(uint64_t va_base, uint64_t from_page, uint64_t to_page);

/* Walk-unmap and free `pages` committed pages starting at va_base. */
void linmem_slot_decommit(uint64_t va_base, uint64_t pages);

/* True when va lies inside the slot VA window (any slot, allocated or not).
 * Pure arithmetic on the layout, so usable from the fault path. */
static inline int linmem_slot_contains(uint64_t va) {
    return (va >= WARP_LINMEM_VA_BASE && va - WARP_LINMEM_VA_BASE < WARP_LINMEM_VA_BYTES) ? 1 : 0;
}
/* The slot whose VA range holds `va`: 0 and *out_slot (when non-NULL) for an
 * address inside the window, allocated or not; -1 outside it. */
static inline int linmem_slot_of(uint64_t va, uint32_t* out_slot) {
    if (!linmem_slot_contains(va)) {
        return -1;
    }
    if (out_slot) {
        *out_slot = (uint32_t)((va - WARP_LINMEM_VA_BASE) / WARP_LINMEM_VA_STRIDE);
    }
    return 0;
}

/* Tag a slot with the pid whose linear memory it backs, for fault reporting.
 * Pass 0 to clear. */
void linmem_slot_set_owner(uint32_t slot, uint32_t pid);

/* Classify a faulting address against the slot window, for the #PF reporter.
 * Returns 0 and fills the outputs when `va` lies inside the window, else -1.
 * reserved=0 means the slot was released while this VA was still in use;
 * reserved=1 with present=0 means the page was never committed or was
 * decommitted; present=1 means the mapping exists (stale TLB). */
int linmem_slot_fault_info(uint64_t va, uint32_t* out_slot, uint32_t* out_owner_pid,
                           uint64_t* out_slot_offset, int* out_reserved, int* out_present);

#ifdef __cplusplus
}
#endif

#endif /* WASMOS_LINMEM_SLOTS_H */