/* memory.h - Virtual memory management: per-process address spaces and shared regions.
 *
 * Each process owns an mm_context_t that groups a PML4 root table with a list of
 * typed virtual memory regions.  Physical frames come from the physmem free-list
 * allocator (physmem.h) and are mapped by paging.c.
 *
 * Shared regions allow two processes to see the same physical pages at different
 * virtual addresses — used for DMA buffers and the framebuffer. */
#ifndef WASMOS_MEMORY_H
#define WASMOS_MEMORY_H

#include <stdint.h>
#include "boot.h"
#include "list.h"
#include "sync/spinlock.h"

/* TODO: legacy guard constant, enforced nowhere -- the context list grows on
 * demand and has no cap (docs/architecture/06-memory-management.md). Either
 * enforce it in mm_context_create or delete it. */
#define MM_MAX_CONTEXTS 128

/* Physical address boundary between the low buffer zone and the WARP linear-memory zone.
 * Transfer-buffer backing is allocated below this limit (pfa_alloc_pages_below).
 * Linear memory pages, under either backend, are allocated at or above this limit
 * (pfa_alloc_pages_above; linmem_slot_commit for slot-backed linear memory).
 * This prevents WARP's ensureLinearSize zero-fill from aliasing active buffer pages
 * through their physmap alias (physmap.h). */
#define WASMOS_BUFFER_PHYS_LIMIT (64ULL * 1024ULL * 1024ULL) /* 64 MiB */

/* Semantic purpose of a mapped virtual region; controls page-table flags at fault time. */
typedef enum {
    MEM_REGION_WASM_LINEAR = 0, /* WASM linear memory (both runtime backends) */
    MEM_REGION_IPC,             /* IPC message buffers */
    MEM_REGION_DEVICE,          /* MMIO device memory (not cached) */
    MEM_REGION_STACK,           /* ring-3 or kernel thread stack */
    MEM_REGION_HEAP,            /* general kernel/user heap */
    MEM_REGION_CODE             /* executable code segments */
} mem_region_type_t;

/* Region permission bits.  The same mask is what paging_map_4k_in_root consumes as its
 * `flags` argument, so these — not raw x86 PTE bits — are the currency of every mapping
 * call in this tree.  WRITE sets the PTE writable bit, EXEC clears NX, and USER sets the
 * user bit; the combination USER|WRITE|EXEC is refused (W^X) by both
 * mm_context_add_region and paging_map_4k_in_root. */
#define MEM_REGION_FLAG_READ (1u << 0)
#define MEM_REGION_FLAG_WRITE (1u << 1)
#define MEM_REGION_FLAG_EXEC (1u << 2)
/* Region is intended to be user-accessible once ring3 mappings are active. */
#define MEM_REGION_FLAG_USER (1u << 3)
/* Device memory: uncached and strongly ordered, for device registers. Every
 * read and write reaches the device in program order. x86_64 encodes it as
 * PCD|PWT (UC under the default PAT); an arm64 port as a Device-nGnRE
 * attribute. */
#define MEM_REGION_FLAG_DEVICE (1u << 4)
/* Anonymous memory: the region records no backing (phys_base 0).  A page gets
 * its own zeroed frame at first touch -- a fault, or an mm_user_access that
 * reaches it -- and the page table is the only record of that frame.
 * mm_user_region_remove and mm_context_destroy free the frames of the pages
 * that were touched.  Set by mm_user_region_reserve only. */
#define MEM_REGION_FLAG_ANON (1u << 30)
/* Physical backing is owned by another subsystem and must not be freed by
 * mm_context_destroy(). Set by mm_context_rebind_wasm_linear once the
 * placeholder region has been rebound to a runtime-owned allocation. */
#define MEM_REGION_FLAG_PHYS_EXTERNAL (1u << 31)

/* What a page fault was, as an MM_FAULT_* mask: whether a translation existed and the
 * access the faulting instruction made.  The architecture's exception handler decodes it
 * from its fault syndrome (x86_64: the #PF error code); nothing above that layer sees
 * the raw syndrome. */
