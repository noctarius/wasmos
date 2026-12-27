/* link_overlay.cpp - the WARP linear-memory window table.
 *
 * A separate translation unit from link.cpp so the bookkeeping is reachable
 * from a host test; see link_overlay.h for the seam and the window states.
 */
#include <cstdint>

extern "C" {
#include "klog.h"
#include "list.h"
#include "process.h"
#include "sync/spinlock.h"
#include "wasmos_status.h"
}

#include "../include/xfer_buffer.h"

#include "warp/link_overlay.h"

/* The windows: a chunked list (list.h, LIST_IMPL_ARRAY_CHUNK) that grows when
 * every entry is valid and never removes one -- an entry is reused through its
 * valid flag -- so an entry pointer stays valid for the life of the kernel.
 * Created by the first reservation. */
static list_t g_warp_overlay_maps;
static uint8_t g_warp_overlay_maps_ready;
#define WARP_OVERLAY_MAPS_CHUNK 64u

ksync_spinlock_t g_overlay_lock;

WarpOverlayMap* warp_overlay_first(list_iter_t* it) {
    if (!g_warp_overlay_maps_ready)
        return nullptr;
    return static_cast<WarpOverlayMap*>(list_first(&g_warp_overlay_maps, it));
}

WarpOverlayMap* warp_overlay_next(list_iter_t* it) {
    return static_cast<WarpOverlayMap*>(list_next(it));
}

WarpOverlayMap* warp_overlay_map_reserve(uint32_t pid) {
    WarpOverlayMap* claimed = nullptr;
    list_iter_t it;
    ksync_spinlock_lock(&g_overlay_lock);
    if (!g_warp_overlay_maps_ready && list_init(&g_warp_overlay_maps,
                                                (uint32_t)sizeof(WarpOverlayMap),
                                                LIST_IMPL_ARRAY_CHUNK,
                                                WARP_OVERLAY_MAPS_CHUNK) == 0)
        g_warp_overlay_maps_ready = 1;
    for (WarpOverlayMap* s = warp_overlay_first(&it); s; s = warp_overlay_next(&it)) {
        if (!s->valid) {
            claimed = s;
            break;
        }
    }
    if (!claimed && g_warp_overlay_maps_ready)
        claimed = static_cast<WarpOverlayMap*>(list_alloc(&g_warp_overlay_maps));
    if (claimed) {
        *claimed = WarpOverlayMap{};
        claimed->pid = pid;
        claimed->overlay_id = WARP_OVERLAY_PENDING_ID;
        claimed->valid = 1;
    }
    ksync_spinlock_unlock(&g_overlay_lock);
    return claimed;
}

void warp_overlay_map_set(WarpOverlayMap* reserved, uint32_t id, uint32_t offset, uint32_t size) {
    ksync_spinlock_lock(&g_overlay_lock);
    list_iter_t it;
    for (WarpOverlayMap* s = warp_overlay_first(&it); s; s = warp_overlay_next(&it)) {
        if (s != reserved && s->valid && s->pid == reserved->pid && s->overlay_id == id &&
            s->offset == offset) {
            s->size = size;
            reserved->valid = 0;
            ksync_spinlock_unlock(&g_overlay_lock);
            return;
        }
    }
    reserved->overlay_id = id;
    reserved->offset = offset;
    reserved->size = size;
    ksync_spinlock_unlock(&g_overlay_lock);
}

void warp_overlay_map_cancel(WarpOverlayMap* reserved) {
    ksync_spinlock_lock(&g_overlay_lock);
    reserved->valid = 0;
    ksync_spinlock_unlock(&g_overlay_lock);
}

void warp_overlay_map_untrack(uint32_t pid, uint32_t id) {
    ksync_spinlock_lock(&g_overlay_lock);
    list_iter_t it;
    for (WarpOverlayMap* s = warp_overlay_first(&it); s; s = warp_overlay_next(&it))
        if (s->valid && s->pid == pid && s->overlay_id == id)
            s->valid = 0;
    ksync_spinlock_unlock(&g_overlay_lock);
}

void warp_overlay_map_release_pid(uint32_t pid) {
    ksync_spinlock_lock(&g_overlay_lock);
    list_iter_t it;
    for (WarpOverlayMap* s = warp_overlay_first(&it); s; s = warp_overlay_next(&it))
        if (s->valid && s->pid == pid)
            s->valid = 0;
    ksync_spinlock_unlock(&g_overlay_lock);
}

int warp_overlay_map_find(uint32_t pid, uint32_t id, WarpOverlayMap* out) {
    int found = 0;
    ksync_spinlock_lock(&g_overlay_lock);
    list_iter_t it;
    for (WarpOverlayMap* slot = warp_overlay_first(&it); slot; slot = warp_overlay_next(&it)) {
        if (slot->valid && slot->pid == pid && slot->overlay_id == id) {
            *out = *slot;
            found = 1;
            break;
        }
    }
    ksync_spinlock_unlock(&g_overlay_lock);
    return found;
}

