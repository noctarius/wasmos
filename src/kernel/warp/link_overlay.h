/* link_overlay.h - Internal seam between link.cpp and link_overlay.cpp.
 *
 * The table of a WARP process's linear-memory windows: what the overlap check
 * consults before every placement and what an xfer-buffer window's detach and
 * revoke edit. Split out because link.cpp carries the whole WARP engine and
 * cannot be built for a host test (tests/unit/test_warp_link_overlay.cpp). The
 * page work of placing and detaching a window stays in link.cpp
 * (warp_xfer_window_detach_pages_locked); the decisions -- which windows a
 * revoke detaches, what state each is left in, when an entry is freed -- are
 * made here, under g_overlay_lock.
 */
#ifndef WASMOS_WARP_LINK_OVERLAY_H
#define WASMOS_WARP_LINK_OVERLAY_H

#include <stdint.h>

extern "C" {
#include "list.h"
#include "sync/spinlock.h"
}

/* One linear-memory window. An xfer-buffer window (WARP_XFER_OWNER_TAG /
 * WARP_XFER_BORROW_TAG) also records the authority it was mapped under --
 * (buffer_id, borrow_id, context_id), borrow_id 0 for the owner -- and
 * everything a detach needs from another process: the window's kernel slot VA,
 * its ring-3 VA and the user root the guest runs against (0 for a ring-0
 * guest). phys_base != 0 marks a window whose pages hold the frame references
 * warp_linmem_place_phys took, which only xfer windows track here.
 *
 * An xfer window is in one of three states:
 *   live     valid, phys_base != 0: the buffer's frames are mapped;
 *   revoked  valid, revoked, phys_base 0: detached by a revoke
 *            (docs/architecture/12-dma-transfers.md, "CPU windows"); its range
 *            is zeroed linear memory that stays reserved -- the overlap check
 *            counts it -- until the guest unmaps it or exits;
 *   free     !valid: the entry is reusable. */
struct WarpOverlayMap {
    uint32_t pid;
    uint32_t overlay_id;
    uint32_t offset;
    uint32_t size;
    uint32_t context_id;
    uint32_t buffer_id;
    uint32_t borrow_id;
    uint32_t owner_epoch;
    uint32_t pages;
    uint8_t writable; /* 0: a read-only borrow window */
    uint8_t revoked;  /* 1: detached by a revoke, range still reserved */
    uint64_t phys_base;
    uint64_t slot_va;
    uint64_t user_va;
    uint64_t user_root;
    uint8_t valid;
};

/* Guards the window table, which every process shares and tracks, untracks and
 * tests from any CPU. An xfer window is detached entirely under it, so a revoke
 * on one CPU and the owner's own unmap on another cannot both detach it, and a
 * stopping module forgets its windows under it before its slot and ring-3 root
 * go. Taken before the linmem slot, paging and xfer registry locks and the frame
 * allocator; none of them calls back here. */
extern ksync_spinlock_t g_overlay_lock;

/* The id of a reserved entry; every tracking-id namespace leaves it unused. */
#define WARP_OVERLAY_PENDING_ID 0xFFFFFFFFu

/* An xfer window's overlay_id is the tag of its kind, disjoint from the region
 * ids (bit 31) and from WARP_OVERLAY_PENDING_ID; which buffer or borrow it is
 * lives in its own buffer_id / borrow_id field. Folding the id into the tag
 * would make two windows collide once an id counter passes the tag bits. */
#define WARP_XFER_OWNER_TAG 0x40000000u
#define WARP_XFER_BORROW_TAG 0x60000000u

/* Walk every entry, valid or not; nullptr past the last. Caller holds
 * g_overlay_lock. An entry pointer stays valid for the life of the kernel: the
 * table grows and never removes an entry, reusing it through its valid flag. */
WarpOverlayMap* warp_overlay_first(list_iter_t* it);
WarpOverlayMap* warp_overlay_next(list_iter_t* it);