#define MM_FAULT_PRESENT (1u << 0) /* a translation existed: a protection violation */
#define MM_FAULT_WRITE (1u << 1)   /* the access was a write */
#define MM_FAULT_USER (1u << 2)    /* the access came from user mode */
#define MM_FAULT_EXEC (1u << 3)    /* the access was an instruction fetch */

/* IPC message types for the kernel memory-fault service.  A request packs the faulting
 * address into arg0 (low 32 bits) and arg1 (high 32 bits), the MM_FAULT_* access mask
 * into arg2 and the faulting context id into arg3; the reply carries the handler status
 * in arg0 and the mapped page base split across arg1/arg2 the same way. */
typedef enum { IPC_MEM_FAULT = 0x1000, IPC_MEM_FAULT_REPLY = 0x1001 } memory_ipc_type_t;

/* A contiguous virtual address range with associated type and permissions.
 * phys_base is the backing physical frame (only valid for non-demand-paged regions). */
typedef struct {
    uint64_t base;      /* first virtual address of the region, in the owning context */
    uint64_t phys_base; /* physical base of the contiguous backing; 0 = no backing recorded */
    uint64_t size;      /* virtual extent in bytes; grows for WASM_LINEAR as the guest grows */
    /* Owned physical backing size (pages) freed at teardown.  Usually size/PAGE,
     * but decoupled for WASM_LINEAR under the slot model: the region's VA `size`
     * grows with the guest's linear memory, while the freeable backing stays the
     * original placeholder (the real backing is the linmem slot, freed by its
     * own owner).  0 = nothing to free here. */
    uint64_t backing_pages;
    uint32_t flags; /* MEM_REGION_FLAG_* mask */
    mem_region_type_t type;
    /* MEM_REGION_FLAG_ANON only: the page-aligned address (uint64_t) of every
     * page of the region that has a frame, one element per page, in no order.
     * A page is in the list exactly while the page table maps it, so removal
     * and teardown visit the touched pages and nothing else.  Uninitialised
     * (zero) for every other region. */
    list_t anon_pages;
} mem_region_t;

/* Per-process memory context.  root_table is the physical address of the PML4.
 */
typedef struct {
    uint32_t id;           /* context id; 0 is the kernel/root context */
    uint64_t root_table;   /* physical address of this context's PML4; 0 = not built yet */
    uint32_t region_count; /* number of entries in `regions` */
    list_t regions;        /* mem_region_t list, owned by the context */
    /* Serialises `regions` and `region_count`. A thread of the process can
     * fault on one CPU while another grows or rebinds its memory on another,
     * so every walk and every change holds it; the fault and rebind paths keep
     * holding it across the page-table update, which makes a rebind atomic
     * with respect to a fault. Leaf lock: nothing that takes another
     * mm lock is called under it (paging takes its own). */
    ksync_spinlock_t regions_lock;
} mm_context_t;

/* Initialize the memory manager from UEFI memory map in boot_info.  Brings up the PFA
 * and paging, then builds context 0 (the kernel/root context) with a default set of
 * supervisor regions.  Retains `boot_info` by pointer for the lifetime of the kernel,
 * so the caller must keep that structure alive.  Failures are logged, not reported. */
void mm_init(const boot_info_t* boot_info);

/* Initialize an already-allocated mm_context_t with a fresh PML4.  Zeroes *ctx, sets the
 * id, and creates an empty region list; root_table is left 0, so the caller must supply
 * one (mm_context_create does this via paging_create_address_space).  Returns 0 on
 * success, -1 on a NULL ctx or a failed region-list allocation. */
int mm_context_init(mm_context_t* ctx, uint32_t id);

/* Record a fixed virtual region [base, base+size) in ctx without touching page tables:
 * the pages are wired lazily by mm_handle_page_fault or eagerly by an explicit map call.
 * phys_base is left 0, so a region added this way has no backing until a caller fills it
 * in.  `size` is in bytes and is stored verbatim (no page rounding).  Returns 0 on
 * success, -1 on a NULL ctx, a W^X-violating flag set, or a full region list. */
