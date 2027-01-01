/* physmem.h - Physical page frame allocator (PFA).
 * Two structures, not a bitmap: a sorted list of FREE 4 KB extents that
 * allocation carves from and freeing merges back into, and a per-frame
 * reference count that catches double frees and lets several owners hold the
 * same frame.  Both derive from the UEFI memory map.  All returned addresses
 * are 4 KB-aligned physical frames. */
#ifndef WASMOS_PHYSMEM_H
#define WASMOS_PHYSMEM_H

#include <stdint.h>
#include "boot.h"

/* Initialize the PFA from the UEFI memory map provided at boot. */
void pfa_init(const boot_info_t* boot_info);

/* Allocate a contiguous run of `pages` physical pages.  Returns the physical
 * base address, or 0 on failure. */
uint64_t pfa_alloc_pages(uint64_t pages);

/* pfa_alloc_pages, with every byte of the run set to zero through the physmap
 * before it is returned: a caller may rely on the frames reading as zeros,
 * whether they held the poison pattern, a previous owner's bytes from before
 * poisoning was enabled, or firmware contents. Call only once paging_init has
 * built the physmap. Returns 0 for a zero page count or when no run fits. */
uint64_t pfa_alloc_pages_zeroed(uint64_t pages);

/* Like pfa_alloc_pages but constrains the allocation below max_addr (e.g. for DMA
 * that requires addresses below 4 GB). */
uint64_t pfa_alloc_pages_below(uint64_t pages, uint64_t max_addr);

/* Allocate a contiguous run of pages with physical base >= min_addr.
 * Used to keep WARP linear memory above the low buffer zone so that WARP's
 * ensureLinearSize zero-fill cannot alias active buffer pages. */
uint64_t pfa_alloc_pages_above(uint64_t pages, uint64_t min_addr);

/* Allocate a contiguous run of pages lying wholly inside [min_addr, max_addr):
 * min_addr rounds up and max_addr down to a page boundary.  For memory that must
 * stay out of a low zone AND below a hardware limit.  Returns 0 for a zero page
 * count or when no free run fits. */
uint64_t pfa_alloc_pages_between(uint64_t pages, uint64_t min_addr, uint64_t max_addr);

/* Drop one reference on each of `pages` frames starting at base. A frame
 * rejoins the free pool only when its count reaches zero, so a frame that was
 * pinned needs as many frees as it has references; once poisoning is enabled it
 * is filled with the poison pattern first. Freeing a frame whose count is
 * already zero is a violation (double free): it panics in kernel context and
 * otherwise quarantines the frame, kills the process (frame_violation.h) and
 * ends the call, leaving the frames after it alone. Freeing a quarantined
 * frame does nothing. */
void pfa_free_pages(uint64_t base, uint64_t pages);

/* Take one additional reference on each of `pages` frames starting at base, so
 * a second owner's free does not release the frame while the first still uses
 * it. The frames must already be allocated: pinning a free frame, or a frame
 * already holding 254 references, is a violation handled as in
 * pfa_free_pages. Pinning a quarantined frame does nothing. Frames outside the
 * tracked refcount window are silently skipped. */
void pfa_pin_pages(uint64_t base, uint64_t pages);

/* Take one additional reference on the frame holding `phys` if it can carry
 * one, deciding and counting in one critical section: 1 when the reference was
 * taken (released with pfa_free_pages), 0 when it was not -- the frame is
 * outside the tracked range (device memory, firmware RAM the allocator never
 * owned), free, quarantined, or already holds 254 references. A refusal is an
 * answer, never a violation: nothing is quarantined, killed or logged. It is
 * the pin for a caller that names a frame it found in a page table on behalf
 * of somebody else's pointer and cannot vouch for; an owner taking a second
 * reference on its own frame uses pfa_pin_pages, where the same conditions are
 * bugs. Safe with a page-table lock held (docs/LOCK_HIERARCHY.md). */
int pfa_try_pin_page(uint64_t phys);

/* 1 when the frame holding `phys` is one the allocator handed out and still
 * counts references on (tracked, refcount non-zero), else 0: a frame outside the
 * tracked range, a free frame, and a firmware or device frame the allocator never
 * owned. A mapping that names a frame it did not allocate takes a reference
 * (pfa_pin_pages) only when this is 1, and drops one only on a frame it took one
 * on. The answer and a later pin are two critical sections: a caller that
 * cannot rule out a concurrent free or a full count between them uses
 * pfa_try_pin_page. */
int pfa_page_in_use(uint64_t phys);

/* Starts poisoning: from now on a frame whose last reference drops is filled
 * with PFA_POISON_PATTERN before it rejoins the free pool, and an allocation
 * checks that pattern in every frame it hands out. A frame found changed was
 * written after it was freed: it is quarantined -- never handed out or freed
 * again -- with one log line, and the allocation takes another frame. Called
 * once paging_init has built the physmap, through which the frames are
 * reached; frames freed before that hold no pattern and are not checked. */
void pfa_poison_enable(void);

/* Moves the allocator's own tables -- the refcount array with its poison
 * bitmap, the free-extent table and the RAM-run table pfa_range_overlaps_ram
 * answers from -- from the bootstrap window pfa_init reached them through
 * (KERNEL_BOOTSTRAP_WINDOW_BYTES, arch/vm_layout.h) to the physmap.
 * paging_init calls it right after it loads the kernel's tables, which no
 * longer map the bootstrap window, before the next allocation. */
void pfa_tables_to_physmap(void);

/* Frames quarantined since boot: written after free, or named in a violation
 * by a process. */
uint64_t pfa_quarantined_pages(void);

/* The 8-byte pattern a free frame is filled with, repeated. */
#define PFA_POISON_PATTERN 0xF4EEF4EEDEADF4EEULL

/* Calls fn(base, bytes, ctx) for every run of RAM in boot_info's memory map
 * that the physmap maps (physmap.h): system-memory types only, adjacent
 * descriptors of such types merged, in map order. Reads the map through its
 * physical pointer, so it runs before paging_init replaces the boot identity
 * map. Returns 0, -1 for a missing map, or the first non-zero value fn
 * returns, which stops the walk. */
int pfa_for_each_physmap_range(const boot_info_t* boot_info,
                               int (*fn)(uint64_t base, uint64_t bytes, void* ctx), void* ctx);

/* Total usable physical bytes reported by the UEFI memory map at boot. */
uint64_t pfa_total_bytes(void);

/* Current free physical bytes (sum of all free ranges under lock). */
uint64_t pfa_free_bytes(void);

/* Non-zero if [base, base+length) overlaps any run of the UEFI memory map the
 * physmap maps as RAM (pfa_for_each_physmap_range): every system-memory type,
 * loader, runtime-services, ACPI and persistent memory included, over the whole
 * map. Device MMIO never does, so this is the predicate that keeps device
 * mappings (kernel_device_map, device windows) and a bus driver's MMIO access
 * (mmio_write32) off system memory. Fails closed: a wrapped range and an
 * unparsed map report an overlap, because in neither case is "no overlap
 * found" knowable. */
int pfa_range_overlaps_ram(uint64_t base, uint64_t length);

/* Non-zero if every byte of [base, base+length) lies inside one extent the UEFI
 * memory map reported as firmware ACPI memory (EfiACPIReclaimMemory or
 * EfiACPIMemoryNVS; adjacent extents count as one). Such memory is never RAM the
 * allocator owns and never device MMIO, which is what lets wasmos_phys_map map it
 * into a guest. Fails closed: a zero length or a wrapped range reports 0. */
int pfa_range_is_firmware_table(uint64_t base, uint64_t length);

#endif