uint8_t warp_overlay_map_overlaps(uint32_t pid, uint32_t offset, uint32_t size) {
    uint64_t a0 = offset, a1 = (uint64_t)offset + size;
    uint8_t overlaps = 0;
    ksync_spinlock_lock(&g_overlay_lock);
    list_iter_t it;
    for (WarpOverlayMap* s = warp_overlay_first(&it); s; s = warp_overlay_next(&it)) {
        if (!s->valid || s->pid != pid || s->size == 0)
            continue;
        uint64_t b0 = s->offset, b1 = b0 + s->size;
        if (a0 < b1 && b0 < a1) {
            overlaps = 1;
            break;
        }
    }
    ksync_spinlock_unlock(&g_overlay_lock);
    return overlaps;
}

bool warp_xfer_window_is(const WarpOverlayMap* slot, uint32_t pid, uint32_t buffer_id,
                         uint32_t borrow_id) {
    if (!slot->valid || slot->pid != pid)
        return false;
    if (borrow_id != 0)
        return slot->overlay_id == WARP_XFER_BORROW_TAG && slot->borrow_id == borrow_id;
    return slot->overlay_id == WARP_XFER_OWNER_TAG && slot->buffer_id == buffer_id;
}

bool warp_xfer_window_find(uint32_t pid, uint32_t buffer_id, uint32_t borrow_id,
                           WarpOverlayMap* out) {
    bool found = false;
    ksync_spinlock_lock(&g_overlay_lock);
    list_iter_t it;
    for (WarpOverlayMap* s = warp_overlay_first(&it); s && !found; s = warp_overlay_next(&it)) {
        if (warp_xfer_window_is(s, pid, buffer_id, borrow_id)) {
            *out = *s;
            found = true;
        }
    }
    ksync_spinlock_unlock(&g_overlay_lock);
    return found;
}

/* Detach a live window and leave it revoked: phys_base 0, revoked set, offset
 * and size kept, so the range stays reserved. Returns what the page work
 * returned. Caller holds g_overlay_lock. */
static int warp_xfer_window_revoke_locked(WarpOverlayMap* slot) {
    int rc = warp_xfer_window_detach_pages_locked(slot);
    slot->phys_base = 0;
    slot->revoked = 1;
    return rc;
}

extern "C" void wasm_xfer_windows_revoked(uint32_t buffer_id) {
    ksync_spinlock_lock(&g_overlay_lock);
    list_iter_t it;
    for (WarpOverlayMap* slot = warp_overlay_first(&it); slot; slot = warp_overlay_next(&it)) {
        if (!slot->valid || slot->phys_base == 0 ||
            (buffer_id != 0 && slot->buffer_id != buffer_id)) {
            continue;
        }
        if (xfer_buffer_cpu_authorized(
                slot->buffer_id, slot->borrow_id, slot->owner_epoch, slot->context_id)) {
            continue;
        }
        if (warp_xfer_window_revoke_locked(slot) != 0) {
            klog_printf("[warp] xfer window of pid %u over buffer %u left a page unmapped\n",
                        (unsigned)slot->pid,
                        (unsigned)slot->buffer_id);
        }
    }
    ksync_spinlock_unlock(&g_overlay_lock);
}

uint32_t warp_xfer_window_unmap(uint32_t pid, uint32_t buffer_id, uint32_t borrow_id) {
    uint32_t status = 0;
    ksync_spinlock_lock(&g_overlay_lock);
    list_iter_t it;
    for (WarpOverlayMap* slot = warp_overlay_first(&it); slot; slot = warp_overlay_next(&it)) {
        if (warp_xfer_window_is(slot, pid, buffer_id, borrow_id)) {
            if (slot->phys_base != 0 && warp_xfer_window_detach_pages_locked(slot) != 0) {
                status = (uint32_t)WASMOS_ERR_XFER_BUFFER_INTERNAL;
            }
            slot->phys_base = 0;
            slot->valid = 0;
            break;
        }
    }
    ksync_spinlock_unlock(&g_overlay_lock);
    if (status != 0)
        klog_write("[warp] xfer unmap: a window page was left unmapped\n");
    return status;
}

bool warp_xfer_window_confirm(uint32_t pid, uint32_t buffer_id, uint32_t borrow_id) {
    wasm_xfer_windows_revoked(buffer_id);
    WarpOverlayMap still;
    if (warp_xfer_window_find(pid, buffer_id, borrow_id, &still) && !still.revoked)
        return true;
    (void)warp_xfer_window_unmap(pid, buffer_id, borrow_id);
    return false;
}

/* Forget a stopping process's xfer windows, live and revoked, before its linear
 * memory and ring-3 root go, so no revoke touches either afterwards and no
 * revoked entry outlives the process. The frame references of a live window
 * stay with the pages still mapped in the slot: its decommit drops them. Region
 * and block windows are left to warp_overlay_map_release_pid. Called from
 * wasm_driver_stop and from process_reap; idempotent. */
extern "C" void wasm_xfer_windows_release_pid(uint32_t pid) {
    if (pid == 0) {
        return;
    }
    ksync_spinlock_lock(&g_overlay_lock);
    list_iter_t it;
    for (WarpOverlayMap* slot = warp_overlay_first(&it); slot; slot = warp_overlay_next(&it)) {
        if (slot->valid && slot->pid == pid &&
            (slot->overlay_id == WARP_XFER_OWNER_TAG || slot->overlay_id == WARP_XFER_BORROW_TAG)) {
            slot->phys_base = 0;
            slot->valid = 0;
        }
    }
    ksync_spinlock_unlock(&g_overlay_lock);
}