int mm_context_add_region(mm_context_t* ctx, uint64_t base, uint64_t size, uint32_t flags,
                          mem_region_type_t type);

/* Allocate `pages` contiguous 4 KiB physical frames and record them as a region of the
 * given type at that type's fixed user VA (
 * instead).  The region owns the frames: backing_pages is set to `pages` and
 * mm_context_destroy frees exactly that many.  MEM_REGION_CODE has no VA assignment and
 * is always rejected.  Returns 0 on success, -1 on a NULL ctx, pages == 0, exhausted
 * physical memory, an unassignable type, or a full region list; the frames are released
 * again on the later failures.  Adding a second region of the same non-shared type gets
 * the same VA as the first, and address lookups keep resolving to the earlier one. */
int mm_context_alloc_region(mm_context_t* ctx, uint64_t pages, uint32_t flags,
                            mem_region_type_t type);

/* Address windows of a native ring-3 process (docs/architecture/11, "Native
 * System Calls"), inside the user slot and clear of the fixed per-type bases
 * (linear memory, stack, heap, IPC, device).  Page runs are carved out of
 * them: anonymous memory (the vm_map call, mm_user_region_reserve) from the
 * heap window, a driver-owned DMA region (dma_region_alloc,
 * mm_user_region_place) from the DMA window. */
#define MM_USER_NATIVE_HEAP_BASE 0x0000008500000000ULL
#define MM_USER_NATIVE_HEAP_SIZE 0x0000000100000000ULL
#define MM_USER_NATIVE_DMA_BASE 0x0000008600000000ULL
#define MM_USER_NATIVE_DMA_SIZE 0x0000000100000000ULL
/* The main-thread stack of a ring-3 native image (native_driver.c) is
 * reserved from this window one page above its base, so the page below the
 * stack is never mapped and an overflow faults; a ring-3 native image's
 * PT_LOAD segments are linked into, and loaded only inside, the image window
 * (scripts/buildgen/wasmos_rules.py, native(ring3=True)). */
#define MM_USER_NATIVE_STACK_BASE 0x0000008700000000ULL
#define MM_USER_NATIVE_STACK_SIZE 0x0000000100000000ULL
#define MM_USER_IMAGE_BASE 0x0000008800000000ULL
#define MM_USER_IMAGE_SIZE 0x0000000100000000ULL

/* Place `pages` 4 KiB pages backed by the contiguous frames at phys_base in
 * context_id, at the lowest address of [window_base, window_base + window_size)
 * where they fit with one unmapped page between them and the next region, and
 * record them as a region of `type` with `flags` (MEM_REGION_FLAG_USER
 * included by the caller).  Nothing is mapped: the pages arrive through
 * mm_handle_page_fault on first touch, and mm_user_access reaches them.
 *
 * Ownership: with `owned` non-zero the region owns the frames, so
 * mm_user_region_remove and mm_context_destroy free them and the caller must
 * not; with `owned` zero the region is MEM_REGION_FLAG_PHYS_EXTERNAL and the
 * frames stay the caller's, to free after the region is removed or the context
 * destroyed.  On failure nothing is recorded and the frames are the caller's
 * either way.
 *
 * Returns 0 with the region's base in *out_base, else:
 *   WASMOS_INVAL                  context 0 or unknown, no pages, no frames, a
 *                                 NULL out_base, a window that is not
 *                                 page-aligned, or a W^X-violating flag set;
 *   WASMOS_ERR_KERNEL_NO_WINDOW   no gap of that size is left in the window;
 *   WASMOS_NOMEM                  the region record could not be allocated. */
int32_t mm_user_region_place(uint32_t context_id, uint64_t window_base, uint64_t window_size,
                             uint64_t pages, uint64_t phys_base, int owned, uint32_t flags,
                             mem_region_type_t type, uint64_t* out_base);