/* Registry of the linear-memory windows a process has had something mapped
 * into, used to keep a later placement from overlapping an earlier one and, for
 * xfer-buffer windows, to detach them. Bit 31 of the id marks a region/block
 * window; an xfer-buffer window carries WARP_XFER_OWNER_TAG or
 * WARP_XFER_BORROW_TAG. A window that is not recorded is invisible to the
 * overlap check, so a later placement -- above all one reusing the window arena
 * -- could land on it while it is live. Every placement therefore claims its
 * entry BEFORE it places and is refused (WASMOS_ERR_LINMEM_UNTRACKED) when no
 * entry can be had (no memory to grow the table). Each call takes
 * g_overlay_lock itself.
 *
 * warp_overlay_map_reserve: claim an entry for a window `pid` is about to place;
 *   nullptr when the table cannot grow. The entry has size 0, which the overlap
 *   check ignores, and the WARP_OVERLAY_PENDING_ID id, which no lookup matches.
 * warp_overlay_map_set: record the placed window in a reserved entry, or resize
 *   an existing (pid, id, offset) window and give the reserved entry back.
 * warp_overlay_map_cancel: give back a reserved entry whose placement failed.
 * warp_overlay_map_untrack: drop every window this pid holds under `id`.
 * warp_overlay_map_release_pid: drop every window `pid` holds, whatever its id
 *   or state; called from the reap path. Pids are never reused, so an entry this
 *   missed would stay taken for the life of the kernel.
 * warp_overlay_map_find: copy of the first window matching (pid, id); 1 if found.
 * warp_overlay_map_overlaps: whether [offset, offset+size) intersects any
 *   window of pid, live or revoked. */
WarpOverlayMap* warp_overlay_map_reserve(uint32_t pid);
void warp_overlay_map_set(WarpOverlayMap* reserved, uint32_t id, uint32_t offset, uint32_t size);
void warp_overlay_map_cancel(WarpOverlayMap* reserved);
void warp_overlay_map_untrack(uint32_t pid, uint32_t id);
void warp_overlay_map_release_pid(uint32_t pid);
int warp_overlay_map_find(uint32_t pid, uint32_t id, WarpOverlayMap* out);
uint8_t warp_overlay_map_overlaps(uint32_t pid, uint32_t offset, uint32_t size);

/* Whether `slot` is pid's window over buffer_id (borrow_id 0) or over
 * borrow_id, live or revoked. Caller holds g_overlay_lock. */
bool warp_xfer_window_is(const WarpOverlayMap* slot, uint32_t pid, uint32_t buffer_id,
                         uint32_t borrow_id);

/* Copy of pid's window over buffer_id / borrow_id, live or revoked, into *out;
 * false if none. */
bool warp_xfer_window_find(uint32_t pid, uint32_t buffer_id, uint32_t borrow_id,
                           WarpOverlayMap* out);

/* link.cpp's page work of taking a LIVE xfer window out of its process, from
 * any process: its range becomes zeroed linear memory in every alias, and only
 * then are the frame references the placement took dropped. Leaves the entry
 * as it is. Returns 0, or -1 when a page was left unmapped (it faults when the
 * guest touches it); the teardown completes either way. Caller holds
 * g_overlay_lock. */
int warp_xfer_window_detach_pages_locked(const WarpOverlayMap* slot);

/* xfer_buffer_revoke_hook_t for WARP (installed in kmain): detach every live
 * xfer window over `buffer_id` (every object for 0), in any process, whose
 * authority xfer_buffer_cpu_authorized no longer confirms. Each one is left
 * revoked: its holder may still hold the offset, so the range stays reserved
 * and reads zeros until the holder unmaps it or exits
 * (docs/architecture/12-dma-transfers.md, "CPU windows"). */
extern "C" void wasm_xfer_windows_revoked(uint32_t buffer_id);

/* Tear pid's window over buffer_id (borrow_id 0) or over borrow_id down and
 * free its entry: a live window's pages are detached and its frame references
 * dropped (warp_xfer_window_detach_pages_locked) -- a mapping teardown, not the
 * object's owning free, which its owner does on release/reap -- and a revoked
 * window, which has no frames left, only gives its entry back. Either way the
 * range is free for a later placement. Returns 0, also when nothing was
 * mapped; WASMOS_ERR_XFER_BUFFER_INTERNAL when a page could not be re-committed
 * and was left unmapped, in which case the teardown still completed and a
 * retry finds nothing to do. */
uint32_t warp_xfer_window_unmap(uint32_t pid, uint32_t buffer_id, uint32_t borrow_id);

/* The re-check after a window is recorded: a revoke that ran while it was
 * being placed found nothing to detach, so the revoke hook runs again for
 * buffer_id. True when pid's window is still live. Otherwise the window --
 * revoked by that run, or gone -- is freed, since the guest never learns its
 * offset and nothing it holds names the range, and false is returned. */
bool warp_xfer_window_confirm(uint32_t pid, uint32_t buffer_id, uint32_t borrow_id);

#endif