/* Record `pages` 4 KiB pages at exactly [base, base + pages * 4 KiB) in
 * context_id, backed by the contiguous frames at phys_base, as a region of
 * `type` with `flags` (MEM_REGION_FLAG_USER included by the caller) that owns
 * the frames: mm_user_region_remove and mm_context_destroy free them.  Nothing
 * is mapped; the pages arrive through mm_handle_page_fault on first touch, as
 * for mm_user_region_place.  No guard page is kept: a region may end where the
 * next begins.  This is how the ring-3 native loader records each segment of
 * an image at its link address (native_driver.c).
 *
 * Returns 0, else (with nothing recorded and the frames the caller's):
 *   WASMOS_INVAL                  context 0 or unknown, a zero or unaligned
 *                                 base or phys_base, no pages, a range that
 *                                 wraps, MEM_REGION_FLAG_ANON or
 *                                 MEM_REGION_FLAG_PHYS_EXTERNAL in `flags`, or
 *                                 a W^X-violating flag set;
 *   WASMOS_ERR_KERNEL_NO_WINDOW   the range overlaps a page of a region the
 *                                 context already has;
 *   WASMOS_NOMEM                  the region record could not be allocated. */
int32_t mm_user_region_place_at(uint32_t context_id, uint64_t base, uint64_t pages,
                                uint64_t phys_base, uint32_t flags, mem_region_type_t type);

/* Reserve `pages` 4 KiB pages of anonymous memory in context_id, at the lowest
 * address of [window_base, window_base + window_size) where they fit with one
 * unmapped page between them and the next region, and record them as a
 * MEM_REGION_FLAG_ANON region of `type` with `flags` (MEM_REGION_FLAG_USER
 * included by the caller).  No frame is allocated and nothing is mapped: each
 * page gets a zeroed frame at first touch, so the cost of the call does not
 * depend on `pages`, and a touch that finds no free frame is refused (the
 * fault is not resolved; mm_user_access answers
 * WASMOS_ERR_KERNEL_USER_PAGE_UNAVAILABLE).  Removing the region and
 * destroying the context cost in proportion to the pages that were touched,
 * not to `pages`.
 *
 * Returns 0 with the region's base in *out_base, else WASMOS_INVAL,
 * WASMOS_ERR_KERNEL_NO_WINDOW or WASMOS_NOMEM as mm_user_region_place. */
int32_t mm_user_region_reserve(uint32_t context_id, uint64_t window_base, uint64_t window_size,
                               uint64_t pages, uint32_t flags, mem_region_type_t type,
                               uint64_t* out_base);

/* Remove the user region of context_id that starts at `base` and spans `size`
 * bytes (rounded up to whole pages): unmap its pages on every CPU, drop the
 * record, and free the frames when the region owns them -- for an anonymous
 * region, the frame of every page that was touched.  A frame the kernel
 * holds through mm_user_access at that moment stays allocated until that access
 * ends.  The pair must name a whole region exactly; a part of one, or a range
 * covering two, is refused.
 *
 * Returns 0, WASMOS_INVAL for context 0, an unknown context, a zero base or
 * size, or WASMOS_NOENT when no region of the context carrying
 * MEM_REGION_FLAG_USER has that base and size. */
int32_t mm_user_region_remove(uint32_t context_id, uint64_t base, uint64_t size);

/* Copy the first region of the given type in ctx into *out_region.  Returns 0 when one
 * was found, -1 on a NULL argument or no match.  The copy is a snapshot: later growth or
 * rebinding of the region is not reflected in it. */
int mm_context_region_for_type(mm_context_t* ctx, mem_region_type_t type, mem_region_t* out_region);

/* Copy the region at position `index` (insertion order, 0-based) of ctx's region list
 * into *out_region.  Returns 0 on success, -1 on a NULL argument or an index past the
 * end — which is how callers enumerate a context's regions. */
int mm_context_region_at(mm_context_t* ctx, uint32_t index, mem_region_t* out_region);

/* Service a page fault for context_id at user VA `addr`; `access` is its MM_FAULT_* mask.
 * Wires the containing 4 KiB page to phys_base + (page VA - region base) in that
 * context's root, and reports the page-aligned VA in *out_mapped_base (optional).
 * Returns 0 when the page was mapped and -1 otherwise: unknown context, a
 * protection-violation fault (present bit set — this handler only fills in absent
 * pages), an address in no region, a user fault on a supervisor region, or an access the
 * region's flags do not permit.  A -1 means the fault is fatal to the faulting thread. */
int mm_handle_page_fault(uint32_t context_id, uint64_t addr, uint32_t access,
                         uint64_t* out_mapped_base);

/* Look up an existing context by id; returns NULL if not found.  Id 0 resolves to the
 * kernel root context.  The pointer is borrowed: it belongs to the manager's context
 * list and is invalidated by mm_context_destroy for that id.  Takes the context lock
 * internally but returns the pointer unlocked, so concurrent mutation of the returned
 * context is the caller's problem. */
mm_context_t* mm_context_get(uint32_t id);

/* Allocate a context with the given id, give it a private address space, and populate
 * the default user regions: 16 frames of WASM linear memory (64 KiB, matching a wasm3
 * module's initial memory), 2 frames of stack and 4 frames of heap, all
 * READ|WRITE|USER.  Verifies the resulting root before publishing it.  Returns the
 * borrowed context pointer, or NULL when the id is already in use, when any allocation
 * fails, or when root verification fails — all partial state is unwound in those cases.
 * Passing the root context's id (0) returns the existing root context unchanged. */
mm_context_t* mm_context_create(uint32_t id);

/* Tear down context `id`: free the physical backing each region owns (skipping
 * PHYS_EXTERNAL regions and dropping the shared-region references), free the page-table
 * structures, and remove the context from the manager.  Returns 0 on success, -1 for id
 * 0 / the root context, which cannot be destroyed, or for an unknown id.  Every pointer
 * previously returned by mm_context_get for this id is dangling afterwards. */
int mm_context_destroy(uint32_t id);

/* Load context id's PML4 into CR3 (switches the active address space).  Returns 0 on
 * success, -1 when the context is unknown or has no root table.  Takes effect on the
 * calling CPU only, and only until the scheduler next switches this CPU. */
int mm_context_activate(uint32_t id);

/* Return the physical address of context id's PML4, or 0 when the context is unknown or
 * has not been given an address space yet. */
uint64_t mm_context_root_table(uint32_t id);
/* Map an arbitrary physical range into a context's virtual space (MMIO use).  `virt`,
 * `phys` and `size` must all be 4 KiB-aligned and non-zero, and [virt, virt+size) must
 * lie inside the context's WASM_LINEAR region — this call overlays device pages onto the
 * guest's linear memory rather than creating a new region, so no region record and no
 * ownership of the frames is created and mm_context_destroy will not unmap them.  Any
 * existing mapping of those pages is replaced.  Returns 0 on success, -1 on a
 * misaligned/zero argument, a W^X-violating flag set, an unknown context, a missing or
 * too-small WASM_LINEAR region, or a failed mapping — in which case the pages mapped
 * before the failure stay mapped. */
int mm_context_map_physical(uint32_t context_id, uint64_t virt, uint64_t phys, uint64_t size,
                            uint32_t flags);
/* Point the context's WASM_LINEAR region at a contiguous runtime-owned backing.
 * Unmaps the old range, frees the previous backing unless it was already
 * external, and marks the region MEM_REGION_FLAG_PHYS_EXTERNAL so teardown
 * leaves the new backing to its owner. Returns 0, or -1 if the context or the
 * region does not exist. */
int mm_context_rebind_wasm_linear(uint32_t context_id, uint64_t phys_base, uint64_t size);
/* Bind the WASM_LINEAR user-region page range [from_page, to_page) to the
 * physical frames backing the linmem slot at slot_va_base (region page P maps
 * the frame under slot_va_base + P*PAGE, header page 0 included).  from_page/
 * to_page let a grow bind only the freshly committed tail so pre-existing
 * overlays (framebuffer / DMA / net ring) mapped into lower pages are
 * never clobbered.  Grows region->size to cover to_page. */
int mm_context_bind_wasm_linear_scattered(uint32_t context_id, uint64_t slot_va_base,
                                          uint64_t from_page, uint64_t to_page);

/* VA base of the per-process WASM linear-memory execution window (PML4[1]).
 * This is the user-VA view the interpreter reads under the unified linmem
 * model; it is dual-mapped with the linmem slot's kernel alias. */
uint64_t mm_user_wasm_linear_base(void);

/* Kernel access to user memory.
 *
 * Every root maps all RAM at KERNEL_PHYSMAP_BASE (physmap.h), so the kernel
 * reaches a user page through the frame behind it and never dereferences a user
 * virtual address: no root switch, no bounce buffer, and no dependence on which
 * address space the CPU runs on.  mm_user_access is the one validated path from
 * a (context_id, user range) to kernel pointers; mm_user_read and mm_user_write
 * are overlap-safe copies over it.
 *
 * mm_user_access validates [user_addr, user_addr + size) and calls fn once per
 * page of it, in ascending order:
 *   fn(arg, piece, offset, len)
 * `piece` is a kernel pointer to `len` bytes of one frame (the physmap alias),
 * holding the bytes at user_addr + offset; the pieces cover the range exactly.
 * User pages are not physically contiguous, so a piece never crosses a page.
 * fn returns 0 to continue; any other value stops the walk and is returned.
 *
 * Checks, in order:
 *   - context_id names a context other than the kernel's (0); user_addr, size
 *     and fn are non-zero; the range does not wrap; needed_flags is
 *     MEM_REGION_FLAG_READ, MEM_REGION_FLAG_WRITE or both.
 *   - The whole range lies in regions of that context carrying
 *     MEM_REGION_FLAG_USER, READ and needed_flags (as mm_user_range_permitted).
 *     A range refused here reaches no callback.
 *   - Per page: a page with no translation is demand-mapped from its region's
 *     backing, or, in an anonymous region (MEM_REGION_FLAG_ANON), given a
 *     fresh zeroed frame -- a read does that too; the leaf entry itself must grant the access to
 * user mode, so a page mapped read-only inside a writable region (a read-only transfer-buffer
 *     window) is refused for WRITE; the frame must take a reference
 *     (pfa_try_pin_page).
 *
 * Frames the accessor does not reach.  The kernel touches a frame only while it
 * holds a reference on it, so a page whose frame cannot take one is refused
 * with WASMOS_ERR_KERNEL_USER_PAGE_UNAVAILABLE even though the process itself
 * reads and writes it freely:
 *   - frames the frame allocator does not track or never handed out: device
 *     memory and firmware RAM.  In a guest these are the windows made by
 *     wasmos_framebuffer_map, by wasmos_xfer_buffer_map of a
 *     BUFFER_KIND_FRAMEBUFFER buffer, and by wasmos_phys_map (firmware ACPI
 *     tables).  A host call given a pointer into such a window fails; a guest
 *     moves the bytes through its own memory instead.
 *   - a frame already holding the maximum number of references (254), and a
 *     quarantined frame.
 * The refusal is an error to the caller and never a frame violation.
 *
 * Ownership and lifetime: the accessor holds one reference on the frame
 * (paging_pin_user_page_in_root) from before fn sees `piece` until fn returns.
 * A thread of the process that unmaps and frees the page meanwhile leaves the
 * frame allocated until then, so fn never touches a freed frame; what it reads
 * or writes after such an unmap is no longer visible to the process.  `piece`
 * is dead once fn returns and must not be kept.  The bytes stay writable by
 * other threads of the process throughout: a value the kernel checks and then
 * uses is first copied out (mm_user_read) and used from the copy.
 *
 * Locking: fn runs with no mm lock held.  The accessor takes the context's
 * regions_lock and, beneath it, the page-table and frame-allocator locks, for
 * the validation of each page only.  It never blocks and is not for interrupt
 * handlers.  Any context may be named, not only the current one; the caller
 * guarantees the context is not destroyed during the call, as for
 * mm_context_get.
 *
 * Returns 0 when every page was visited and fn returned 0 each time, else:
 *   WASMOS_ERR_KERNEL_BAD_POINTER            a refused argument, context or
 *                                            range, or a leaf entry that denies
 *                                            the access;
 *   WASMOS_ERR_KERNEL_USER_PAGE_UNAVAILABLE  a permitted page with no frame to
 *                                            hold: a region without backing, an
 *                                            untouched page of an anonymous
 *                                            region when no frame (or no record
 *                                            for it) can be allocated, a page
 *                                            unmapped while the access ran,
 *                                            or a frame the accessor does not
 *                                            reach (above);
 *   fn's own non-zero value.
 * The two codes are packed (abi/errors.yaml, domain kernel) and may cross a
 * subsystem boundary unchanged.  A failure after the first page leaves the
 * earlier pages visited, so a write may be partial. */
typedef int32_t (*mm_user_access_fn)(void* arg, void* piece, uint64_t offset, uint64_t len);
int32_t mm_user_access(uint32_t context_id, uint64_t user_addr, uint64_t size,
                       uint32_t needed_flags, mm_user_access_fn fn, void* arg);

/* Copy `size` bytes from user_src in context_id into the kernel buffer `dst`
 * (mm_user_access with MEM_REGION_FLAG_READ).  This is how a request descriptor
 * is snapshotted before the kernel validates it and acts on it.  `dst` may
 * overlap the frames behind the user range (a physmap pointer into a buffer the
 * caller also has mapped): each page is copied as by memmove.  Returns 0, or
 * mm_user_access's code; WASMOS_ERR_KERNEL_BAD_POINTER for a NULL dst.  On
 * failure `dst` may hold the bytes of the pages before the failing one. */
int32_t mm_user_read(uint32_t context_id, void* dst, uint64_t user_src, uint64_t size);

/* Copy `size` bytes from the kernel buffer `src` to user_dst in context_id
 * (mm_user_access with MEM_REGION_FLAG_WRITE).  `src` may overlap the frames
 * behind the user range, as for mm_user_read.  Returns 0, or mm_user_access's
 * code; WASMOS_ERR_KERNEL_BAD_POINTER for a NULL src. */
int32_t mm_user_write(uint32_t context_id, uint64_t user_dst, const void* src, uint64_t size);

/* Returns 0 when [user_addr, user_addr+size) is covered by regions of context_id that
 * carry MEM_REGION_FLAG_USER and at least needed_flags, and -1 otherwise — including for
 * a zero context_id, a zero user_addr or size, an unknown context, and a range that
 * wraps.  This is a region-permission check, not a page-table check: a permitted range
 * may still be unmapped and fault on first touch.  Note the polarity: 0 means PERMITTED, so the
 * guard is `if (mm_user_range_permitted(...) != 0) { reject; }`.  Writing the
 * natural-reading `if (mm_user_range_permitted(...))` inverts the check and
 * admits exactly the accesses it was meant to refuse. */
int mm_user_range_permitted(uint32_t context_id, uint64_t user_addr, uint64_t size,
                            uint32_t needed_flags);

/* Makes the physmap alias of the `pages` frames at `phys` executable (exec != 0,
 * read/write/execute) or not (read/write), as 4 KiB mappings that split any large
 * page covering them. For code the kernel runs in ring 0 through the alias (WARP
 * start functions, JIT wrappers and link-set call stubs); a caller restores
 * exec == 0 before it frees the frames. Returns 0 on success, -1 on a zero count,
 * a run outside the physmap or a mapping failure. */
int mm_physmap_set_exec(uint64_t phys, uint64_t pages, int exec);

#endif
