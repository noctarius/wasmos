#include "boot.h"
#include "cpu_local.h"
#include "klog.h"
#include "string.h"
#include "block_buffer.h"
#include "hostcall_value.h"
#include "hostcall_ipc_info.h"
#include "kenv.h"
#include "hostcall_buffer.h"
#include "ipc.h"
#include "arch/arch_io.h"
#include "physmem.h"
#include "physmap.h"
#include "hostcall_dma.h"
#include "process.h"
#include "process_manager.h"
#include "memory.h"
#include "paging.h"
#include "phys_map.h"
#include "serial.h"
#include "timer.h"
#include "sched_event.h"
#include "link.h"
#include "wasmos_app.h"
#include "wasmos_driver_abi.h"
#include "wasmos_status.h"
#include "framebuffer.h"
#include "irq.h"
#include "msi.h"
#include "pci_config.h"
#include "mmio.h"
#include "policy.h"
#include "capability.h"
#include "efi_rtc.h"
#include "io_region.h"
#include "system_control.h"
#include "kernel_boot_runtime.h"
#include "thread.h"
#include "wasm_driver.h"
#include "wasm3/shim.h"
#include "wasm3/link_dma.h"
#include "wasm3/link_ipc.h"
#include "sync/spinlock.h"
#include "list.h"
#include "xfer_buffer.h"
#include "wasm3_trap.h"
#include "linmem_slots.h"
#include "linmem_window_arena.h"

#include "futex.h"

/* Generated wasm3 host-call link table (WASMOS_WASM3_LINKS); see
 * abi/hostcalls.yaml + scripts/gen_abi_hostcalls.py. */
#include "wasmos_link_wasm3.inc"

#include <stdint.h>
#include <string.h>

extern M3Result ResizeMemory(IM3Runtime io_runtime, uint32_t i_numPages);

typedef struct {
    uint32_t pid;
    uint64_t buffer_phys;
    uint32_t map_offset; /* linmem offset of the zero-copy overlay, 0 if unmapped */
} wasm_block_slot_t;

#define WASM_BLOCK_BUFFER_PAGES 2u
#define WASM_BLOCK_BUFFER_SIZE_BYTES (WASM_BLOCK_BUFFER_PAGES * 4096u)

/* One linear-memory window. An xfer-buffer window (WASM_XFER_OWNER_TAG /
 * WASM_XFER_BORROW_TAG) also
 * records the authority it was mapped under -- (buffer_id, borrow_id,
 * context_id), borrow_id 0 for the owner -- and the frame reference it holds
 * on the object's pages: phys_base != 0 marks a window that holds one, which
 * only xfer windows do. */
typedef struct {
    uint32_t pid;
    uint32_t overlay_id;
    uint32_t offset;
    uint32_t size;
    uint32_t context_id;
    uint32_t buffer_id;
    uint32_t borrow_id;
    uint32_t owner_epoch;
    uint32_t pages;
    uint64_t phys_base;
    uint8_t writable; /* 0: a read-only borrow window (wasm3_trap.h) */
    uint8_t valid;
} wasm_overlay_map_t;

typedef struct {
    uint32_t pid;
    uint32_t offset;
    uint32_t size;
    uint32_t pages;
    uint64_t phys_base;
    uint8_t valid;
} wasm_dma_region_map_t;

/* A side table: a chunked list (list.h, LIST_IMPL_ARRAY_CHUNK) that grows when
 * every entry is taken and never removes one. An entry is reused through its
 * pid (0: free) or its valid flag, so an entry pointer stays valid for the life
 * of the kernel. Created by its first allocation; every access holds the lock
 * that guards the table. */
typedef struct {
    list_t list;
    uint8_t ready;
    uint32_t elem_size;
    uint32_t chunk;
} wasm_side_table_t;

/* The first entry of `table` (NULL when it holds none) and the next one. */
static void* wasm_side_first(wasm_side_table_t* table, list_iter_t* it) {
    return table->ready ? list_first(&table->list, it) : 0;
}

static void* wasm_side_next(list_iter_t* it) {
    return list_next(it);
}

/* A new zeroed entry, or NULL when the table cannot grow (no memory). */
static void* wasm_side_alloc(wasm_side_table_t* table) {
    if (!table->ready) {
        if (list_init(&table->list, table->elem_size, LIST_IMPL_ARRAY_CHUNK, table->chunk) != 0) {
            return 0;
        }
        table->ready = 1;
    }
    return list_alloc(&table->list);
}

/* Per process: the last IPC message, the block buffer and the FS peer. Guarded
 * by g_wasm_side_table_lock. */
static wasm_side_table_t g_wasm_last_slots = {.elem_size = sizeof(wasm_ipc_last_slot_t),
                                              .chunk = 16};
static wasm_side_table_t g_wasm_block_slots = {.elem_size = sizeof(wasm_block_slot_t), .chunk = 16};
static wasm_side_table_t g_wasm_fs_peer_slots = {.elem_size = sizeof(wasm_fs_peer_slot_t),
                                                 .chunk = 16};
static ksync_spinlock_t g_wasm_side_table_lock;
/* Linear-memory windows, several per process (UI, window surfaces, aux
 * buffers), and driver-owned DMA regions (virtqueues, packet pools), which also
 * occupy windows and so take part in overlap tracking and teardown. Guarded by
 * g_wasm_window_lock. */
static wasm_side_table_t g_wasm_overlay_maps = {.elem_size = sizeof(wasm_overlay_map_t),
                                                .chunk = 64};
static wasm_side_table_t g_wasm_dma_region_maps = {.elem_size = sizeof(wasm_dma_region_map_t),
                                                   .chunk = 32};
/* Guards g_wasm_overlay_maps and g_wasm_dma_region_maps. Both tables are shared
 * by every process, and processes track, untrack, test and release their windows
 * from any CPU: an unlocked find-empty-then-fill let two processes claim the
 * same slot. An xfer window is detached entirely under it, so a revoke on one
 * CPU and the owner's own unmap on another cannot both restore and unpin it.
 * Taken before g_wasm3_heap_lock, the mm context's regions lock, the paging
 * locks, the xfer registry lock (xfer_buffer_cpu_authorized) and the frame
 * allocator; none of them calls back here. */
static ksync_spinlock_t g_wasm_window_lock;
static const boot_info_t* g_wasm_boot_info;

/* Reinterpret a guest i32 argument as a non-negative u32.  Stores *out and returns 0, or
 * -1 when raw is negative (or out is null).  Internal helper: the -1 never leaves a host
 * call, callers map it onto a packed code. */
static int wasm_arg_u32_nonneg(int32_t raw, uint32_t* out) {
    if (!out || raw < 0) {
        return -1;
    }
    *out = (uint32_t)raw;
    return 0;
}

static int wasm_copy_to_user_bytes(uint32_t context_id, uint64_t user_dst, const void* src,
                                   uint32_t len) {
    if (!src) {
        return -1;
    }
    if (len == 0) {
        return 0;
    }
    if (mm_copy_to_user(context_id, user_dst, src, (uint64_t)len) != 0) {
        return -1;
    }
    return 0;
}

static int wasm_copy_from_user_bytes(uint32_t context_id, uint64_t user_src, void* dst,
                                     uint32_t len) {
    if (!dst) {
        return -1;
    }
    if (len == 0) {
        return 0;
    }
    if (mm_copy_from_user(context_id, dst, user_src, (uint64_t)len) != 0) {
        return -1;
    }
    return 0;
}

static int boot_module_name_at(uint32_t index, char* out, uint32_t out_len,
                               uint32_t* out_name_len) {
    if (!g_wasm_boot_info || !out || out_len == 0 ||
        !(g_wasm_boot_info->flags & BOOT_INFO_FLAG_MODULES_PRESENT) || !g_wasm_boot_info->modules ||
        g_wasm_boot_info->module_entry_size < sizeof(boot_module_t)) {
        return -1;
    }
    if (index >= g_wasm_boot_info->module_count) {
        return -1;
    }

    const uint8_t* mods = (const uint8_t*)g_wasm_boot_info->modules;
    const boot_module_t* mod =
        (const boot_module_t*)(mods + index * g_wasm_boot_info->module_entry_size);
    if (!mod || mod->type != BOOT_MODULE_TYPE_WASMOS_APP || mod->base == 0 || mod->size == 0 ||
        mod->size > 0xFFFFFFFFULL) {
        return -1;
    }

    wasmos_app_desc_t desc;
    if (wasmos_app_parse(ptr_cast(uint8_t, mod->base), (uint32_t)mod->size, &desc) != 0) {
        return -1;
    }

    uint32_t copy_len = desc.name_len;
    if (copy_len >= out_len) {
        copy_len = out_len - 1;
    }
    for (uint32_t i = 0; i < copy_len; ++i) {
        out[i] = (char)desc.name[i];
    }
    out[copy_len] = '\0';
    if (out_name_len) {
        *out_name_len = desc.name_len;
    }
    return 0;
}

static int initfs_header_get(const wasmos_initfs_header_t** out_hdr, const uint8_t** out_base) {
    const wasmos_initfs_header_t* hdr = 0;
    const uint8_t* base = 0;
    uint64_t entries_bytes = 0;
    uint64_t entries_end = 0;

    if (!out_hdr || !out_base || !g_wasm_boot_info ||
        !(g_wasm_boot_info->flags & BOOT_INFO_FLAG_INITFS_PRESENT) || !g_wasm_boot_info->initfs ||
        g_wasm_boot_info->initfs_size < sizeof(wasmos_initfs_header_t)) {
        return -1;
    }

    base = (const uint8_t*)g_wasm_boot_info->initfs;
    hdr = (const wasmos_initfs_header_t*)base;
    if (memcmp(hdr->magic, WASMOS_INITFS_MAGIC, sizeof(hdr->magic)) != 0 ||
        hdr->version != WASMOS_INITFS_VERSION ||
        hdr->header_size < sizeof(wasmos_initfs_header_t) ||
        hdr->entry_size != sizeof(wasmos_initfs_entry_t)) {
        return -1;
    }
    entries_bytes = (uint64_t)hdr->entry_count * (uint64_t)hdr->entry_size;
    entries_end = (uint64_t)hdr->header_size + entries_bytes;
    if (entries_end > (uint64_t)g_wasm_boot_info->initfs_size) {
        return -1;
    }
    *out_hdr = hdr;
    *out_base = base;
    return 0;
}

static int initfs_entry_at(uint32_t index, wasmos_initfs_entry_t* out) {
    const wasmos_initfs_header_t* hdr = 0;
    const uint8_t* base = 0;
    const uint8_t* entries_base = 0;
    uint64_t payload_end = 0;
    if (!out || initfs_header_get(&hdr, &base) != 0) {
        return -1;
    }
    if (index >= hdr->entry_count) {
        return -1;
    }

    entries_base = base + hdr->header_size;

    const wasmos_initfs_entry_t* entry =
        (const wasmos_initfs_entry_t*)(entries_base + ((uint64_t)index * hdr->entry_size));
    payload_end = (uint64_t)entry->offset + (uint64_t)entry->size;
    if (payload_end > (uint64_t)g_wasm_boot_info->initfs_size) {
        return -1;
    }
    *out = *entry;
    return 0;
}

/* The overlay and DMA-region tables grow on demand (wasm_side_table_t).
 * A window that is not recorded is invisible to wasm_linear_window_overlaps, so a later
 * placement -- above all one reusing the window arena -- could land on it while it is
 * live. Every placement therefore claims its entry BEFORE it places and is refused
 * (WASMOS_ERR_LINMEM_UNTRACKED) when the table cannot grow; the claimed entry has size 0,
 * which the overlap checks ignore, until the placement records itself in it, and is
 * given back on every path that does not.
 *
 * *_reserve: claim an entry for `pid`; 0 when the table cannot grow.
 * wasm_dma_region_map_set: record the placed region in the claimed entry, or update an
 *   existing entry for the same window and give the claimed one back.
 * wasm_overlay_map_set_xfer: record a placed xfer-buffer window, with its authority and
 *   frame reference, in the claimed entry.
 * *_cancel: give back a claimed entry whose placement failed. */

/* The overlay id of a claimed entry; every tracking-id namespace leaves it unused. */
#define WASM_OVERLAY_PENDING_ID 0xFFFFFFFFu

static wasm_overlay_map_t* wasm_overlay_map_reserve(uint32_t pid) {
    list_iter_t it;
    ksync_spinlock_lock(&g_wasm_window_lock);
    wasm_overlay_map_t* slot = wasm_side_first(&g_wasm_overlay_maps, &it);
    while (slot && slot->valid) {
        slot = wasm_side_next(&it);
    }
    if (!slot) {
        slot = wasm_side_alloc(&g_wasm_overlay_maps);
    }
    if (slot) {
        slot->pid = pid;
        slot->overlay_id = WASM_OVERLAY_PENDING_ID;
        slot->offset = 0;
        slot->size = 0;
        slot->context_id = 0;
        slot->buffer_id = 0;
        slot->borrow_id = 0;
        slot->owner_epoch = 0;
        slot->writable = 0;
        slot->pages = 0;
        slot->phys_base = 0;
        slot->valid = 1;
    }
    ksync_spinlock_unlock(&g_wasm_window_lock);
    return slot;
}

/* Record a placed xfer-buffer window in its claimed entry, with the authority it
 * was mapped under and the frame reference it now holds. */
static void wasm_overlay_map_set_xfer(wasm_overlay_map_t* claimed, uint32_t overlay_id,
                                      uint32_t offset, uint32_t size, uint32_t context_id,
                                      uint32_t buffer_id, uint32_t borrow_id, uint32_t owner_epoch,
                                      uint8_t writable, uint64_t phys_base, uint32_t pages) {
    ksync_spinlock_lock(&g_wasm_window_lock);
    claimed->overlay_id = overlay_id;
    claimed->offset = offset;
    claimed->size = size;
    claimed->context_id = context_id;
    claimed->buffer_id = buffer_id;
    claimed->borrow_id = borrow_id;
    claimed->owner_epoch = owner_epoch;
    claimed->writable = writable;
    claimed->pages = pages;
    claimed->phys_base = phys_base;
    ksync_spinlock_unlock(&g_wasm_window_lock);
}

static void wasm_overlay_map_cancel(wasm_overlay_map_t* claimed) {
    ksync_spinlock_lock(&g_wasm_window_lock);
    claimed->valid = 0;
    ksync_spinlock_unlock(&g_wasm_window_lock);
}

static uint8_t wasm_overlay_map_overlaps_locked(uint32_t pid, uint32_t offset, uint32_t size) {
    uint64_t a0 = (uint64_t)offset;
    uint64_t a1 = a0 + (uint64_t)size;
    list_iter_t it1;
    for (wasm_overlay_map_t* slot = wasm_side_first(&g_wasm_overlay_maps, &it1); slot;
         slot = wasm_side_next(&it1)) {
        if (!slot->valid || slot->pid != pid || slot->size == 0) {
            continue;
        }
        uint64_t b0 = (uint64_t)slot->offset;
        uint64_t b1 = b0 + (uint64_t)slot->size;
        if (a0 < b1 && b0 < a1) {
            return 1;
        }
    }
    return 0;
}

/* A claimed entry has size 0 and no pages, so neither the overlap check nor the reap
 * path's page release acts on it. */
static wasm_dma_region_map_t* wasm_dma_region_map_reserve(uint32_t pid) {
    list_iter_t it;
    ksync_spinlock_lock(&g_wasm_window_lock);
    wasm_dma_region_map_t* slot = wasm_side_first(&g_wasm_dma_region_maps, &it);
    while (slot && slot->valid) {
        slot = wasm_side_next(&it);
    }
    if (!slot) {
        slot = wasm_side_alloc(&g_wasm_dma_region_maps);
    }
    if (slot) {
        slot->pid = pid;
        slot->offset = 0;
        slot->size = 0;
        slot->pages = 0;
        slot->phys_base = 0;
        slot->valid = 1;
    }
    ksync_spinlock_unlock(&g_wasm_window_lock);
    return slot;
}

static void wasm_dma_region_map_set(wasm_dma_region_map_t* claimed, uint32_t offset, uint32_t size,
                                    uint64_t phys_base, uint32_t pages) {
    ksync_spinlock_lock(&g_wasm_window_lock);
    list_iter_t it2;
    for (wasm_dma_region_map_t* slot = wasm_side_first(&g_wasm_dma_region_maps, &it2); slot;
         slot = wasm_side_next(&it2)) {
        if (slot != claimed && slot->valid && slot->pid == claimed->pid && slot->offset == offset &&
            slot->size != 0) {
            slot->size = size;
            slot->pages = pages;
            slot->phys_base = phys_base;
            claimed->valid = 0;
            ksync_spinlock_unlock(&g_wasm_window_lock);
            return;
        }
    }
    claimed->offset = offset;
    claimed->size = size;
    claimed->pages = pages;
    claimed->phys_base = phys_base;
    ksync_spinlock_unlock(&g_wasm_window_lock);
}

static void wasm_dma_region_map_cancel(wasm_dma_region_map_t* claimed) {
    ksync_spinlock_lock(&g_wasm_window_lock);
    claimed->valid = 0;
    ksync_spinlock_unlock(&g_wasm_window_lock);
}

static uint8_t wasm_dma_region_map_overlaps_locked(uint32_t pid, uint32_t offset, uint32_t size) {
    uint64_t a0 = (uint64_t)offset;
    uint64_t a1 = a0 + (uint64_t)size;
    list_iter_t it3;
    for (wasm_dma_region_map_t* slot = wasm_side_first(&g_wasm_dma_region_maps, &it3); slot;
         slot = wasm_side_next(&it3)) {
        if (!slot->valid || slot->pid != pid || slot->size == 0) {
            continue;
        }
        uint64_t b0 = (uint64_t)slot->offset;
        uint64_t b1 = b0 + (uint64_t)slot->size;
        if (a0 < b1 && b0 < a1) {
            return 1;
        }
    }
    return 0;
}

static uint8_t wasm_linear_window_overlaps(uint32_t pid, uint32_t offset, uint32_t size) {
    ksync_spinlock_lock(&g_wasm_window_lock);
    uint8_t overlaps = wasm_overlay_map_overlaps_locked(pid, offset, size) ||
                       wasm_dma_region_map_overlaps_locked(pid, offset, size);
    ksync_spinlock_unlock(&g_wasm_window_lock);
    return overlaps;
}

/* Take an xfer window out of its process: the user-window pages point at the
 * guest's own slot frames again, with the contents they had before the map
 * (wasm3_linmem_restore_window, which shoots the TLBs down on every CPU), then
 * the window's frame reference is dropped and its entry freed. Works for any
 * process, not only the caller. Returns 0, or -1 when the pages could not be
 * restored; the window then stays mapped, pinned and tracked, because dropping
 * the reference would leave live PTEs on frames the allocator may reuse.
 * Caller holds g_wasm_window_lock. */
static int wasm_xfer_window_detach_locked(wasm_overlay_map_t* slot) {
    if (slot->size != 0) {
        /* Region page 0 is the M3MemoryHeader page: guest offset 0 is page 1. */
        const uint64_t from_page = ((uint64_t)slot->offset >> 12) + 1u;
        const uint64_t to_page = from_page + (((uint64_t)slot->size + 0xFFFULL) >> 12);
        if (wasm3_linmem_restore_window(slot->pid, from_page, to_page) != 0) {
            return -1;
        }
    }
    if (slot->phys_base != 0) {
        pfa_free_pages(slot->phys_base, slot->pages);
    }
    slot->phys_base = 0;
    slot->valid = 0;
    return 0;
}

/* xfer_buffer_revoke_hook_t for wasm3 (installed by kernel_init_runtime):
 * detach every xfer window over `buffer_id` (every object for 0), in any
 * process, whose authority xfer_buffer_cpu_authorized no longer confirms. */
void wasm_xfer_windows_revoked(uint32_t buffer_id) {
    ksync_spinlock_lock(&g_wasm_window_lock);
    list_iter_t it4;
    for (wasm_overlay_map_t* slot = wasm_side_first(&g_wasm_overlay_maps, &it4); slot;
         slot = wasm_side_next(&it4)) {
        if (!slot->valid || slot->phys_base == 0 ||
            (buffer_id != 0 && slot->buffer_id != buffer_id)) {
            continue;
        }
        if (xfer_buffer_cpu_authorized(
                slot->buffer_id, slot->borrow_id, slot->owner_epoch, slot->context_id)) {
            continue;
        }
        if (wasm_xfer_window_detach_locked(slot) != 0) {
            klog_printf("[wasm3] xfer window of pid %u over buffer %u not detached\n",
                        (unsigned)slot->pid,
                        (unsigned)slot->buffer_id);
        }
    }
    ksync_spinlock_unlock(&g_wasm_window_lock);
}

/* Forget the xfer windows of a process whose address space is going away and
 * drop their frame references; the page tables that name the frames are
 * destroyed with the context, so nothing is restored. Runs from process_reap
 * before xfer_buffer_drop_context, so the revoke that teardown triggers never
 * edits the dying context. */
void wasm_xfer_windows_release_pid(uint32_t pid) {
    if (pid == 0) {
        return;
    }
    ksync_spinlock_lock(&g_wasm_window_lock);
    list_iter_t it5;
    for (wasm_overlay_map_t* slot = wasm_side_first(&g_wasm_overlay_maps, &it5); slot;
         slot = wasm_side_next(&it5)) {
        if (slot->valid && slot->pid == pid && slot->phys_base != 0) {
            pfa_free_pages(slot->phys_base, slot->pages);
            slot->phys_base = 0;
            slot->valid = 0;
        }
    }
    ksync_spinlock_unlock(&g_wasm_window_lock);
}

/* Reclaim every per-pid side-table resource of a reaped process: the phys_map window
 * records, the driver DMA regions (whose pages are returned to the PFA), the xfer-buffer
 * overlay tracking entries, the
 * IPC last-message and FS-peer slots, and the per-process block buffer (also returned to
 * the PFA).  The page-table mappings themselves are torn down with the address space, so
 * nothing is unmapped here.  A pid of 0 is ignored.  Safe to call for a pid that owns none
 * of these.
 *
 * Each entry found is freed for reuse. Pids are never reused, so an entry this missed
 * would stay taken for the life of the kernel. */
void wasm3_release_pid(uint32_t pid) {
    if (pid == 0) {
        return;
    }
    linmem_arena_release_pid(pid);
    /* phys_map windows live only in the process's own address space, which is
     * torn down with it; the records are all that is left to drop. */
    phys_map_window_release_pid(pid, 0);
    ksync_spinlock_lock(&g_wasm_window_lock);
    list_iter_t it6;
    for (wasm_dma_region_map_t* slot = wasm_side_first(&g_wasm_dma_region_maps, &it6); slot;
         slot = wasm_side_next(&it6)) {
        if (!slot->valid || slot->pid != pid) {
            continue;
        }
        if (slot->phys_base != 0 && slot->pages != 0) {
            pfa_free_pages(slot->phys_base, (uint64_t)slot->pages);
        }
        slot->pid = 0;
        slot->offset = 0;
        slot->size = 0;
        slot->pages = 0;
        slot->phys_base = 0;
        slot->valid = 0;
    }
    list_iter_t overlay_it;
    for (wasm_overlay_map_t* slot = wasm_side_first(&g_wasm_overlay_maps, &overlay_it); slot;
         slot = wasm_side_next(&overlay_it)) {
        if (slot->pid == pid) {
            if (slot->valid && slot->phys_base != 0) {
                pfa_free_pages(slot->phys_base, slot->pages);
                slot->phys_base = 0;
            }
            slot->pid = 0;
            slot->overlay_id = 0;
            slot->offset = 0;
            slot->size = 0;
            slot->valid = 0;
        }
    }
    ksync_spinlock_unlock(&g_wasm_window_lock);
    /* Reclaim the per-pid block buffer.  The slot is cleared under the side-table
     * lock before the owner's reference is dropped, so a concurrent cross-process
     * copy either finds no slot or holds its own pin (wasm_block_slot_phys_is_live). */
    uint64_t block_phys = 0;
    ksync_spinlock_lock(&g_wasm_side_table_lock);
    list_iter_t side_it;
    for (wasm_ipc_last_slot_t* last = wasm_side_first(&g_wasm_last_slots, &side_it); last;
         last = wasm_side_next(&side_it)) {
        if (last->pid == pid) {
            last->pid = 0;
            last->valid = 0;
        }
    }
    for (wasm_fs_peer_slot_t* peer = wasm_side_first(&g_wasm_fs_peer_slots, &side_it); peer;
         peer = wasm_side_next(&side_it)) {
        if (peer->pid == pid) {
            peer->pid = 0;
            peer->valid = 0;
            peer->peer_context_id = 0;
        }
    }
    for (wasm_block_slot_t* block = wasm_side_first(&g_wasm_block_slots, &side_it); block;
         block = wasm_side_next(&side_it)) {
        if (block->pid == pid) {
            block_phys = block->buffer_phys;
            block->pid = 0;
            block->buffer_phys = 0;
            block->map_offset = 0;
            break;
        }
    }
    ksync_spinlock_unlock(&g_wasm_side_table_lock);
    if (block_phys != 0) {
        pfa_free_pages(block_phys, WASM_BLOCK_BUFFER_PAGES);
    }
}

wasm_ipc_last_slot_t* wasm_ipc_slot_for_pid(uint32_t pid) {
    wasm_ipc_last_slot_t* empty = 0;
    wasm_ipc_last_slot_t* slot = 0;

    if (pid == 0) {
        return 0;
    }

    ksync_spinlock_lock(&g_wasm_side_table_lock);
    list_iter_t it;
    for (wasm_ipc_last_slot_t* e = wasm_side_first(&g_wasm_last_slots, &it); e;
         e = wasm_side_next(&it)) {
        if (e->pid == pid) {
            slot = e;
            break;
        }
        if (!empty && e->pid == 0) {
            empty = e;
        }
    }
    if (!slot && !empty) {
        empty = wasm_side_alloc(&g_wasm_last_slots);
    }

    if (!slot && empty) {
        empty->pid = pid;
        empty->valid = 0;
        slot = empty;
    }
    ksync_spinlock_unlock(&g_wasm_side_table_lock);
    return slot;
}

static wasm_block_slot_t* wasm_block_slot_for_pid(uint32_t pid) {
    wasm_block_slot_t* empty = 0;
    wasm_block_slot_t* slot = 0;

    if (pid == 0) {
        return 0;
    }

    ksync_spinlock_lock(&g_wasm_side_table_lock);
    list_iter_t it;
    for (wasm_block_slot_t* e = wasm_side_first(&g_wasm_block_slots, &it); e;
         e = wasm_side_next(&it)) {
        if (e->pid == pid) {
            slot = e;
            break;
        }
        if (!empty && e->pid == 0) {
            empty = e;
        }
    }
    if (!slot && !empty) {
        empty = wasm_side_alloc(&g_wasm_block_slots);
    }

    if (!slot && empty) {
        empty->pid = pid;
        empty->buffer_phys = 0;
        empty->map_offset = 0;
        slot = empty;
    }
    ksync_spinlock_unlock(&g_wasm_side_table_lock);
    return slot;
}

/* Report whether phys names the base of a live block buffer owned by ANY pid.
 * copy/write are called cross-process: a block server accesses a client's
 * buffer by the physical address the client handed over via IPC, so the owning
 * slot is usually not the caller's.  Matching phys against a live slot is what
 * bounds the hostcall to real 8 KiB block buffers instead of arbitrary physical
 * memory.  Returns 1 if a live slot matches, 0 otherwise.
 *
 * With `pin` set, a match also takes a frame reference (pfa_pin_pages) under the
 * same lock wasm3_release_pid clears the slot under, so the owner's reap either
 * clears the slot first (no match) or frees only its own reference afterwards;
 * the caller's frames stay allocated until it calls wasm_block_unpin. Lock
 * order: g_wasm_side_table_lock, then the frame allocator's, which never calls
 * back here. */
static int wasm_block_slot_phys_is_live(uint64_t phys, int pin) {
    int found = 0;
    if (phys == 0) {
        return 0;
    }
    ksync_spinlock_lock(&g_wasm_side_table_lock);
    list_iter_t it;
    for (wasm_block_slot_t* block = wasm_side_first(&g_wasm_block_slots, &it); block;
         block = wasm_side_next(&it)) {
        if (block->pid != 0 && block->buffer_phys == phys) {
            if (pin) {
                pfa_pin_pages(phys, WASM_BLOCK_BUFFER_PAGES);
            }
            found = 1;
            break;
        }
    }
    ksync_spinlock_unlock(&g_wasm_side_table_lock);
    return found;
}

static void wasm_block_unpin(uint64_t phys) {
    pfa_free_pages(phys, WASM_BLOCK_BUFFER_PAGES);
}

/* Contract in wasm3/link_ipc.h. */
int current_process_context(uint32_t* out_context_id) {
    uint32_t pid = process_current_pid();
    process_t* proc = process_get(pid);

    if (!proc || !out_context_id) {
        return -1;
    }

    *out_context_id = proc->context_id;
    return 0;
}

/* Translate a wasm32 linear-memory offset into the caller's user virtual address, bounding
 * [offset, offset+span) against the MEM_REGION_WASM_LINEAR region of context_id.  The result
 * is a VA in that context's address space -- not a host pointer and not valid from another
 * CR3.  Returns 0 and stores the VA, or -1 for a zero context/span, a context or region that
 * cannot be resolved, or a range that leaves the region's data area. */
static int wasm_user_va_from_offset(uint32_t context_id, uint32_t offset, uint32_t span,
                                    uint64_t* out_user_va) {
    if (context_id == 0 || span == 0 || !out_user_va) {
        return -1;
    }
    mm_context_t* ctx = mm_context_get(context_id);
    if (!ctx) {
        return -1;
    }
    mem_region_t linear = {0};
    if (mm_context_region_for_type(ctx, MEM_REGION_WASM_LINEAR, &linear) != 0) {
        return -1;
    }
    uint64_t off = (uint64_t)offset;
    uint64_t len = (uint64_t)span;
    /* Guest offset 0 lives at region page 1: page 0 holds the M3MemoryHeader
     * (the interpreter's `mallocated`).  Shift the user VA by one page and bound
     * against the data area (region size minus the header page) so overlays,
     * copy helpers and the interpreter all resolve the same address. */
    if (linear.size < 0x1000ULL) {
        return -1;
    }
    uint64_t data_size = linear.size - 0x1000ULL;
    if (off > data_size || len > (data_size - off)) {
        return -1;
    }
    *out_user_va = linear.base + 0x1000ULL + off;
    return 0;
}

/* Same translation as wasm_user_va_from_offset, but starting from the host pointer
 * m3ApiGetArgMem produced: host_ptr is recovered as an offset relative to mem_base (the
 * interpreter's linear-memory base, m3_GetMemory) and re-resolved to a user VA.  This is what
 * makes a guest pointer safe to hand to mm_copy_*: the offset is bounded against mem_size
 * here and against the region and its permissions by the caller.  Returns 0 and stores the
 * VA, or -1 on a null/short argument or a range leaving linear memory. */
static int wasm_user_va_from_host_ptr(uint32_t context_id, const uint8_t* mem_base,
                                      uint64_t mem_size, const void* host_ptr, uint32_t span,
                                      uint64_t* out_user_va) {
    if (!mem_base || !host_ptr || span == 0 || !out_user_va) {
        return -1;
    }
    const uint8_t* ptr = (const uint8_t*)host_ptr;
    if (ptr < mem_base) {
        return -1;
    }
    uint64_t off = (uint64_t)(ptr - mem_base);
    if (off > mem_size || (uint64_t)span > (mem_size - off)) {
        return -1;
    }
    return wasm_user_va_from_offset(context_id, (uint32_t)off, span, out_user_va);
}

/* io.port, io.mmio and irq use allowlist-based policy: a process may have the
 * general capability but be denied a specific port/line.  Denial is an expected
 * normal outcome (probe-and-skip), not a security violation, so policy_authorize
 * is used (returns -1, caller decides how to handle). */
static int require_io_capability(uint32_t context_id, uint16_t port, uint32_t width) {
    return policy_authorize_io(context_id, port, width);
}

static int require_mmio_capability(uint32_t context_id) {
    return policy_authorize(context_id, POLICY_ACTION_MMIO_MAP, 0);
}

static int require_dma_capability(uint32_t context_id) {
    return policy_authorize(context_id, POLICY_ACTION_DMA_BUFFER, 0);
}

static int require_irq_route_capability(uint32_t context_id) {
    return policy_authorize(context_id, POLICY_ACTION_IRQ_CONTROL, 0);
}

/* system.control is binary: any denial means the process must not be calling
 * this.  policy_require kills the process instead of returning a silent -1. */
static int require_system_control_capability(uint32_t context_id) {
    return policy_require(context_id, POLICY_ACTION_SYSTEM_CONTROL, 0);
}

wasm_fs_peer_slot_t* wasm_fs_peer_slot_for_pid(uint32_t pid) {
    wasm_fs_peer_slot_t* empty = 0;
    wasm_fs_peer_slot_t* slot = 0;

    if (pid == 0) {
        return 0;
    }

    ksync_spinlock_lock(&g_wasm_side_table_lock);
    list_iter_t it;
    for (wasm_fs_peer_slot_t* e = wasm_side_first(&g_wasm_fs_peer_slots, &it); e;
         e = wasm_side_next(&it)) {
        if (e->pid == pid) {
            slot = e;
            break;
        }
        if (!empty && e->pid == 0) {
            empty = e;
        }
    }
    if (!slot && !empty) {
        empty = wasm_side_alloc(&g_wasm_fs_peer_slots);
    }

    if (!slot && empty) {
        empty->pid = pid;
        empty->valid = 0;
        empty->peer_context_id = 0;
        slot = empty;
    }
    ksync_spinlock_unlock(&g_wasm_side_table_lock);
    return slot;
}

/* Whether the calling context may own/lend transfer buffers. Owning a transfer
 * buffer is like opening a file descriptor: any real process may acquire, borrow
 * and release one so it can move IPC payloads. The DMA capability is enforced
 * separately at dma_map_borrow (require_dma_capability), so this does not gate
 * on CAP_DMA_BUFFER or the fs-manager name. */
static int wasm_buffer_role_allowed(uint32_t context_id, const process_t* proc) {
    (void)context_id;
    return proc != NULL;
}

/* acquire: create a buffer object owned by the caller; returns the buffer_id
 * userspace carries back (like a file descriptor), or a negative object status. */
static int32_t wasm_buffer_acquire_impl(int32_t kind, int32_t minimum_size) {
    uint32_t context_id = 0;
    process_t* proc = process_get(process_current_pid());
    xfer_buffer_owner_t owner;
    int rc = 0;

    if (kind != (int32_t)BUFFER_KIND_TRANSFER) {
        return WASMOS_ERR_XFER_BUFFER_INVALID_KIND;
    }
    if (minimum_size <= 0) {
        return WASMOS_ERR_XFER_BUFFER_INVALID_SIZE;
    }
    if (current_process_context(&context_id) != 0) {
        return WASMOS_ERR_XFER_BUFFER_INVALID_CONTEXT;
    }
    if (!wasm_buffer_role_allowed(context_id, proc)) {
        return WASMOS_ERR_XFER_BUFFER_NO_ACCESS;
    }
    rc = xfer_buffer_acquire((uint32_t)kind, context_id, (uint32_t)minimum_size, &owner);
    if (rc != WASMOS_ERR_NONE) {
        return rc;
    }
    return (int32_t)owner.buffer.buffer_id;
}

/* spawn_info_buffer: return the calling process's spawn-info buffer_id (0 if
 * none). The child reads its wasmos_spawn_info_t header + args blob from it. */
static int32_t wasm_spawn_info_buffer_impl(void) {
    process_t* proc = process_get(process_current_pid());
    if (!proc) {
        return 0;
    }
    return (int32_t)proc->spawn_info_buffer_id;
}

/* borrow: caller borrows object buffer_id owned by the context that owns
 * source_endpoint; returns the borrow_id, or a negative object status. */
static int32_t wasm_buffer_borrow_impl(int32_t kind, int32_t grantee_endpoint, int32_t buffer_id,
                                       int32_t flags) {
    uint32_t context_id = 0; /* caller == the OWNER assigning the grant */
    uint32_t grantee_context = 0;
    process_t* proc = process_get(process_current_pid());
    xfer_buffer_t key;
    xfer_buffer_owner_t owner;
    xfer_buffer_borrow_t out;
    int rc = 0;

    if (kind != (int32_t)BUFFER_KIND_TRANSFER) {
        return WASMOS_ERR_XFER_BUFFER_INVALID_KIND;
    }
    if (buffer_id <= 0) {
        return WASMOS_ERR_XFER_BUFFER_NOT_FOUND;
    }
    if (flags <= 0 || (flags & ~0x3) != 0) {
        return WASMOS_ERR_XFER_BUFFER_INVALID_FLAGS;
    }
    if (current_process_context(&context_id) != 0) {
        return WASMOS_ERR_XFER_BUFFER_INVALID_CONTEXT;
    }
    if (!wasm_buffer_role_allowed(context_id, proc)) {
        return WASMOS_ERR_XFER_BUFFER_NO_ACCESS;
    }
    /* Owner-driven grant: the caller must own buffer_id and names the grantee by
     * an endpoint it owns. This is where access rights are assigned. */
    if (ipc_endpoint_owner((uint32_t)grantee_endpoint, &grantee_context) != IPC_OK ||
        grantee_context == 0) {
        return WASMOS_ERR_XFER_BUFFER_INVALID_CONTEXT;
    }
    key.kind = (uint32_t)kind;
    key.buffer_id = (uint32_t)buffer_id;
    key.size_bytes = 0u;
    rc = xfer_buffer_get_owned(&key, context_id, &owner); /* caller must be owner */
    if (rc != WASMOS_ERR_NONE) {
        return rc;
    }
    rc = xfer_buffer_borrow(&owner, grantee_context, (uint32_t)flags, &out);
    if (rc != WASMOS_ERR_NONE) {
        return rc;
    }
    return (int32_t)out.borrow_id;
}

/* reborrow: a current borrower extends a (rights-narrowed) sub-grant of its own
 * borrow to the context that owns grantee_endpoint. The caller must hold the
 * borrow named by borrow_id; requested flags must be a subset of that borrow's
 * rights. Returns the new borrow_id (the downstream grantee's handle). */
static int32_t wasm_buffer_reborrow_impl(int32_t kind, int32_t grantee_endpoint, int32_t borrow_id,
                                         int32_t flags) {
    uint32_t context_id = 0; /* caller == an existing borrower */
    uint32_t grantee_context = 0;
    xfer_buffer_borrow_t upstream;
    xfer_buffer_borrow_t out;
    int rc = 0;

    if (kind != (int32_t)BUFFER_KIND_TRANSFER) {
        return WASMOS_ERR_XFER_BUFFER_INVALID_KIND;
    }
    if (borrow_id <= 0) {
        return WASMOS_ERR_XFER_BUFFER_INACTIVE_BORROW;
    }
    if (flags <= 0 || (flags & ~0x3) != 0) {
        return WASMOS_ERR_XFER_BUFFER_INVALID_FLAGS;
    }
    if (current_process_context(&context_id) != 0) {
        return WASMOS_ERR_XFER_BUFFER_INVALID_CONTEXT;
    }
    if (ipc_endpoint_owner((uint32_t)grantee_endpoint, &grantee_context) != IPC_OK ||
        grantee_context == 0) {
        return WASMOS_ERR_XFER_BUFFER_INVALID_CONTEXT;
    }
    /* Resolve the caller's own upstream borrow, then sub-grant it. */
    rc = xfer_buffer_get_borrowed((uint32_t)borrow_id, context_id, &upstream, 0);
    if (rc != WASMOS_ERR_NONE) {
        return rc;
    }
    rc = xfer_buffer_reborrow(&upstream, grantee_context, (uint32_t)flags, &out);
    if (rc != WASMOS_ERR_NONE) {
        return rc;
    }
    return (int32_t)out.borrow_id;
}

/* release: the owner destroys its own object named by buffer_id. */
static int32_t wasm_buffer_release_impl(int32_t kind, int32_t buffer_id) {
    uint32_t context_id = 0;
    process_t* proc = process_get(process_current_pid());
    xfer_buffer_t key;
    xfer_buffer_owner_t owner;
    int rc = 0;

    if (kind != (int32_t)BUFFER_KIND_TRANSFER) {
        return WASMOS_ERR_XFER_BUFFER_INVALID_KIND;
    }
    if (buffer_id <= 0) {
        return WASMOS_ERR_XFER_BUFFER_NOT_FOUND;
    }
    if (current_process_context(&context_id) != 0) {
        return WASMOS_ERR_XFER_BUFFER_INVALID_CONTEXT;
    }
    if (!wasm_buffer_role_allowed(context_id, proc)) {
        return WASMOS_ERR_XFER_BUFFER_NO_ACCESS;
    }
    key.kind = (uint32_t)kind;
    key.buffer_id = (uint32_t)buffer_id;
    key.size_bytes = 0u;
    rc = xfer_buffer_get_owned(&key, context_id, &owner);
    if (rc != WASMOS_ERR_NONE) {
        return rc;
    }
    return xfer_buffer_release_owned(&owner);
}

/* unborrow: the GRANTOR (lender) of a (re)borrow drops it, cascading downstream.
 * Owner-push: only whoever created the borrow (its lender) may unborrow it —
 * resolved via get_lent, not get_borrowed. */
static int32_t wasm_buffer_unborrow_impl(int32_t borrow_id) {
    uint32_t context_id = 0;
    xfer_buffer_borrow_t borrow;
    int rc = 0;

    if (borrow_id <= 0) {
        return WASMOS_ERR_XFER_BUFFER_INACTIVE_BORROW;
    }
    if (current_process_context(&context_id) != 0) {
        return WASMOS_ERR_XFER_BUFFER_INVALID_CONTEXT;
    }
    rc = xfer_buffer_get_lent((uint32_t)borrow_id, context_id, &borrow);
    if (rc != WASMOS_ERR_NONE) {
        return rc;
    }
    return xfer_buffer_unborrow(&borrow);
}

/* BUFFER_KIND_TRANSFER-only form of buffer_acquire; contract at wasm_buffer_acquire_impl. */
m3ApiRawFunction(wasmos_xfer_buffer_acquire) {
    m3ApiReturnType(int32_t) m3ApiGetArg(int32_t, minimum_size)
        m3ApiReturn(wasm_buffer_acquire_impl((int32_t)BUFFER_KIND_TRANSFER, minimum_size));
}

m3ApiRawFunction(wasmos_spawn_info_buffer) {
    m3ApiReturnType(int32_t) m3ApiReturn(wasm_spawn_info_buffer_impl());
}

/* BUFFER_KIND_TRANSFER-only form of buffer_borrow; contract at wasm_buffer_borrow_impl. */
m3ApiRawFunction(wasmos_xfer_buffer_borrow) {
    m3ApiReturnType(int32_t) m3ApiGetArg(int32_t, grantee_endpoint) m3ApiGetArg(int32_t, buffer_id)
        m3ApiGetArg(int32_t, flags) m3ApiReturn(wasm_buffer_borrow_impl(
            (int32_t)BUFFER_KIND_TRANSFER, grantee_endpoint, buffer_id, flags));
}

/* BUFFER_KIND_TRANSFER-only form of buffer_reborrow; contract at wasm_buffer_reborrow_impl. */
m3ApiRawFunction(wasmos_xfer_buffer_reborrow) {
    m3ApiReturnType(int32_t) m3ApiGetArg(int32_t, grantee_endpoint) m3ApiGetArg(int32_t, borrow_id)
        m3ApiGetArg(int32_t, flags) m3ApiReturn(wasm_buffer_reborrow_impl(
            (int32_t)BUFFER_KIND_TRANSFER, grantee_endpoint, borrow_id, flags));
}

/* BUFFER_KIND_TRANSFER-only form of buffer_release; contract at wasm_buffer_release_impl. */
m3ApiRawFunction(wasmos_xfer_buffer_release) {
    m3ApiReturnType(int32_t) m3ApiGetArg(int32_t, buffer_id)
        m3ApiReturn(wasm_buffer_release_impl((int32_t)BUFFER_KIND_TRANSFER, buffer_id));
}

/* Identical to wasmos_buffer_unborrow -- unborrow names a (re)borrow, which already implies
 * its kind, so the two host calls differ only in name.  Contract at
 * wasm_buffer_unborrow_impl. */
m3ApiRawFunction(wasmos_xfer_buffer_unborrow) {
    m3ApiReturnType(int32_t) m3ApiGetArg(int32_t, borrow_id)
        m3ApiReturn(wasm_buffer_unborrow_impl(borrow_id));
}

m3ApiRawFunction(wasmos_buffer_acquire) {
    m3ApiReturnType(int32_t) m3ApiGetArg(int32_t, kind) m3ApiGetArg(int32_t, minimum_size)
        m3ApiReturn(wasm_buffer_acquire_impl(kind, minimum_size));
}

m3ApiRawFunction(wasmos_buffer_borrow) {
    m3ApiReturnType(int32_t) m3ApiGetArg(int32_t, kind) m3ApiGetArg(int32_t, grantee_endpoint)
        m3ApiGetArg(int32_t, buffer_id) m3ApiGetArg(int32_t, flags)
            m3ApiReturn(wasm_buffer_borrow_impl(kind, grantee_endpoint, buffer_id, flags));
}

m3ApiRawFunction(wasmos_buffer_reborrow) {
    m3ApiReturnType(int32_t) m3ApiGetArg(int32_t, kind) m3ApiGetArg(int32_t, grantee_endpoint)
        m3ApiGetArg(int32_t, borrow_id) m3ApiGetArg(int32_t, flags)
            m3ApiReturn(wasm_buffer_reborrow_impl(kind, grantee_endpoint, borrow_id, flags));
}

m3ApiRawFunction(wasmos_buffer_release) {
    m3ApiReturnType(int32_t) m3ApiGetArg(int32_t, kind) m3ApiGetArg(int32_t, buffer_id)
        m3ApiReturn(wasm_buffer_release_impl(kind, buffer_id));
}

m3ApiRawFunction(wasmos_buffer_unborrow) {
    m3ApiReturnType(int32_t) m3ApiGetArg(int32_t, borrow_id)
        m3ApiReturn(wasm_buffer_unborrow_impl(borrow_id));
}

static wasmos_error_code_t wasm_block_buffer_validate_args(int32_t phys, int32_t len,
                                                           int32_t offset) {
    /* phys must name a live block buffer, and the access must stay within that
     * buffer's fixed 8 KiB window.  Without this a guest could pass an arbitrary
     * phys and read/write any physical address below 4 GiB. */
    if (!wasm_block_slot_phys_is_live((uint64_t)(uint32_t)phys, 0)) {
        return WASMOS_ERR_BLOCK_NO_SLOT;
    }
    /* The guest's int32 arguments are zero-extended, so a negative length
     * arrives as a large positive one and the range test refuses it. */
    return block_buffer_check_range((uint64_t)(uint32_t)offset,
                                    (uint64_t)(uint32_t)len,
                                    (uint64_t)WASM_BLOCK_BUFFER_SIZE_BYTES);
}

/* Return the physical address of the calling process's 8 KiB (2-page) block buffer,
 * allocating it below BLOCK_BUFFER_PHYS_LIMIT (2 GiB) on first use.  Idempotent: the slot is
 * per-pid and the same address is returned for the process's lifetime; the pages are freed by
 * wasm3_release_pid.  Returns the address as a positive i32, WASMOS_ERR_BLOCK_NO_SLOT when
 * the process has no slot, WASMOS_ERR_BLOCK_NO_BACKING when the pages could not be allocated,
 * or block_buffer_check_phys's code when the allocated address cannot be expressed on the
 * shared i32 -- on that path the pages stay recorded in the slot and are reclaimed at reap. */
m3ApiRawFunction(wasmos_block_buffer_phys) {
    m3ApiReturnType(int32_t) uint32_t pid = process_current_pid();
    wasm_block_slot_t* slot = wasm_block_slot_for_pid(pid);

    if (!slot) {
        m3ApiReturn(WASMOS_ERR_BLOCK_NO_SLOT);
    }
    if (slot->buffer_phys == 0) {
        /* Below 2 GiB, not 4: the address is returned on the same i32 that
         * carries the error codes, so bit 31 must stay clear. */
        uint64_t phys = pfa_alloc_pages_below(WASM_BLOCK_BUFFER_PAGES, BLOCK_BUFFER_PHYS_LIMIT);
        if (!phys) {
            m3ApiReturn(WASMOS_ERR_BLOCK_NO_BACKING);
        }
        slot->buffer_phys = phys;
    }

    wasmos_error_code_t phys_rc = block_buffer_check_phys(slot->buffer_phys);
    if (phys_rc != WASMOS_OK) {
        m3ApiReturn(phys_rc);
    }
    m3ApiReturn((int32_t)slot->buffer_phys);
}

/* Copy `len` bytes out of the block buffer whose physical base is `phys`, starting at
 * `offset`, into the caller's linear memory at `ptr`.  `phys` may name the block buffer of any
 * live process, which is what lets a block server fill a client's buffer; it is validated
 * against the live slots so it cannot name arbitrary physical memory.  `ptr` is a wasm32
 * linear-memory offset written by the kernel; a range outside linear memory TRAPS the module
 * via m3ApiCheckMem rather than returning a code.  Returns 0 on success,
 * WASMOS_ERR_BLOCK_NO_SLOT for an unknown `phys`, WASMOS_ERR_BLOCK_RANGE when
 * [offset, offset+len) leaves the 8 KiB window (a negative `len`/`offset` arrives
 * zero-extended and is refused here), WASMOS_ERR_KERNEL_BAD_POINTER when the destination is
 * not writable by the caller, WASMOS_ERR_KERNEL_NO_CALLER, or
 * WASMOS_ERR_KERNEL_COPY_FAILED. */
m3ApiRawFunction(wasmos_block_buffer_copy) {
    m3ApiReturnType(int32_t) m3ApiGetArg(int32_t, phys) m3ApiGetArgMem(uint8_t*, ptr)
        m3ApiGetArg(int32_t, len) m3ApiGetArg(int32_t, offset)

            wasmos_error_code_t rc = wasm_block_buffer_validate_args(phys, len, offset);
    if (rc != WASMOS_OK) {
        m3ApiReturn(rc);
    }
    m3ApiCheckMem(ptr, (uint32_t)len);
    process_t* proc = process_get(process_current_pid());
    if (!proc || proc->context_id == 0) {
        m3ApiReturn(WASMOS_ERR_KERNEL_NO_CALLER);
    }
    uint64_t ptr_user = 0;
    if (wasm_user_va_from_host_ptr(proc->context_id,
                                   (const uint8_t*)_mem,
                                   (uint64_t)m3_GetMemorySize(runtime),
                                   ptr,
                                   (uint32_t)len,
                                   &ptr_user) != 0 ||
        mm_user_range_permitted(
            proc->context_id, ptr_user, (uint64_t)(uint32_t)len, MEM_REGION_FLAG_WRITE) != 0) {
        m3ApiReturn(WASMOS_ERR_KERNEL_BAD_POINTER);
    }

    /* Pinned for the copy: the buffer usually belongs to another process, which
     * may be reaped meanwhile. */
    if (!wasm_block_slot_phys_is_live((uint64_t)(uint32_t)phys, 1)) {
        m3ApiReturn(WASMOS_ERR_BLOCK_NO_SLOT);
    }
    const uint8_t* src = ptr_cast(uint8_t, ((uint32_t)phys + (uint32_t)offset));
    int copy_rc = wasm_copy_to_user_bytes(proc->context_id, ptr_user, src, (uint32_t)len);
    wasm_block_unpin((uint64_t)(uint32_t)phys);
    if (copy_rc != 0) {
        m3ApiReturn(WASMOS_ERR_KERNEL_COPY_FAILED);
    }
    m3ApiReturn(0);
}

/* Copy `len` bytes from the caller's linear memory at `ptr` into the block buffer whose
 * physical base is `phys`, starting at `offset`.  Mirror of wasmos_block_buffer_copy: same
 * `phys` validation and same trap-on-out-of-range behaviour for `ptr`, except that `ptr` is
 * read (MEM_REGION_FLAG_READ) and the payload moves through a 256-byte stack bounce buffer in
 * <= 256-byte chunks.  Returns 0 on success, else WASMOS_ERR_BLOCK_NO_SLOT,
 * WASMOS_ERR_BLOCK_RANGE, WASMOS_ERR_KERNEL_BAD_POINTER, WASMOS_ERR_KERNEL_NO_CALLER, or
 * WASMOS_ERR_KERNEL_COPY_FAILED. */
m3ApiRawFunction(wasmos_block_buffer_write) {
    m3ApiReturnType(int32_t) m3ApiGetArg(int32_t, phys) m3ApiGetArgMem(const uint8_t*, ptr)
        m3ApiGetArg(int32_t, len) m3ApiGetArg(int32_t, offset)

            wasmos_error_code_t rc = wasm_block_buffer_validate_args(phys, len, offset);
    if (rc != WASMOS_OK) {
        m3ApiReturn(rc);
    }
    m3ApiCheckMem(ptr, (uint32_t)len);
    process_t* proc = process_get(process_current_pid());
    if (!proc || proc->context_id == 0) {
        m3ApiReturn(WASMOS_ERR_KERNEL_NO_CALLER);
    }
    uint64_t ptr_user = 0;
    if (wasm_user_va_from_host_ptr(proc->context_id,
                                   (const uint8_t*)_mem,
                                   (uint64_t)m3_GetMemorySize(runtime),
                                   ptr,
                                   (uint32_t)len,
                                   &ptr_user) != 0 ||
        mm_user_range_permitted(
            proc->context_id, ptr_user, (uint64_t)(uint32_t)len, MEM_REGION_FLAG_READ) != 0) {
        m3ApiReturn(WASMOS_ERR_KERNEL_BAD_POINTER);
    }

    /* Pinned for the copy, as in wasmos_block_buffer_copy. */
    if (!wasm_block_slot_phys_is_live((uint64_t)(uint32_t)phys, 1)) {
        m3ApiReturn(WASMOS_ERR_BLOCK_NO_SLOT);
    }
    uint8_t* dst = ptr_cast(uint8_t, ((uint32_t)phys + (uint32_t)offset));
    uint32_t copied = 0;
    uint8_t bounce[256];
    int copy_rc = 0;
    while (copied < (uint32_t)len) {
        uint32_t chunk = (uint32_t)len - copied;
        if (chunk > (uint32_t)sizeof(bounce)) {
            chunk = (uint32_t)sizeof(bounce);
        }
        if (wasm_copy_from_user_bytes(
                proc->context_id, ptr_user + (uint64_t)copied, bounce, chunk) != 0) {
            copy_rc = -1;
            break;
        }
        for (uint32_t i = 0; i < chunk; ++i) {
            dst[copied + i] = bounce[i];
        }
        copied += chunk;
    }
    wasm_block_unpin((uint64_t)(uint32_t)phys);
    if (copy_rc != 0) {
        m3ApiReturn(WASMOS_ERR_KERNEL_COPY_FAILED);
    }
    m3ApiReturn(0);
}

/* Accept callback of the window-arena lookup (linmem_window_arena.h): the
 * window fits at `offset` when no window of the process overlaps it and its
 * user range is page-aligned and writable. */
typedef struct {
    process_t* proc;
    uint32_t size;
} wasm_arena_probe_t;

static int wasm_arena_accept(void* user, uint32_t offset) {
    const wasm_arena_probe_t* probe = (const wasm_arena_probe_t*)user;
    uint64_t virt = 0;
    if (wasm_linear_window_overlaps(probe->proc->pid, offset, probe->size) ||
        wasm_user_va_from_offset(probe->proc->context_id, offset, probe->size, &virt) != 0 ||
        (virt & 0xFFFULL) != 0) {
        return 0;
    }
    return mm_user_range_permitted(
               probe->proc->context_id, virt, probe->size, MEM_REGION_FLAG_WRITE) == 0;
}

/* Choose a linear-memory offset for an overlay window: a free part of the
 * process's window arena when one fits, else one page past everything the
 * module already has, growing linear memory to cover it.
 *
 * The range a placement grew linear memory over is the window arena
 * (linmem_window_arena.h): memory.grow never hands it to the guest, so a window
 * unmapped there leaves room only windows use. Without it every window would
 * land above all earlier ones, and a window remapped as it resizes would climb
 * linear memory until a map failed (#418).
 *
 * Neither available check can see app data. wasm_linear_window_overlaps knows
 * only previously mapped windows, and mm_user_range_permitted(WRITE) PASSES
 * over the app's own .bss because that memory is legitimately writable. So any
 * offset inside the current linear memory may land on live data; one past the
 * end cannot.
 *
 * The scan must start above the module's active size, never at a fixed address.
 * A constant floor such as 0x200000 assumes module data lives below it, which
 * fails for any app whose statics cross that line: the overlay lands on top of
 * the app's own buffer, and a blit then overwrites its own source (a frame that
 * renders repeated and sheared). WARP places above its active size for the same
 * reason.
 *
 * Growing cannot move offsets already handed out: linear memory lives in a
 * reserved-VA slot that commits pages on demand and never relocates
 * (linmem_slots.h), so the base is pinned for the module's lifetime.
 *
 * Returns WASMOS_OK and stores a page-aligned offset, else
 * WASMOS_ERR_KERNEL_NO_WINDOW; callers map that onto their own family's code
 * and undo any allocation they made first. */
static wasmos_error_code_t wasm_linmem_place_overlay(IM3Runtime runtime, process_t* proc,
                                                     uint64_t region_bytes, uint32_t* out_off) {
    if (!runtime || !proc || region_bytes == 0 || !out_off) {
        return WASMOS_INVAL;
    }
    uint64_t mem_size = (uint64_t)m3_GetMemorySize(runtime);
    if (region_bytes <= 0xFFFFFFFFULL) {
        wasm_arena_probe_t probe = {proc, (uint32_t)region_bytes};
        uint64_t va0 = 0;
        const uint32_t bias = wasm_user_va_from_offset(proc->context_id, 0, 1, &va0) == 0
                                  ? (uint32_t)(va0 & 0xFFFULL)
                                  : 0u;
        if (linmem_arena_find(proc->pid,
                              (uint32_t)region_bytes,
                              0x1000u,
                              bias,
                              wasm_arena_accept,
                              &probe,
                              out_off) == 0) {
            return WASMOS_OK;
        }
    }
    const uint64_t grown_from = mem_size;
    for (uint32_t attempt = 0; attempt < 16u; ++attempt) {
        uint64_t candidate = ((mem_size + 0xFFFULL) & ~0xFFFULL) + (uint64_t)attempt * 0x1000ULL;
        uint64_t required = candidate + region_bytes;
        if (required > 0xFFFFFFFFULL) {
            return WASMOS_ERR_KERNEL_NO_WINDOW;
        }
        if (required > mem_size) {
            uint32_t target_pages = (uint32_t)((required + 0xFFFFULL) >> 16);
            if (ResizeMemory(runtime, target_pages) != m3Err_none) {
                return WASMOS_ERR_KERNEL_NO_WINDOW;
            }
            mem_size = (uint64_t)m3_GetMemorySize(runtime);
            if (required > mem_size) {
                return WASMOS_ERR_KERNEL_NO_WINDOW;
            }
        }
        if (wasm_linear_window_overlaps(proc->pid, (uint32_t)candidate, (uint32_t)region_bytes)) {
            continue;
        }
        uint64_t probe_virt = 0;
        if (wasm_user_va_from_offset(
                proc->context_id, (uint32_t)candidate, (uint32_t)region_bytes, &probe_virt) != 0) {
            continue;
        }
        /* Retry on the next page: paging remaps whole pages, so an unaligned
         * host VA cannot back this window. */
        if ((probe_virt & 0xFFFULL) != 0) {
            continue;
        }
        if (mm_user_range_permitted(
                proc->context_id, probe_virt, region_bytes, MEM_REGION_FLAG_WRITE) != 0) {
            continue;
        }
        if (mem_size > grown_from && mem_size <= 0xFFFFFFFFULL) {
            /* A failed record only forgoes reuse of this range later. */
            (void)linmem_arena_add(proc->pid, (uint32_t)grown_from, (uint32_t)mem_size);
        }
        *out_off = (uint32_t)candidate;
        return WASMOS_OK;
    }
    return WASMOS_ERR_KERNEL_NO_WINDOW;
}

/* Overlay the caller's own 8 KiB block buffer into its linear-memory window so
 * the owner reads/writes block data in place instead of copying through
 * block_buffer_copy/write.  Idempotent: repeated calls return the same offset.
 * The physical pages are owned by the block slot and freed by wasm3_release_pid;
 * the overlay itself is torn down with the address space, so it is tracked with
 * a zero phys_base/pages to reserve the linmem window without a second free.
 *
 * Allocates the block buffer on first use, exactly as wasmos_block_buffer_phys does, so the
 * returned window aliases the same pages that call reports.  Returns the wasm32 linear-memory
 * offset (>= 0), else WASMOS_ERR_KERNEL_NO_CALLER, WASMOS_ERR_BLOCK_NO_SLOT,
 * WASMOS_ERR_BLOCK_NO_BACKING, WASMOS_ERR_BLOCK_ABOVE_4G, WASMOS_ERR_KERNEL_NO_WINDOW, or
 * WASMOS_ERR_KERNEL_MAP_FAILED. */
m3ApiRawFunction(wasmos_block_buffer_map) {
    m3ApiReturnType(int32_t)

        process_t* proc = process_get(process_current_pid());
    if (!proc || proc->context_id == 0) {
        m3ApiReturn(WASMOS_ERR_KERNEL_NO_CALLER);
    }
    wasm_block_slot_t* slot = wasm_block_slot_for_pid(proc->pid);
    if (!slot) {
        m3ApiReturn(WASMOS_ERR_BLOCK_NO_SLOT);
    }
    if (slot->buffer_phys == 0) {
        uint64_t phys = pfa_alloc_pages_below(WASM_BLOCK_BUFFER_PAGES, BLOCK_BUFFER_PHYS_LIMIT);
        if (!phys) {
            m3ApiReturn(WASMOS_ERR_BLOCK_NO_BACKING);
        }
        if (block_buffer_check_phys(phys) != WASMOS_OK) {
            pfa_free_pages(phys, WASM_BLOCK_BUFFER_PAGES);
            m3ApiReturn(WASMOS_ERR_BLOCK_ABOVE_4G);
        }
        slot->buffer_phys = phys;
    }
    if (slot->map_offset != 0) {
        m3ApiReturn((int32_t)slot->map_offset);
    }

    uint32_t mem_size = 0;
    uint8_t* mem_base = m3_GetMemory(runtime, &mem_size, 0);
    if (!mem_base || mem_size == 0) {
        m3ApiReturn(WASMOS_ERR_KERNEL_NO_WINDOW);
    }

    const uint64_t region_bytes = (uint64_t)WASM_BLOCK_BUFFER_SIZE_BYTES;
    wasm_dma_region_map_t* tracked = wasm_dma_region_map_reserve(proc->pid);
    if (!tracked) {
        m3ApiReturn(WASMOS_ERR_LINMEM_UNTRACKED);
    }
    uint64_t off64 = 0;
    uint32_t placed_off = 0;
    if (wasm_linmem_place_overlay(runtime, proc, region_bytes, &placed_off) != WASMOS_OK) {
        wasm_dma_region_map_cancel(tracked);
        m3ApiReturn(WASMOS_ERR_KERNEL_NO_WINDOW);
    }
    off64 = (uint64_t)placed_off;

    uint32_t off32 = (uint32_t)off64;
    uint64_t virt = 0;
    if (wasm_user_va_from_offset(proc->context_id, off32, (uint32_t)region_bytes, &virt) != 0 ||
        mm_user_range_permitted(proc->context_id, virt, region_bytes, MEM_REGION_FLAG_WRITE) != 0 ||
        (virt & 0xFFFULL) != 0) {
        wasm_dma_region_map_cancel(tracked);
        m3ApiReturn(WASMOS_ERR_KERNEL_NO_WINDOW);
    }
    if (mm_context_map_physical(proc->context_id,
                                virt,
                                slot->buffer_phys,
                                region_bytes,
                                MEM_REGION_FLAG_READ | MEM_REGION_FLAG_WRITE |
                                    MEM_REGION_FLAG_USER) != 0) {
        wasm_dma_region_map_cancel(tracked);
        m3ApiReturn(WASMOS_ERR_KERNEL_MAP_FAILED);
    }

    wasm_dma_region_map_set(tracked, off32, (uint32_t)region_bytes, 0, 0);
    slot->map_offset = off32;
    m3ApiReturn((int32_t)off32);
}

/* Whether [off, off+len) overlaps a read-only window of `pid`. Caller holds
 * g_wasm_window_lock. */
static int wasm_readonly_window_overlaps_locked(uint32_t pid, uint64_t off, uint64_t len) {
    list_iter_t it7;
    for (wasm_overlay_map_t* slot = wasm_side_first(&g_wasm_overlay_maps, &it7); slot;
         slot = wasm_side_next(&it7)) {
        if (!slot->valid || slot->pid != pid || slot->phys_base == 0 || slot->writable) {
            continue;
        }
        uint64_t b0 = slot->offset;
        uint64_t b1 = b0 + slot->size;
        if (off < b1 && b0 < off + len) {
            return 1;
        }
    }
    return 0;
}

int wasm3_guest_out_writable(uint32_t pid, uint32_t off, uint32_t len) {
    if (len == 0) {
        return 1;
    }
    ksync_spinlock_lock(&g_wasm_window_lock);
    int overlaps = wasm_readonly_window_overlaps_locked(pid, off, len);
    ksync_spinlock_unlock(&g_wasm_window_lock);
    return !overlaps;
}

int wasm3_addr_in_readonly_window(uint32_t pid, uint32_t context_id, uint64_t addr) {
    uint64_t base = 0;
    if (wasm_user_va_from_offset(context_id, 0, 1, &base) != 0 || addr < base) {
        return 0;
    }
    ksync_spinlock_lock(&g_wasm_window_lock);
    int hit = wasm_readonly_window_overlaps_locked(pid, addr - base, 1);
    ksync_spinlock_unlock(&g_wasm_window_lock);
    return hit;
}

/* An xfer window's overlay_id is the tag of its kind, disjoint from the
 * region/DMA ids (bit 31) and from WASM_OVERLAY_PENDING_ID; which buffer or
 * borrow it is lives in its own buffer_id / borrow_id field. Folding the id
 * into the tag would make two windows collide once an id counter passes the
 * tag bits. */
#define WASM_XFER_OWNER_TAG 0x40000000u
#define WASM_XFER_BORROW_TAG 0x60000000u

/* Whether `slot` is pid's window over buffer_id (borrow_id 0) or over
 * borrow_id. Caller holds g_wasm_window_lock. */
static int wasm_xfer_window_is(const wasm_overlay_map_t* slot, uint32_t pid, uint32_t buffer_id,
                               uint32_t borrow_id) {
    if (!slot->valid || slot->pid != pid) {
        return 0;
    }
    if (borrow_id != 0) {
        return slot->overlay_id == WASM_XFER_BORROW_TAG && slot->borrow_id == borrow_id;
    }
    return slot->overlay_id == WASM_XFER_OWNER_TAG && slot->buffer_id == buffer_id;
}

/* Place a CPU window over a transfer buffer in the caller's linear memory and
 * return its offset: the owner's (borrow_id 0, always writable) or a
 * borrower's (read-only unless `writable`). Idempotent per window; a borrow
 * window asked again with different access is refused (INVALID_FLAGS).
 *
 * The window holds a frame reference on the object's pages for as long as any
 * page table names them (xfer_buffer_cpu_pin), and is detached as soon as it
 * loses its authority -- a release, an ownership transfer, an unborrow, its
 * owner's exit -- by the revoke hook (wasm_xfer_windows_revoked), before that
 * reference is dropped. A revoke that lands while this call is still placing
 * the window cannot see it yet, so the window is re-checked once it is
 * recorded. Owner errors keep xfer_buffer_map's codes; borrow errors are the
 * registry's. */
static int32_t wasm_xfer_window_map(IM3Runtime runtime, process_t* proc, uint32_t buffer_id,
                                    uint32_t borrow_id, uint8_t writable) {
    int32_t existing = -1;
    uint8_t existing_writable = 0;
    ksync_spinlock_lock(&g_wasm_window_lock);
    list_iter_t it;
    for (wasm_overlay_map_t* slot = wasm_side_first(&g_wasm_overlay_maps, &it); slot;
         slot = wasm_side_next(&it)) {
        if (wasm_xfer_window_is(slot, proc->pid, buffer_id, borrow_id)) {
            existing = (int32_t)slot->offset;
            existing_writable = slot->writable;
            break;
        }
    }
    ksync_spinlock_unlock(&g_wasm_window_lock);
    if (existing >= 0) {
        if (borrow_id != 0 && existing_writable != writable) {
            return WASMOS_ERR_XFER_BUFFER_INVALID_FLAGS;
        }
        return existing; /* idempotent */
    }

    xfer_buffer_cpu_window_t win = {0};
    int pin_rc = xfer_buffer_cpu_pin(buffer_id, borrow_id, proc->context_id, &win);
    if (pin_rc != WASMOS_ERR_NONE) {
        if (borrow_id != 0 || pin_rc == WASMOS_ERR_XFER_BUFFER_NO_BACKING) {
            return pin_rc;
        }
        return WASMOS_ERR_XFER_BUFFER_INVALID_KIND; /* owner-only: the overlay is the owner's
                                                       private view */
    }
    const uint64_t region_bytes = ((uint64_t)win.size_bytes + 0xFFFULL) & ~0xFFFULL;
    const uint32_t pages = (uint32_t)(region_bytes >> 12);
    /* A mapped page is always readable, so even a read-only window needs READ;
     * a writable one needs WRITE as well. */
    if (!(win.rights & BUFFER_BORROW_READ) || (writable && !(win.rights & BUFFER_BORROW_WRITE))) {
        pfa_free_pages(win.phys_base, pages);
        return WASMOS_ERR_XFER_BUFFER_INSUFFICIENT_RIGHTS;
    }

    uint32_t mem_size = 0;
    uint8_t* mem_base = m3_GetMemory(runtime, &mem_size, 0);
    if (!mem_base || mem_size == 0) {
        pfa_free_pages(win.phys_base, pages);
        return WASMOS_ERR_XFER_BUFFER_NO_BACKING;
    }
    wasm_overlay_map_t* tracked = wasm_overlay_map_reserve(proc->pid);
    if (!tracked) {
        pfa_free_pages(win.phys_base, pages);
        return WASMOS_ERR_LINMEM_UNTRACKED;
    }
    uint32_t placed_off = 0;
    if (wasm_linmem_place_overlay(runtime, proc, region_bytes, &placed_off) != WASMOS_OK) {
        wasm_overlay_map_cancel(tracked);
        pfa_free_pages(win.phys_base, pages);
        return WASMOS_ERR_XFER_BUFFER_CAPACITY_EXCEEDED;
    }

    uint64_t virt = 0;
    if (wasm_user_va_from_offset(proc->context_id, placed_off, (uint32_t)region_bytes, &virt) !=
            0 ||
        mm_user_range_permitted(proc->context_id, virt, region_bytes, MEM_REGION_FLAG_WRITE) != 0 ||
        (virt & 0xFFFULL) != 0) {
        wasm_overlay_map_cancel(tracked);
        pfa_free_pages(win.phys_base, pages);
        return WASMOS_ERR_XFER_BUFFER_INTERNAL;
    }
    /* Read-only pages make a guest store fault in the interpreter; the fault
     * becomes a guest trap (wasm3_trap.h). */
    uint32_t map_flags = MEM_REGION_FLAG_READ | MEM_REGION_FLAG_USER;
    if (writable) {
        map_flags |= MEM_REGION_FLAG_WRITE;
    }
    if (mm_context_map_physical(proc->context_id, virt, win.phys_base, region_bytes, map_flags) !=
        0) {
        wasm_overlay_map_cancel(tracked);
        pfa_free_pages(win.phys_base, pages);
        return WASMOS_ERR_XFER_BUFFER_INTERNAL;
    }
    wasm_overlay_map_set_xfer(tracked,
                              borrow_id != 0 ? WASM_XFER_BORROW_TAG : WASM_XFER_OWNER_TAG,
                              placed_off,
                              (uint32_t)region_bytes,
                              proc->context_id,
                              buffer_id,
                              borrow_id,
                              win.owner_epoch,
                              writable,
                              win.phys_base,
                              pages);
    /* A revoke that ran while the window was being placed found nothing to
     * detach; it is recorded now, so the re-check below sees it. */
    wasm_xfer_windows_revoked(buffer_id);
    uint8_t still_mapped = 0;
    ksync_spinlock_lock(&g_wasm_window_lock);
    still_mapped = wasm_xfer_window_is(tracked, proc->pid, buffer_id, borrow_id);
    ksync_spinlock_unlock(&g_wasm_window_lock);
    if (!still_mapped) {
        return borrow_id != 0 ? WASMOS_ERR_XFER_BUFFER_INACTIVE_BORROW
                              : WASMOS_ERR_XFER_BUFFER_INVALID_KIND;
    }
    return (int32_t)placed_off;
}

/* Tear pid's window over buffer_id (borrow_id 0) or over borrow_id down: the
 * user-VA pages point at the
 * guest's own linmem slot frames again (wasm3_linmem_restore_window), with
 * their contents as they were before the map, the window's frame reference is
 * dropped and its tracking entry freed, so the range is free for the next
 * window. On return no CPU reaches the buffer through this window. Returns 0,
 * also when nothing was mapped; WASMOS_ERR_XFER_BUFFER_INTERNAL when the window
 * could not be restored, in which case it stays mapped, pinned and tracked. */
static int32_t wasm_xfer_window_unmap(uint32_t pid, uint32_t buffer_id, uint32_t borrow_id) {
    int32_t rc = 0;
    ksync_spinlock_lock(&g_wasm_window_lock);
    list_iter_t it8;
    for (wasm_overlay_map_t* slot = wasm_side_first(&g_wasm_overlay_maps, &it8); slot;
         slot = wasm_side_next(&it8)) {
        if (wasm_xfer_window_is(slot, pid, buffer_id, borrow_id)) {
            if (wasm_xfer_window_detach_locked(slot) != 0) {
                rc = WASMOS_ERR_XFER_BUFFER_INTERNAL;
            }
            break;
        }
    }
    ksync_spinlock_unlock(&g_wasm_window_lock);
    return rc;
}

/* Overlay an OWNED xfer-buffer's backing into the caller's WASM linear memory
 * (wasm_xfer_window_map). Zero-copy socket-ring data plane
 * (docs/architecture/22): the app drives its TX/RX rings with ringbuf.h at the
 * returned offset instead of copy hostcalls. Owner-only; idempotent per
 * buffer_id. */
m3ApiRawFunction(wasmos_xfer_buffer_map) {
    m3ApiReturnType(int32_t) m3ApiGetArg(int32_t, buffer_id)

        process_t* proc = process_get(process_current_pid());
    if (buffer_id <= 0 || !proc || proc->context_id == 0) {
        m3ApiReturn(WASMOS_ERR_XFER_BUFFER_INVALID_CONTEXT);
    }
    m3ApiReturn(wasm_xfer_window_map(runtime, proc, (uint32_t)buffer_id, 0u, 1u));
}

/* Detach the owner's window over `buffer_id` (wasm_xfer_window_unmap). */
m3ApiRawFunction(wasmos_xfer_buffer_unmap) {
    m3ApiReturnType(int32_t) m3ApiGetArg(int32_t, buffer_id)

        process_t* proc = process_get(process_current_pid());
    if (buffer_id <= 0 || !proc || proc->context_id == 0) {
        m3ApiReturn(WASMOS_ERR_XFER_BUFFER_INVALID_CONTEXT);
    }
    m3ApiReturn(wasm_xfer_window_unmap(proc->pid, (uint32_t)buffer_id, 0u));
}

/* hostcalls.yaml `xfer_buffer_map_borrow`: a BORROWER's window over the buffer
 * behind `borrow_id` (wasm_xfer_window_map), read-only unless `flags` carries
 * BUFFER_BORROW_WRITE. */
m3ApiRawFunction(wasmos_xfer_buffer_map_borrow) {
    m3ApiReturnType(int32_t) m3ApiGetArg(int32_t, borrow_id) m3ApiGetArg(int32_t, flags)

        process_t* proc = process_get(process_current_pid());
    if (!proc || proc->context_id == 0) {
        m3ApiReturn(WASMOS_ERR_XFER_BUFFER_INVALID_CONTEXT);
    }
    if (borrow_id <= 0) {
        m3ApiReturn(WASMOS_ERR_XFER_BUFFER_INACTIVE_BORROW);
    }
    if (flags == 0 || ((uint32_t)flags & ~(BUFFER_BORROW_READ | BUFFER_BORROW_WRITE)) != 0) {
        m3ApiReturn(WASMOS_ERR_XFER_BUFFER_INVALID_FLAGS);
    }
    xfer_buffer_borrow_t borrow;
    if (xfer_buffer_get_borrowed((uint32_t)borrow_id, proc->context_id, &borrow, NULL) !=
        WASMOS_ERR_NONE) {
        m3ApiReturn(WASMOS_ERR_XFER_BUFFER_INACTIVE_BORROW);
    }
    m3ApiReturn(wasm_xfer_window_map(runtime,
                                     proc,
                                     borrow.buffer.buffer_id,
                                     (uint32_t)borrow_id,
                                     ((uint32_t)flags & BUFFER_BORROW_WRITE) ? 1u : 0u));
}

/* hostcalls.yaml `xfer_buffer_unmap_borrow`: detach the caller's window over
 * `borrow_id` (wasm_xfer_window_unmap); the borrow itself is untouched. */
m3ApiRawFunction(wasmos_xfer_buffer_unmap_borrow) {
    m3ApiReturnType(int32_t) m3ApiGetArg(int32_t, borrow_id)

        process_t* proc = process_get(process_current_pid());
    if (!proc || proc->context_id == 0) {
        m3ApiReturn(WASMOS_ERR_XFER_BUFFER_INVALID_CONTEXT);
    }
    if (borrow_id <= 0) {
        m3ApiReturn(0);
    }
    m3ApiReturn(wasm_xfer_window_unmap(proc->pid, 0u, (uint32_t)borrow_id));
}

/* Return the fixed capacity in bytes of BUFFER_KIND_TRANSFER: the size an acquire yields and
 * the largest extent xfer_buffer_read/write can address.  Has no failure path. */
m3ApiRawFunction(wasmos_xfer_buffer_size) {
    m3ApiReturnType(int32_t) m3ApiReturn((int32_t)xfer_buffer_size(BUFFER_KIND_TRANSFER));
}

/* Return the IPC endpoint of the filesystem service as currently registered with the process
 * manager.  A snapshot, not a wait: it returns immediately with WASMOS_NOENT while no FS
 * service has registered. */
m3ApiRawFunction(wasmos_fs_endpoint) {
    m3ApiReturnType(int32_t) uint32_t endpoint = process_manager_fs_endpoint();
    if (endpoint == IPC_ENDPOINT_NONE) {
        m3ApiReturn(WASMOS_NOENT); /* no FS service has registered yet */
    }
    m3ApiReturn((int32_t)endpoint);
}

/* Copy `len` bytes of transfer buffer `buffer_id` starting at `offset` into the caller's
 * linear memory at `ptr`.  The caller must own or hold a READ borrow of the buffer; the source
 * is reached through the kernel higher-half alias of the object's physical pages.  `ptr` is a
 * wasm32 linear-memory offset written by the kernel, and a range outside linear memory TRAPS
 * the module via m3ApiCheckMem.  A zero `len` is a no-op success; a negative one is
 * WASMOS_ERR_XFER_BUFFER_INVALID_SIZE and a negative `offset` is _RANGE.  Returns
 * WASMOS_ERR_NONE (0) on success, else a negative WASMOS_ERR_XFER_BUFFER_* code
 * (NOT_FOUND, INVALID_CONTEXT, NO_ACCESS, RANGE). */
m3ApiRawFunction(wasmos_xfer_buffer_read) {
    m3ApiReturnType(int32_t) m3ApiGetArg(int32_t, buffer_id) m3ApiGetArgMem(uint8_t*, ptr)
        m3ApiGetArg(int32_t, len) m3ApiGetArg(int32_t, offset) uint32_t context_id = 0;
    xfer_buffer_t desc = {0};
    uint64_t phys = 0;
    int rc = 0;

    if (buffer_id <= 0) {
        m3ApiReturn(WASMOS_ERR_XFER_BUFFER_NOT_FOUND);
    }
    /* A zero-length transfer is a no-op success, matching WARP. A negative
     * length or offset is refused by xfer_buffer_check_copy_range below, at the
     * same point in the checks as WARP's, so both report the same code. */
    if (len == 0) {
        m3ApiReturn(WASMOS_ERR_NONE);
    }
    if (current_process_context(&context_id) != 0) {
        m3ApiReturn(WASMOS_ERR_XFER_BUFFER_INVALID_CONTEXT);
    }
    /* Look up the object the caller named; describe confirms the caller owns or
     * borrows it, and can_access confirms the READ right for this operation. */
    rc = xfer_buffer_describe((uint32_t)buffer_id, BUFFER_KIND_TRANSFER, context_id, &desc);
    if (rc != WASMOS_ERR_NONE) {
        m3ApiReturn(rc);
    }
    if (!xfer_buffer_can_access(&desc, context_id, BUFFER_BORROW_READ)) {
        m3ApiReturn(WASMOS_ERR_XFER_BUFFER_NO_ACCESS);
    }
    rc = xfer_buffer_check_copy_range(offset, len, desc.size_bytes);
    if (rc != WASMOS_ERR_NONE) {
        m3ApiReturn(rc);
    }
    m3ApiCheckMem(ptr, (uint32_t)len);
    uint64_t ptr_user = 0;
    if (wasm_user_va_from_host_ptr(context_id,
                                   (const uint8_t*)_mem,
                                   (uint64_t)m3_GetMemorySize(runtime),
                                   ptr,
                                   (uint32_t)len,
                                   &ptr_user) != 0 ||
        mm_user_range_permitted(
            context_id, ptr_user, (uint64_t)(uint32_t)len, MEM_REGION_FLAG_WRITE) != 0) {
        m3ApiReturn(WASMOS_ERR_XFER_BUFFER_RANGE);
    }

    process_t* proc = process_get(process_current_pid());
    if (!proc || proc->context_id == 0) {
        m3ApiReturn(WASMOS_ERR_XFER_BUFFER_INVALID_CONTEXT);
    }
    phys = xfer_buffer_object_phys(&desc);
    if (phys == 0) {
        m3ApiReturn(WASMOS_ERR_XFER_BUFFER_NOT_FOUND);
    }
    const uint8_t* src = ptr_cast(uint8_t, phys_to_virt(phys));
    if (wasm_copy_to_user_bytes(proc->context_id, ptr_user, src + offset, (uint32_t)len) != 0) {
        m3ApiReturn(WASMOS_ERR_XFER_BUFFER_RANGE);
    }
    m3ApiReturn(WASMOS_ERR_NONE);
}

/* Copy `len` bytes from the caller's linear memory at `ptr` into transfer buffer `buffer_id`
 * starting at `offset`.  Mirror of wasmos_xfer_buffer_read: the caller must own or hold a
 * WRITE borrow, `ptr` is read rather than written, and the payload moves through a 256-byte
 * stack bounce buffer in <= 256-byte chunks.  Same zero/negative `len` and `offset` handling
 * and the same WASMOS_ERR_XFER_BUFFER_* codes. */
m3ApiRawFunction(wasmos_xfer_buffer_write) {
    m3ApiReturnType(int32_t) m3ApiGetArg(int32_t, buffer_id) m3ApiGetArgMem(const uint8_t*, ptr)
        m3ApiGetArg(int32_t, len) m3ApiGetArg(int32_t, offset) uint32_t context_id = 0;
    xfer_buffer_t desc = {0};
    uint64_t phys = 0;
    int rc = 0;

    if (buffer_id <= 0) {
        m3ApiReturn(WASMOS_ERR_XFER_BUFFER_NOT_FOUND);
    }
    /* A zero-length transfer is a no-op success, matching WARP. A negative
     * length or offset is refused by xfer_buffer_check_copy_range below, at the
     * same point in the checks as WARP's, so both report the same code. */
    if (len == 0) {
        m3ApiReturn(WASMOS_ERR_NONE);
    }
    if (current_process_context(&context_id) != 0) {
        m3ApiReturn(WASMOS_ERR_XFER_BUFFER_INVALID_CONTEXT);
    }
    rc = xfer_buffer_describe((uint32_t)buffer_id, BUFFER_KIND_TRANSFER, context_id, &desc);
    if (rc != WASMOS_ERR_NONE) {
        m3ApiReturn(rc);
    }
    if (!xfer_buffer_can_access(&desc, context_id, BUFFER_BORROW_WRITE)) {
        m3ApiReturn(WASMOS_ERR_XFER_BUFFER_NO_ACCESS);
    }
    rc = xfer_buffer_check_copy_range(offset, len, desc.size_bytes);
    if (rc != WASMOS_ERR_NONE) {
        m3ApiReturn(rc);
    }
    m3ApiCheckMem(ptr, (uint32_t)len);
    uint64_t ptr_user = 0;
    if (wasm_user_va_from_host_ptr(context_id,
                                   (const uint8_t*)_mem,
                                   (uint64_t)m3_GetMemorySize(runtime),
                                   ptr,
                                   (uint32_t)len,
                                   &ptr_user) != 0 ||
        mm_user_range_permitted(
            context_id, ptr_user, (uint64_t)(uint32_t)len, MEM_REGION_FLAG_READ) != 0) {
        m3ApiReturn(WASMOS_ERR_XFER_BUFFER_RANGE);
    }

    process_t* proc = process_get(process_current_pid());
    if (!proc || proc->context_id == 0) {
        m3ApiReturn(WASMOS_ERR_XFER_BUFFER_INVALID_CONTEXT);
    }
    phys = xfer_buffer_object_phys(&desc);
    if (phys == 0) {
        m3ApiReturn(WASMOS_ERR_XFER_BUFFER_NOT_FOUND);
    }
    uint8_t* dst = ptr_cast(uint8_t, phys_to_virt(phys));
    uint32_t copied = 0;
    uint8_t bounce[256];
    while (copied < (uint32_t)len) {
        uint32_t chunk = (uint32_t)len - copied;
        if (chunk > (uint32_t)sizeof(bounce)) {
            chunk = (uint32_t)sizeof(bounce);
        }
        if (wasm_copy_from_user_bytes(
                proc->context_id, ptr_user + (uint64_t)copied, bounce, chunk) != 0) {
            m3ApiReturn(WASMOS_ERR_XFER_BUFFER_RANGE);
        }
        for (uint32_t i = 0; i < chunk; ++i) {
            dst[(uint32_t)offset + copied + i] = bounce[i];
        }
        copied += chunk;
    }
    m3ApiReturn(WASMOS_ERR_NONE);
}

m3ApiRawFunction(wasmos_early_log_size) {
    m3ApiReturnType(int32_t) m3ApiReturn((int32_t)serial_early_log_size());
}

/* Copy `len` bytes of the kernel early-log buffer starting at byte `offset` into the caller's
 * linear memory at `ptr`, moving through a 256-byte stack bounce buffer.  The window is
 * refused, never clamped: WASMOS_INVAL when `len`/`offset` is negative or
 * [offset, offset+len) leaves the log.  A zero `len` is a no-op success.  `ptr` is a wasm32
 * linear-memory offset; a range outside linear memory TRAPS the module via m3ApiCheckMem.
 * Returns 0 on success, else WASMOS_INVAL, WASMOS_ERR_KERNEL_BAD_POINTER,
 * WASMOS_ERR_KERNEL_NO_CALLER, or WASMOS_ERR_KERNEL_COPY_FAILED. */
m3ApiRawFunction(wasmos_early_log_copy) {
    m3ApiReturnType(int32_t) m3ApiGetArgMem(uint8_t*, ptr) m3ApiGetArg(int32_t, len)
        m3ApiGetArg(int32_t, offset)

            if (len < 0 || offset < 0) {
        m3ApiReturn(WASMOS_INVAL);
    }
    uint32_t total = serial_early_log_size();
    uint32_t start = (uint32_t)offset;
    uint32_t count = (uint32_t)len;
    if (start > total || count > total - start) {
        m3ApiReturn(WASMOS_INVAL);
    }
    if (count == 0) {
        m3ApiReturn(0);
    }
    m3ApiCheckMem(ptr, count);
    process_t* proc = process_get(process_current_pid());
    if (!proc || proc->context_id == 0) {
        m3ApiReturn(WASMOS_ERR_KERNEL_NO_CALLER);
    }
    uint64_t ptr_user = 0;
    if (wasm_user_va_from_host_ptr(proc->context_id,
                                   (const uint8_t*)_mem,
                                   (uint64_t)m3_GetMemorySize(runtime),
                                   ptr,
                                   count,
                                   &ptr_user) != 0 ||
        mm_user_range_permitted(proc->context_id, ptr_user, count, MEM_REGION_FLAG_WRITE) != 0) {
        m3ApiReturn(WASMOS_ERR_KERNEL_BAD_POINTER);
    }
    uint32_t copied = 0;
    uint8_t bounce[256];
    while (copied < count) {
        uint32_t chunk = count - copied;
        if (chunk > (uint32_t)sizeof(bounce)) {
            chunk = (uint32_t)sizeof(bounce);
        }
        serial_early_log_copy(bounce, start + copied, chunk);
        if (mm_copy_to_user(
                proc->context_id, ptr_user + (uint64_t)copied, bounce, (uint64_t)chunk) != 0) {
            m3ApiReturn(WASMOS_ERR_KERNEL_COPY_FAILED);
        }
        copied += chunk;
    }
    m3ApiReturn(0);
}

/* Page the kernel log ring by sequence number (hostcalls.yaml `kmsg_read`).  The ring is
 * read under the serial lock with interrupts off, so it moves through a 256-byte stack
 * bounce buffer; a piece that no longer starts where the previous one ended (the bytes were
 * overwritten in between) ends the read, and the guest's next call reports the gap.  `ptr`
 * and `seq_ptr` ranges outside linear memory TRAP the module via m3ApiCheckMem.  Returns the
 * bytes copied, else WASMOS_INVAL, WASMOS_ERR_KERNEL_BAD_POINTER,
 * WASMOS_ERR_KERNEL_NO_CALLER, or WASMOS_ERR_KERNEL_COPY_FAILED. */
m3ApiRawFunction(wasmos_kmsg_read) {
    m3ApiReturnType(int32_t) m3ApiGetArgMem(uint8_t*, ptr) m3ApiGetArg(int32_t, len)
        m3ApiGetArgMem(uint8_t*, seq_ptr)

            if (len < 0) {
        m3ApiReturn(WASMOS_INVAL);
    }
    m3ApiCheckMem(ptr, (uint32_t)len);
    m3ApiCheckMem(seq_ptr, sizeof(uint64_t));
    process_t* proc = process_get(process_current_pid());
    if (!proc || proc->context_id == 0) {
        m3ApiReturn(WASMOS_ERR_KERNEL_NO_CALLER);
    }
    uint64_t ptr_user = 0;
    uint64_t seq_user = 0;
    uint64_t mem_size = (uint64_t)m3_GetMemorySize(runtime);
    if ((len > 0 &&
         (wasm_user_va_from_host_ptr(
              proc->context_id, (const uint8_t*)_mem, mem_size, ptr, (uint32_t)len, &ptr_user) !=
              0 ||
          mm_user_range_permitted(
              proc->context_id, ptr_user, (uint64_t)len, MEM_REGION_FLAG_WRITE) != 0)) ||
        wasm_user_va_from_host_ptr(proc->context_id,
                                   (const uint8_t*)_mem,
                                   mem_size,
                                   seq_ptr,
                                   sizeof(uint64_t),
                                   &seq_user) != 0 ||
        mm_user_range_permitted(
            proc->context_id, seq_user, sizeof(uint64_t), MEM_REGION_FLAG_WRITE) != 0) {
        m3ApiReturn(WASMOS_ERR_KERNEL_BAD_POINTER);
    }
    uint64_t start = 0;
    if (mm_copy_from_user(proc->context_id, &start, seq_user, sizeof(start)) != 0) {
        m3ApiReturn(WASMOS_ERR_KERNEL_COPY_FAILED);
    }
    uint32_t count = (uint32_t)len;
    uint32_t copied = 0;
    uint8_t bounce[256];
    do {
        uint64_t at = start + copied;
        uint32_t chunk =
            count - copied < (uint32_t)sizeof(bounce) ? count - copied : (uint32_t)sizeof(bounce);
        int32_t n = serial_kmsg_read(copied ? &at : &start, bounce, chunk);
        if (n < 0) {
            m3ApiReturn(n);
        }
        if (copied && at != start + copied) {
            break;
        }
        if (n > 0 &&
            mm_copy_to_user(proc->context_id, ptr_user + copied, bounce, (uint64_t)n) != 0) {
            m3ApiReturn(WASMOS_ERR_KERNEL_COPY_FAILED);
        }
        copied += (uint32_t)n;
        if ((uint32_t)n < chunk) {
            break;
        }
    } while (copied < count);
    if (mm_copy_to_user(proc->context_id, seq_user, &start, sizeof(start)) != 0) {
        m3ApiReturn(WASMOS_ERR_KERNEL_COPY_FAILED);
    }
    m3ApiReturn((int32_t)copied);
}

/* Wake `endpoint`, which the caller must own, on kernel-log appends
 * (hostcalls.yaml `kmsg_subscribe`, serial_kmsg_subscribe).  Returns 0,
 * WASMOS_ERR_KERNEL_NOT_AUTHORIZED, WASMOS_ERR_KERNEL_NO_SUBSCRIBER_SLOT, or
 * WASMOS_ERR_KERNEL_NO_CALLER. */
m3ApiRawFunction(wasmos_kmsg_subscribe) {
    m3ApiReturnType(int32_t) m3ApiGetArg(int32_t, endpoint)

        process_t* proc = process_get(process_current_pid());
    if (!proc || proc->context_id == 0) {
        m3ApiReturn(WASMOS_ERR_KERNEL_NO_CALLER);
    }
    m3ApiReturn(serial_kmsg_subscribe(proc->context_id, (uint32_t)endpoint));
}

/* Return the byte size of the boot-config blob handed over by the bootloader, or WASMOS_NOENT
 * when none is present or it is empty. */
m3ApiRawFunction(wasmos_boot_config_size) {
    m3ApiReturnType(int32_t) if (!g_wasm_boot_info || !g_wasm_boot_info->boot_config ||
                                 g_wasm_boot_info->boot_config_size == 0) {
        m3ApiReturn(WASMOS_NOENT);
    }
    m3ApiReturn((int32_t)g_wasm_boot_info->boot_config_size);
}

/* Copy `len` bytes of the boot-config blob starting at byte `offset` into the caller's linear
 * memory at `ptr`.  Like early_log_copy the window is refused rather than clamped
 * (WASMOS_INVAL), a zero `len` is a no-op success, and a `ptr` range outside linear memory
 * TRAPS the module via m3ApiCheckMem.  Returns 0 on success, WASMOS_NOENT when no boot config
 * is present, else WASMOS_INVAL, WASMOS_ERR_KERNEL_BAD_POINTER, WASMOS_ERR_KERNEL_NO_CALLER,
 * or WASMOS_ERR_KERNEL_COPY_FAILED. */
m3ApiRawFunction(wasmos_boot_config_copy) {
    m3ApiReturnType(int32_t) m3ApiGetArgMem(uint8_t*, ptr) m3ApiGetArg(int32_t, len)
        m3ApiGetArg(int32_t, offset)

            if (len < 0 || offset < 0) {
        m3ApiReturn(WASMOS_INVAL);
    }
    if (!g_wasm_boot_info || !g_wasm_boot_info->boot_config ||
        g_wasm_boot_info->boot_config_size == 0) {
        m3ApiReturn(WASMOS_NOENT);
    }

    uint32_t total = g_wasm_boot_info->boot_config_size;
    uint32_t start = (uint32_t)offset;
    uint32_t count = (uint32_t)len;
    if (start > total || count > total - start) {
        m3ApiReturn(WASMOS_INVAL);
    }
    if (count == 0) {
        m3ApiReturn(0);
    }

    m3ApiCheckMem(ptr, count);
    process_t* proc = process_get(process_current_pid());
    if (!proc || proc->context_id == 0) {
        m3ApiReturn(WASMOS_ERR_KERNEL_NO_CALLER);
    }
    uint64_t ptr_user = 0;
    if (wasm_user_va_from_host_ptr(proc->context_id,
                                   (const uint8_t*)_mem,
                                   (uint64_t)m3_GetMemorySize(runtime),
                                   ptr,
                                   count,
                                   &ptr_user) != 0 ||
        mm_user_range_permitted(proc->context_id, ptr_user, count, MEM_REGION_FLAG_WRITE) != 0) {
        m3ApiReturn(WASMOS_ERR_KERNEL_BAD_POINTER);
    }
    const uint8_t* src = ptr_cast(uint8_t, g_wasm_boot_info->boot_config);
    if (wasm_copy_to_user_bytes(proc->context_id, ptr_user, src + start, count) != 0) {
        m3ApiReturn(WASMOS_ERR_KERNEL_COPY_FAILED);
    }
    m3ApiReturn(0);
}

/* Look up the kernel-environment variable named by name_ptr/name_len and write its value,
 * NUL-terminated, to buf_ptr.  Both pointers are wasm32 linear-memory offsets -- the name is
 * read, the buffer written -- and a range outside linear memory TRAPS the module via
 * m3ApiCheckMem.  An over-long name is REFUSED with WASMOS_ERR_ENV_TOO_LONG rather than
 * truncated, because a shortened name names a different variable; the VALUE is truncated, to
 * min(buf_len, KENV_VAL_MAX) - 1 bytes.  Returns the WRITTEN length (so a truncated value
 * reports the truncated length, unlike boot_module_name/initfs_entry_name which report the
 * true one), else WASMOS_INVAL for a non-positive length, WASMOS_ERR_ENV_TOO_LONG,
 * WASMOS_ERR_ENV_NOT_FOUND, WASMOS_ERR_KERNEL_BAD_POINTER, WASMOS_ERR_KERNEL_NO_CALLER, or
 * WASMOS_ERR_KERNEL_COPY_FAILED. */
m3ApiRawFunction(wasmos_env_get) {
    m3ApiReturnType(int32_t) m3ApiGetArgMem(const char*, name_ptr) m3ApiGetArg(int32_t, name_len)
        m3ApiGetArgMem(char*, buf_ptr) m3ApiGetArg(int32_t, buf_len)

            if (name_len <= 0 || buf_len <= 0) {
        m3ApiReturn(WASMOS_INVAL);
    }
    m3ApiCheckMem(name_ptr, (uint32_t)name_len);
    m3ApiCheckMem(buf_ptr, (uint32_t)buf_len);
    process_t* proc = process_get(process_current_pid());
    if (!proc || proc->context_id == 0) {
        m3ApiReturn(WASMOS_ERR_KERNEL_NO_CALLER);
    }
    uint64_t name_user = 0;
    uint64_t buf_user = 0;
    if (wasm_user_va_from_host_ptr(proc->context_id,
                                   (const uint8_t*)_mem,
                                   (uint64_t)m3_GetMemorySize(runtime),
                                   name_ptr,
                                   (uint32_t)name_len,
                                   &name_user) != 0 ||
        mm_user_range_permitted(
            proc->context_id, name_user, (uint64_t)(uint32_t)name_len, MEM_REGION_FLAG_READ) != 0 ||
        wasm_user_va_from_host_ptr(proc->context_id,
                                   (const uint8_t*)_mem,
                                   (uint64_t)m3_GetMemorySize(runtime),
                                   buf_ptr,
                                   (uint32_t)buf_len,
                                   &buf_user) != 0 ||
        mm_user_range_permitted(
            proc->context_id, buf_user, (uint64_t)(uint32_t)buf_len, MEM_REGION_FLAG_WRITE) != 0) {
        m3ApiReturn(WASMOS_ERR_KERNEL_BAD_POINTER);
    }
    /* Refused rather than truncated: see kenv_get. */
    if ((uint32_t)name_len >= KENV_KEY_MAX) {
        m3ApiReturn(WASMOS_ERR_ENV_TOO_LONG);
    }
    char local_name[KENV_KEY_MAX];
    if (mm_copy_from_user(proc->context_id, local_name, name_user, (uint64_t)(uint32_t)name_len) !=
        0) {
        m3ApiReturn(WASMOS_ERR_KERNEL_COPY_FAILED);
    }
    local_name[(uint32_t)name_len] = '\0';

    char local_val[KENV_VAL_MAX];
    uint32_t out_size = (uint32_t)buf_len < KENV_VAL_MAX ? (uint32_t)buf_len : KENV_VAL_MAX;
    uint32_t write_len = 0;
    wasmos_error_code_t rc = kenv_get(local_name, local_val, out_size, &write_len);
    if (rc != WASMOS_OK) {
        m3ApiReturn(rc);
    }
    /* write_len + 1 for the NUL, which kenv_get has already placed. */
    if (wasm_copy_to_user_bytes(proc->context_id, buf_user, local_val, write_len + 1u) != 0) {
        m3ApiReturn(WASMOS_ERR_KERNEL_COPY_FAILED);
    }
    m3ApiReturn((int32_t)write_len);
}

/* Set the kernel-environment variable named by name_ptr/name_len to the value at
 * val_ptr/val_len, creating a slot or overwriting an existing one.  Both pointers are wasm32
 * linear-memory offsets read by the kernel, and a range outside linear memory TRAPS the module
 * via m3ApiCheckMem.  A zero `val_len` is allowed and stores an empty value; val_ptr is then
 * not examined.  Name and value are refused, not truncated, at KENV_KEY_MAX / KENV_VAL_MAX.
 * Returns kenv_set's result (0 on success, WASMOS_ERR_ENV_TABLE_FULL when no slot is free),
 * WASMOS_INVAL for a non-positive name_len or negative val_len, WASMOS_ERR_ENV_TOO_LONG,
 * WASMOS_ERR_KERNEL_BAD_POINTER, WASMOS_ERR_KERNEL_NO_CALLER, or
 * WASMOS_ERR_KERNEL_COPY_FAILED. */
m3ApiRawFunction(wasmos_env_set) {
    m3ApiReturnType(int32_t) m3ApiGetArgMem(const char*, name_ptr) m3ApiGetArg(int32_t, name_len)
        m3ApiGetArgMem(const char*, val_ptr) m3ApiGetArg(int32_t, val_len)

            if (name_len <= 0 || val_len < 0) {
        m3ApiReturn(WASMOS_INVAL);
    }
    if ((uint32_t)name_len >= KENV_KEY_MAX || (uint32_t)val_len >= KENV_VAL_MAX) {
        m3ApiReturn(WASMOS_ERR_ENV_TOO_LONG);
    }
    m3ApiCheckMem(name_ptr, (uint32_t)name_len);
    if (val_len > 0) {
        m3ApiCheckMem(val_ptr, (uint32_t)val_len);
    }
    process_t* proc = process_get(process_current_pid());
    if (!proc || proc->context_id == 0) {
        m3ApiReturn(WASMOS_ERR_KERNEL_NO_CALLER);
    }
    uint64_t name_user = 0;
    if (wasm_user_va_from_host_ptr(proc->context_id,
                                   (const uint8_t*)_mem,
                                   (uint64_t)m3_GetMemorySize(runtime),
                                   name_ptr,
                                   (uint32_t)name_len,
                                   &name_user) != 0 ||
        mm_user_range_permitted(
            proc->context_id, name_user, (uint64_t)(uint32_t)name_len, MEM_REGION_FLAG_READ) != 0) {
        m3ApiReturn(WASMOS_ERR_KERNEL_BAD_POINTER);
    }
    char local_name[KENV_KEY_MAX];
    if (mm_copy_from_user(proc->context_id, local_name, name_user, (uint64_t)(uint32_t)name_len) !=
        0) {
        m3ApiReturn(WASMOS_ERR_KERNEL_COPY_FAILED);
    }
    local_name[name_len] = '\0';
    char local_val[KENV_VAL_MAX];
    local_val[0] = '\0';
    if (val_len > 0) {
        uint64_t val_user = 0;
        if (wasm_user_va_from_host_ptr(proc->context_id,
                                       (const uint8_t*)_mem,
                                       (uint64_t)m3_GetMemorySize(runtime),
                                       val_ptr,
                                       (uint32_t)val_len,
                                       &val_user) != 0 ||
            mm_user_range_permitted(
                proc->context_id, val_user, (uint64_t)(uint32_t)val_len, MEM_REGION_FLAG_READ) !=
                0) {
            m3ApiReturn(WASMOS_ERR_KERNEL_BAD_POINTER);
        }
        if (mm_copy_from_user(proc->context_id, local_val, val_user, (uint64_t)(uint32_t)val_len) !=
            0) {
            m3ApiReturn(WASMOS_ERR_KERNEL_COPY_FAILED);
        }
        local_val[val_len] = '\0';
    }
    m3ApiReturn(kenv_set(local_name, local_val));
}

/* Remove the kernel-environment variable named by name_ptr/name_len, whose range is read from
 * linear memory (a range outside it TRAPS the module via m3ApiCheckMem).  Every rejection --
 * bad length, unresolvable caller, unreadable range -- returns 0, as does unsetting a variable
 * that is not set, so a caller cannot tell those apart.  Only a name that is empty once copied
 * yields kenv_unset's WASMOS_ERR_ENV_TOO_LONG. */
m3ApiRawFunction(wasmos_env_unset) {
    m3ApiReturnType(int32_t) m3ApiGetArgMem(const char*, name_ptr) m3ApiGetArg(int32_t, name_len)

        if (name_len <= 0 || name_len >= KENV_KEY_MAX) {
        m3ApiReturn(0);
    }
    m3ApiCheckMem(name_ptr, (uint32_t)name_len);
    process_t* proc = process_get(process_current_pid());
    if (!proc || proc->context_id == 0) {
        m3ApiReturn(0);
    }
    uint64_t name_user = 0;
    if (wasm_user_va_from_host_ptr(proc->context_id,
                                   (const uint8_t*)_mem,
                                   (uint64_t)m3_GetMemorySize(runtime),
                                   name_ptr,
                                   (uint32_t)name_len,
                                   &name_user) != 0 ||
        mm_user_range_permitted(
            proc->context_id, name_user, (uint64_t)(uint32_t)name_len, MEM_REGION_FLAG_READ) != 0) {
        m3ApiReturn(0);
    }
    char local_name[KENV_KEY_MAX];
    if (mm_copy_from_user(proc->context_id, local_name, name_user, (uint64_t)(uint32_t)name_len) !=
        0) {
        m3ApiReturn(0);
    }
    local_name[name_len] = '\0';
    m3ApiReturn(kenv_unset(local_name));
}

/* Region-addressed device register access. The driver supplies (region,
 * offset), never an absolute port or address, so it cannot express an access
 * outside the window its spawn profile granted -- the kernel owns the base.
 * `region` indexes those windows in declaration order; io_region_read/write
 * (io_region.h) resolve it and perform the port or memory-mapped access.
 * Failures propagate the specific WASMOS_ERR_IO_* reason rather than
 * collapsing to one value: "no such region" and "offset past the end" are
 * different bugs. */
static int io_region_context(uint32_t* out_context_id) {
    return current_process_context(out_context_id) != 0 ? WASMOS_ERR_IO_NOT_AUTHORIZED : 0;
}

/* Reads return the datum through linear memory, not as the result: a 32-bit
 * register read can legitimately be 0xFFFFFFFF and must stay distinguishable
 * from a failure code.  `out` is a wasm32 linear-memory offset the kernel writes
 * through the interpreter's own pointer, and a range outside linear memory TRAPS
 * the module via m3ApiCheckMem.  The return is 0 on success,
 * WASMOS_ERR_IO_BAD_REGION for a negative region/offset, otherwise the specific
 * WASMOS_ERR_IO_* code io_region_read produced; `out` is left untouched on every
 * failure. */
#define WASMOS_IO_REGION_READ(width)                                                               \
    m3ApiReturnType(int32_t) m3ApiGetArg(int32_t, region) m3ApiGetArg(int32_t, offset)             \
        m3ApiGetArgMem(uint32_t*, out) m3ApiCheckMem(out, sizeof(uint32_t));                       \
    uint32_t context_id = 0;                                                                       \
    uint32_t value = 0;                                                                            \
    int rc = 0;                                                                                    \
    if (region < 0 || offset < 0) {                                                                \
        m3ApiReturn(WASMOS_ERR_IO_BAD_REGION);                                                     \
    }                                                                                              \
    rc = io_region_context(&context_id);                                                           \
    if (rc == 0) {                                                                                 \
        rc = io_region_read(context_id, (uint32_t)region, (uint32_t)offset, (width), &value);      \
    }                                                                                              \
    if (rc != 0) {                                                                                 \
        m3ApiReturn(rc);                                                                           \
    }                                                                                              \
    *out = value;                                                                                  \
    m3ApiReturn(0)

m3ApiRawFunction(wasmos_io_region_in8) {
    WASMOS_IO_REGION_READ(1u);
}

m3ApiRawFunction(wasmos_io_region_in16) {
    WASMOS_IO_REGION_READ(2u);
}

m3ApiRawFunction(wasmos_io_region_in32) {
    WASMOS_IO_REGION_READ(4u);
}

/* Writes take the datum as an argument, so they need no out-parameter; the return is purely
 * the outcome: 0 on success, WASMOS_ERR_IO_BAD_REGION for a negative region/offset, otherwise
 * the specific WASMOS_ERR_IO_* code io_region_write produced.  A value wider than the access
 * is masked, not refused. */
#define WASMOS_IO_REGION_WRITE(width)                                                              \
    m3ApiReturnType(int32_t) m3ApiGetArg(int32_t, region) m3ApiGetArg(int32_t, offset)             \
        m3ApiGetArg(int32_t, value);                                                               \
    uint32_t context_id = 0;                                                                       \
    int rc = 0;                                                                                    \
    if (region < 0 || offset < 0) {                                                                \
        m3ApiReturn(WASMOS_ERR_IO_BAD_REGION);                                                     \
    }                                                                                              \
    rc = io_region_context(&context_id);                                                           \
    if (rc == 0) {                                                                                 \
        rc = io_region_write(                                                                      \
            context_id, (uint32_t)region, (uint32_t)offset, (width), (uint32_t)value);             \
    }                                                                                              \
    m3ApiReturn(rc)

m3ApiRawFunction(wasmos_io_region_out8) {
    WASMOS_IO_REGION_WRITE(1u);
}

m3ApiRawFunction(wasmos_io_region_out16) {
    WASMOS_IO_REGION_WRITE(2u);
}

m3ApiRawFunction(wasmos_io_region_out32) {
    WASMOS_IO_REGION_WRITE(4u);
}

/* The whole port-read family reports its value through `out` and its outcome
 * through the return. For in32 the two cannot share one signed i32 at all, since
 * a read uses the full range. For in8 and in16 the value could not collide with
 * a code, but no caller ever read the sign -- each masked it off -- so a denied
 * capability arrived as 0xFF / 0xFFFF, which is what an absent device reads.
 *
 * `port` is an absolute x86 port and must be 0..0xFFFF; the caller must hold the io.port
 * capability for that exact port, which is an allowlist, so a denial is an ordinary
 * probe-and-skip outcome rather than a fault.  `out` is a wasm32 linear-memory offset written
 * through the interpreter's own pointer, and a range outside linear memory TRAPS the module
 * via m3ApiCheckMem.  Returns 0, WASMOS_ERR_IO_BAD_PORT, WASMOS_ERR_IO_NOT_AUTHORIZED, or
 * WASMOS_ERR_IO_NO_PORT_SPACE (an architecture without ports, arch/arch_io.h),
 * leaving `out` untouched on failure. */
m3ApiRawFunction(wasmos_io_in8) {
    m3ApiReturnType(int32_t) m3ApiGetArg(int32_t, port) m3ApiGetArgMem(uint8_t*, out)
        m3ApiCheckMem(out, sizeof(uint8_t));
    uint32_t context_id = 0;
    if (port < 0 || port > 0xFFFF) {
        m3ApiReturn(WASMOS_ERR_IO_BAD_PORT);
    }
    if (current_process_context(&context_id) != 0 ||
        require_io_capability(context_id, (uint16_t)port, 1u) != 0) {
        m3ApiReturn(WASMOS_ERR_IO_NOT_AUTHORIZED);
    }
    if (arch_port_in8((uint16_t)port, out) != 0) {
        m3ApiReturn(WASMOS_ERR_IO_NO_PORT_SPACE);
    }
    m3ApiReturn(0);
}

m3ApiRawFunction(wasmos_io_in16) {
    m3ApiReturnType(int32_t) m3ApiGetArg(int32_t, port) m3ApiGetArgMem(uint16_t*, out)
        m3ApiCheckMem(out, sizeof(uint16_t));
    uint32_t context_id = 0;
    if (port < 0 || port > 0xFFFF) {
        m3ApiReturn(WASMOS_ERR_IO_BAD_PORT);
    }
    if (current_process_context(&context_id) != 0 ||
        require_io_capability(context_id, (uint16_t)port, 2u) != 0) {
        m3ApiReturn(WASMOS_ERR_IO_NOT_AUTHORIZED);
    }
    if (arch_port_in16((uint16_t)port, out) != 0) {
        m3ApiReturn(WASMOS_ERR_IO_NO_PORT_SPACE);
    }
    m3ApiReturn(0);
}

m3ApiRawFunction(wasmos_io_in32) {
    m3ApiReturnType(int32_t) m3ApiGetArg(int32_t, port) m3ApiGetArgMem(uint32_t*, out)
        m3ApiCheckMem(out, sizeof(uint32_t));
    uint32_t context_id = 0;
    if (port < 0 || port > 0xFFFF) {
        m3ApiReturn(WASMOS_ERR_IO_BAD_PORT);
    }
    if (current_process_context(&context_id) != 0 ||
        require_io_capability(context_id, (uint16_t)port, 4u) != 0) {
        m3ApiReturn(WASMOS_ERR_IO_NOT_AUTHORIZED);
    }
    if (arch_port_in32((uint16_t)port, out) != 0) {
        m3ApiReturn(WASMOS_ERR_IO_NO_PORT_SPACE);
    }
    m3ApiReturn(0);
}

/* hostcalls.yaml `pci_config_write` and pci-bus's other config-space calls: the kernel's
 * serialised access, for a holder of pci.config.  `out` is written through the
 * interpreter's own pointer; a range outside linear memory TRAPS the module via
 * m3ApiCheckMem.  WASMOS_INVAL for a bdf above 0xFFFF or a register above 0xFC or not
 * dword-aligned. */
static int32_t pci_config_guest_check(int32_t bdf, int32_t reg) {
    uint32_t context_id = 0;
    if (bdf < 0 || bdf > 0xFFFF || reg < 0 || reg > 0xFC || (reg & 3) != 0) {
        return WASMOS_INVAL;
    }
    if (current_process_context(&context_id) != 0 || !capability_has(context_id, CAP_PCI_CONFIG)) {
        return WASMOS_ERR_KERNEL_NOT_AUTHORIZED;
    }
    return 0;
}

/* A read is decided by pci_config_guest_read: pci.config reads any function, a
 * driver without it only the function its spawn profile made it own. */
m3ApiRawFunction(wasmos_pci_config_read) {
    m3ApiReturnType(int32_t) m3ApiGetArg(int32_t, bdf) m3ApiGetArg(int32_t, reg)
        m3ApiGetArgMem(uint32_t*, out) m3ApiCheckMem(out, sizeof(uint32_t));
    uint32_t context_id = 0;
    if (bdf < 0 || reg < 0) {
        m3ApiReturn(WASMOS_INVAL);
    }
    if (current_process_context(&context_id) != 0) {
        m3ApiReturn(WASMOS_ERR_KERNEL_NOT_AUTHORIZED);
    }
    m3ApiReturn(pci_config_guest_read(
        context_id, capability_has(context_id, CAP_PCI_CONFIG), (uint32_t)bdf, (uint32_t)reg, out));
}

/* hostcalls.yaml `rtc_efi_get` / `rtc_efi_set`: the firmware clock (efi_rtc.h)
 * for a holder of rtc.efi. `buf` holds EFI_RTC_FIELDS int32 fields; a range
 * outside linear memory TRAPS the module via m3ApiCheckMem. */
static int32_t rtc_efi_guest_check(int32_t len) {
    uint32_t context_id = 0;
    if (len < (int32_t)(EFI_RTC_FIELDS * sizeof(int32_t))) {
        return WASMOS_INVAL;
    }
    if (current_process_context(&context_id) != 0 || !capability_has(context_id, CAP_RTC_EFI)) {
        return WASMOS_ERR_KERNEL_NOT_AUTHORIZED;
    }
    return 0;
}

m3ApiRawFunction(wasmos_rtc_efi_get) {
    m3ApiReturnType(int32_t) m3ApiGetArgMem(int32_t*, buf) m3ApiGetArg(int32_t, len);
    int32_t rc = rtc_efi_guest_check(len);
    if (rc != 0) {
        m3ApiReturn(rc);
    }
    m3ApiCheckMem(buf, EFI_RTC_FIELDS * sizeof(int32_t));
    m3ApiReturn(efi_rtc_get(buf));
}

m3ApiRawFunction(wasmos_rtc_efi_set) {
    m3ApiReturnType(int32_t) m3ApiGetArgMem(const int32_t*, buf) m3ApiGetArg(int32_t, len);
    int32_t rc = rtc_efi_guest_check(len);
    if (rc != 0) {
        m3ApiReturn(rc);
    }
    m3ApiCheckMem(buf, EFI_RTC_FIELDS * sizeof(int32_t));
    m3ApiReturn(efi_rtc_set(buf));
}

/* The keyring_* host calls (abi/hostcalls.yaml): authorization first, so a
 * caller without keyring.register learns nothing about its arguments; a length
 * no call accepts is answered by `as` itself (handed NULL); the guest range is
 * checked (a buffer outside linear memory traps) before `as`, which owns the
 * length check and the copy and is shared with WARP. One generator, since
 * m3ApiCheckMem works only inside a host-call body. */
#define WASM3_KEYRING_CALL(name, as)                                                               \
    m3ApiRawFunction(name) {                                                                       \
        m3ApiReturnType(int32_t) m3ApiGetArgMem(const uint8_t*, bytes) m3ApiGetArg(int32_t, len);  \
        uint32_t context_id = 0;                                                                   \
        if (current_process_context(&context_id) != 0) {                                           \
            m3ApiReturn(WASMOS_ERR_KERNEL_NO_CALLER);                                              \
        }                                                                                          \
        if (!wasmos_app_keyring_authorized(context_id)) {                                          \
            m3ApiReturn(WASMOS_ERR_KERNEL_NOT_AUTHORIZED);                                         \
        }                                                                                          \
        if (len <= 0 || (uint32_t)len > WASMOS_APP_MAX_KEY_DER) {                                  \
            m3ApiReturn(as(context_id, NULL, (uint32_t)len));                                      \
        }                                                                                          \
        m3ApiCheckMem(bytes, (uint32_t)len);                                                       \
        m3ApiReturn(as(context_id, bytes, (uint32_t)len));                                         \
    }

WASM3_KEYRING_CALL(wasmos_keyring_register_key, wasmos_app_trust_register_as)
WASM3_KEYRING_CALL(wasmos_keyring_allow_package, wasmos_app_allow_register_as)
WASM3_KEYRING_CALL(wasmos_keyring_unregister_key, wasmos_app_trust_unregister_as)
WASM3_KEYRING_CALL(wasmos_keyring_disallow_package, wasmos_app_allow_unregister_as)

/* The context that owns `endpoint`, the driver a pci-bus request is made for;
 * WASMOS_INVAL for a negative handle, WASMOS_ERR_MSI_NOT_FUNCTION_DRIVER when
 * the endpoint has no live owner, which drives nothing. */
static int32_t pci_requester_context(int32_t endpoint, uint32_t* out_context) {
    if (endpoint < 0) {
        return WASMOS_INVAL;
    }
    if (ipc_endpoint_owner((uint32_t)endpoint, out_context) != IPC_OK || *out_context == 0) {
        return WASMOS_ERR_MSI_NOT_FUNCTION_DRIVER;
    }
    return 0;
}

m3ApiRawFunction(wasmos_pci_function_check) {
    m3ApiReturnType(int32_t) m3ApiGetArg(int32_t, endpoint) m3ApiGetArg(int32_t, bdf);
    uint32_t owner = 0;
    int32_t rc = pci_config_guest_check(bdf, 0);
    if (rc == 0) {
        rc = pci_requester_context(endpoint, &owner);
    }
    if (rc == 0) {
        rc = pci_function_check(owner, (uint16_t)bdf);
    }
    m3ApiReturn(rc);
}

m3ApiRawFunction(wasmos_pci_config_write_for) {
    m3ApiReturnType(int32_t) m3ApiGetArg(int32_t, endpoint) m3ApiGetArg(int32_t, bdf)
        m3ApiGetArg(int32_t, reg) m3ApiGetArg(int32_t, value);
    uint32_t owner = 0;
    int32_t rc = pci_config_guest_check(bdf, reg);
    if (rc == 0) {
        rc = pci_requester_context(endpoint, &owner);
    }
    if (rc == 0) {
        rc = pci_config_write_checked(owner, (uint16_t)bdf, (uint8_t)reg, (uint32_t)value);
    }
    m3ApiReturn(rc);
}

m3ApiRawFunction(wasmos_pci_config_write) {
    m3ApiReturnType(int32_t) m3ApiGetArg(int32_t, bdf) m3ApiGetArg(int32_t, reg)
        m3ApiGetArg(int32_t, value);
    int32_t rc = pci_config_guest_check(bdf, reg);
    if (rc != 0) {
        m3ApiReturn(rc);
    }
    pci_config_write32((uint16_t)bdf, (uint8_t)reg, (uint32_t)value);
    m3ApiReturn(0);
}

/* hostcalls.yaml `pci_config_write_width`: pci_config_write's checks on the
 * dword holding `reg`, then the width and its alignment. */
m3ApiRawFunction(wasmos_pci_config_write_width) {
    m3ApiReturnType(int32_t) m3ApiGetArg(int32_t, bdf) m3ApiGetArg(int32_t, reg)
        m3ApiGetArg(int32_t, value) m3ApiGetArg(int32_t, width);
    if (reg < 0 || reg > 0xFF || (width != 1 && width != 2 && width != 4) ||
        (reg & (width - 1)) != 0) {
        m3ApiReturn(WASMOS_INVAL);
    }
    int32_t rc = pci_config_guest_check(bdf, reg & 0xFC);
    if (rc != 0) {
        m3ApiReturn(rc);
    }
    (void)pci_config_write_width((uint16_t)bdf, (uint8_t)reg, (uint32_t)width, (uint32_t)value);
    m3ApiReturn(0);
}

/* Write to an absolute x86 I/O port.  `port` must be 0..0xFFFF and the caller must hold the
 * io.port capability for that exact port (allowlist, so a probe-and-skip denial is normal).
 * out8/out16 also reject a `value` that does not fit the width; out32 does not range-check
 * `value` because all 32 bits are meaningful.  Returns 0, WASMOS_ERR_IO_BAD_PORT,
 * WASMOS_ERR_IO_NOT_AUTHORIZED, or WASMOS_ERR_IO_NO_PORT_SPACE. */
m3ApiRawFunction(wasmos_io_out8) {
    m3ApiReturnType(int32_t) m3ApiGetArg(int32_t, port) m3ApiGetArg(int32_t, value)
        uint32_t context_id = 0;
    if (port < 0 || port > 0xFFFF || value < 0 || value > 0xFF) {
        m3ApiReturn(WASMOS_ERR_IO_BAD_PORT);
    }
    if (current_process_context(&context_id) != 0 ||
        require_io_capability(context_id, (uint16_t)port, 1u) != 0) {
        m3ApiReturn(WASMOS_ERR_IO_NOT_AUTHORIZED);
    }
    if (arch_port_out8((uint16_t)port, (uint8_t)value) != 0) {
        m3ApiReturn(WASMOS_ERR_IO_NO_PORT_SPACE);
    }
    m3ApiReturn(0);
}

m3ApiRawFunction(wasmos_io_out16) {
    m3ApiReturnType(int32_t) m3ApiGetArg(int32_t, port) m3ApiGetArg(int32_t, value)
        uint32_t context_id = 0;
    if (port < 0 || port > 0xFFFF || value < 0 || value > 0xFFFF) {
        m3ApiReturn(WASMOS_ERR_IO_BAD_PORT);
    }
    if (current_process_context(&context_id) != 0 ||
        require_io_capability(context_id, (uint16_t)port, 2u) != 0) {
        m3ApiReturn(WASMOS_ERR_IO_NOT_AUTHORIZED);
    }
    if (arch_port_out16((uint16_t)port, (uint16_t)value) != 0) {
        m3ApiReturn(WASMOS_ERR_IO_NO_PORT_SPACE);
    }
    m3ApiReturn(0);
}

m3ApiRawFunction(wasmos_io_out32) {
    m3ApiReturnType(int32_t) m3ApiGetArg(int32_t, port) m3ApiGetArg(int32_t, value)
        uint32_t context_id = 0;
    if (port < 0 || port > 0xFFFF) {
        m3ApiReturn(WASMOS_ERR_IO_BAD_PORT);
    }
    if (current_process_context(&context_id) != 0 ||
        require_io_capability(context_id, (uint16_t)port, 4u) != 0) {
        m3ApiReturn(WASMOS_ERR_IO_NOT_AUTHORIZED);
    }
    if (arch_port_out32((uint16_t)port, (uint32_t)value) != 0) {
        m3ApiReturn(WASMOS_ERR_IO_NO_PORT_SPACE);
    }
    m3ApiReturn(0);
}

/* Issue the conventional short I/O delay (a dummy write to port 0x80).  Gated on the io.port
 * capability for port 0x80 specifically.  Returns 0, WASMOS_ERR_IO_NOT_AUTHORIZED, or
 * WASMOS_ERR_IO_NO_PORT_SPACE. */
m3ApiRawFunction(wasmos_io_wait) {
    m3ApiReturnType(int32_t) uint32_t context_id = 0;
    if (current_process_context(&context_id) != 0 ||
        require_io_capability(context_id, 0x80, 1u) != 0) {
        m3ApiReturn(WASMOS_ERR_IO_NOT_AUTHORIZED);
    }
    if (arch_port_out8(0x80u, 0u) != 0) {
        m3ApiReturn(WASMOS_ERR_IO_NO_PORT_SPACE);
    }
    m3ApiReturn(0);
}

/* Write 32-bit `color` to the framebuffer pixel at (x, y).  No capability gates this call.
 * The coordinates are passed on as u32, so a negative one becomes a large positive value and
 * is refused as an off-screen coordinate.  Returns framebuffer_put_pixel's code: 0,
 * WASMOS_ERR_FRAMEBUFFER_NOT_PRESENT when no framebuffer was handed over at boot (or it has no
 * stride), or WASMOS_INVAL when (x, y) is outside it. */
m3ApiRawFunction(wasmos_framebuffer_pixel) {
    m3ApiReturnType(int32_t) m3ApiGetArg(int32_t, x) m3ApiGetArg(int32_t, y)
        m3ApiGetArg(int32_t, color)
            m3ApiReturn(framebuffer_put_pixel((uint32_t)x, (uint32_t)y, (uint32_t)color));
}

/* Copy the GOP framebuffer descriptor (framebuffer_info_t: base, size, width, height, stride,
 * format) into the caller's linear memory at out_ptr.  `len` is the caller's capacity and must
 * be at least sizeof(framebuffer_info_t); exactly the struct is written regardless of a larger
 * `len`.  out_ptr is a wasm32 linear-memory offset and a range outside linear memory TRAPS the
 * module via m3ApiCheckMem.  Returns 0 on success, WASMOS_INVAL for a non-positive `len`,
 * WASMOS_ERR_FRAMEBUFFER_TOO_SMALL, framebuffer_get_info's code when no framebuffer exists,
 * WASMOS_ERR_KERNEL_BAD_POINTER, WASMOS_ERR_KERNEL_NO_CALLER, or
 * WASMOS_ERR_KERNEL_COPY_FAILED. */
m3ApiRawFunction(wasmos_framebuffer_info) {
    m3ApiReturnType(int32_t) m3ApiGetArgMem(uint8_t*, out_ptr) m3ApiGetArg(int32_t, len)

        if (len <= 0) {
        m3ApiReturn(WASMOS_INVAL);
    }
    if (len < (int32_t)sizeof(framebuffer_info_t)) {
        m3ApiReturn(WASMOS_ERR_FRAMEBUFFER_TOO_SMALL);
    }
    if (!out_ptr) {
        m3ApiReturn(WASMOS_INVAL);
    }
    framebuffer_info_t info = {0};
    wasmos_error_code_t info_rc = framebuffer_get_info(&info);
    if (info_rc != WASMOS_OK) {
        m3ApiReturn(info_rc);
    }
    m3ApiCheckMem(out_ptr, (uint32_t)len);
    process_t* proc = process_get(process_current_pid());
    if (!proc || proc->context_id == 0) {
        m3ApiReturn(WASMOS_ERR_KERNEL_NO_CALLER);
    }
    uint64_t out_user = 0;
    if (wasm_user_va_from_host_ptr(proc->context_id,
                                   (const uint8_t*)_mem,
                                   (uint64_t)m3_GetMemorySize(runtime),
                                   out_ptr,
                                   (uint32_t)len,
                                   &out_user) != 0 ||
        mm_user_range_permitted(
            proc->context_id, out_user, (uint64_t)(uint32_t)len, MEM_REGION_FLAG_WRITE) != 0) {
        m3ApiReturn(WASMOS_ERR_KERNEL_BAD_POINTER);
    }
    if (mm_copy_to_user(proc->context_id, out_user, &info, sizeof(info)) != 0) {
        m3ApiReturn(WASMOS_ERR_KERNEL_COPY_FAILED);
    }
    m3ApiReturn(0);
}

/* Remap the caller's linear-memory pages at wasm32 offset `ptr` onto the framebuffer's
 * physical pages, so guest writes there land in the display.  `size` must be page-aligned and
 * at least the framebuffer size, and the user VA the offset resolves to must be page-aligned.
 * Whatever the guest had in that window is replaced -- the caller owns picking a window it is
 * not using.  Requires POLICY_ACTION_MMIO_MAP; "no caller" and "not authorized" stay distinct
 * codes.  A per-page failure leaves the pages already remapped in place and returns
 * WASMOS_ERR_KERNEL_MAP_FAILED.  Returns 0 on success, else WASMOS_INVAL,
 * WASMOS_ERR_KERNEL_UNALIGNED, WASMOS_ERR_FRAMEBUFFER_TOO_SMALL, framebuffer_get_info's code,
 * WASMOS_ERR_KERNEL_NO_CALLER, WASMOS_ERR_KERNEL_NOT_AUTHORIZED, WASMOS_ERR_KERNEL_NO_WINDOW,
 * or WASMOS_ERR_KERNEL_BAD_POINTER. */
m3ApiRawFunction(wasmos_framebuffer_map) {
    m3ApiReturnType(int32_t) m3ApiGetArg(int32_t, ptr) m3ApiGetArg(int32_t, size)

        if (ptr < 0 || size <= 0) {
        m3ApiReturn(WASMOS_INVAL);
    }
    if ((size & 0xFFF) != 0) {
        m3ApiReturn(WASMOS_ERR_KERNEL_UNALIGNED);
    }

    framebuffer_info_t info = {0};
    wasmos_error_code_t info_rc = framebuffer_get_info(&info);
    if (info_rc != WASMOS_OK) {
        m3ApiReturn(info_rc);
    }
    if ((uint32_t)size < info.framebuffer_size) {
        m3ApiReturn(WASMOS_ERR_FRAMEBUFFER_TOO_SMALL);
    }

    /* Split, so "no caller" and "not permitted to map MMIO" stay distinct --
     * the same conflation the io family had. */
    process_t* proc = process_get(process_current_pid());
    if (!proc || proc->context_id == 0) {
        m3ApiReturn(WASMOS_ERR_KERNEL_NO_CALLER);
    }
    if (require_mmio_capability(proc->context_id) != 0) {
        m3ApiReturn(WASMOS_ERR_KERNEL_NOT_AUTHORIZED);
    }

    mm_context_t* ctx = mm_context_get(proc->context_id);
    if (!ctx || ctx->root_table == 0) {
        m3ApiReturn(WASMOS_ERR_KERNEL_NO_CALLER);
    }

    /* Map the physical framebuffer over caller-provided linear-memory pages.
     * Resolve the WASM offset into the process-owned user VA explicitly. */
    uint32_t off32 = (uint32_t)ptr;
    uint32_t map_size32 = (uint32_t)size;
    if ((uint64_t)off32 + (uint64_t)map_size32 > (uint64_t)m3_GetMemorySize(runtime)) {
        m3ApiReturn(WASMOS_ERR_KERNEL_NO_WINDOW);
    }
    uint64_t virt = 0;
    int va_rc = wasm_user_va_from_offset(proc->context_id, off32, map_size32, &virt);
    int perm_rc = 0;
    if (va_rc == 0) {
        perm_rc = mm_user_range_permitted(
            proc->context_id, virt, (uint64_t)map_size32, MEM_REGION_FLAG_WRITE);
    }
    if (va_rc != 0 || perm_rc != 0) {
        m3ApiReturn(WASMOS_ERR_KERNEL_BAD_POINTER);
    }
    if ((virt & 0xFFFULL) != 0) {
        m3ApiReturn(WASMOS_ERR_KERNEL_UNALIGNED);
    }

    uint64_t pages = (uint64_t)map_size32 / 0x1000ULL;
    if (pages == 0) {
        klog_write("[framebuffer-map] zero pages\n");
        m3ApiReturn(WASMOS_INVAL);
    }
    uint64_t cur_virt = virt;
    uint64_t cur_phys = info.framebuffer_base;
    for (uint64_t i = 0; i < pages; ++i) {
        (void)paging_unmap_4k_in_root(ctx->root_table, cur_virt);
        if (paging_map_4k_in_root(ctx->root_table,
                                  cur_virt,
                                  cur_phys,
                                  MEM_REGION_FLAG_READ | MEM_REGION_FLAG_WRITE |
                                      MEM_REGION_FLAG_USER) < 0) {
            m3ApiReturn(WASMOS_ERR_KERNEL_MAP_FAILED);
        }
        cur_virt += 0x1000ULL;
        cur_phys += 0x1000ULL;
    }
    m3ApiReturn(0);
}

/* Driver-owned DMA region allocation. The region is allocated from low
 * physical memory, mapped into a non-overlapping window in the caller's linear
 * memory, and reclaimed on process reap via wasm3_release_pid().
 *
 * `pages` is 1..1024 4 KiB pages and `cache_policy` must be WASMOS_REGION_CACHE_WB.
 * out_phys_off is a wasm32 linear-memory offset at which the kernel stores the u64 physical
 * base; it is bounds-checked before the placement that may grow linear memory, which only
 * raises the bound.  It is a page remap, so guest writes reach the exact pages the device
 * DMAs.  Requires POLICY_ACTION_DMA_BUFFER, an approved DMA window
 * covering the allocation, and room in the caller's declared page budget, which the successful
 * path charges.  Returns the wasm32 offset of the mapped region (>= 0), else a negative
 * WASMOS_ERR_DMA_* code (INVALID, DENY, UNAVAILABLE, RANGE); every failure after the
 * allocation returns the pages first. */
m3ApiRawFunction(wasmos_region_alloc) {
    m3ApiReturnType(int32_t) m3ApiGetArg(int32_t, pages) m3ApiGetArg(int32_t, cache_policy)
        m3ApiGetArg(int32_t, out_phys_off)

            if (pages <= 0 || (uint32_t)pages > DMA_REGION_MAX_PAGES || out_phys_off < 0) {
        m3ApiReturn(WASMOS_ERR_DMA_INVALID);
    }
    if (cache_policy != WASMOS_REGION_CACHE_WB) {
        m3ApiReturn(WASMOS_ERR_DMA_INVALID);
    }

    process_t* proc = process_get(process_current_pid());
    if (!proc || proc->context_id == 0 || require_dma_capability(proc->context_id) != 0) {
        m3ApiReturn(WASMOS_ERR_DMA_DENY);
    }

    uint32_t mem_size = 0;
    uint8_t* mem_base = m3_GetMemory(runtime, &mem_size, 0);
    if (!mem_base || mem_size == 0 ||
        (uint64_t)(uint32_t)out_phys_off + sizeof(uint64_t) > (uint64_t)mem_size) {
        m3ApiReturn(WASMOS_ERR_DMA_INVALID);
    }

    uint64_t region_bytes = (uint64_t)(uint32_t)pages * 0x1000ULL;
    wasm_dma_region_map_t* tracked = wasm_dma_region_map_reserve(proc->pid);
    if (!tracked) {
        m3ApiReturn(WASMOS_ERR_LINMEM_UNTRACKED);
    }
    uint64_t phys_base = 0;
    int32_t reserve_rc = dma_region_reserve(proc->context_id, (uint32_t)pages, &phys_base);
    if (reserve_rc != WASMOS_ERR_NONE) {
        wasm_dma_region_map_cancel(tracked);
        m3ApiReturn(reserve_rc);
    }

    uint64_t off64 = 0;
    uint32_t placed_off = 0;
    uint8_t found = 0;
    if (wasm_linmem_place_overlay(runtime, proc, region_bytes, &placed_off) == WASMOS_OK) {
        off64 = (uint64_t)placed_off;
        found = 1;
    }

    if (!found) {
        dma_region_unreserve(proc->context_id, phys_base, (uint32_t)pages);
        wasm_dma_region_map_cancel(tracked);
        m3ApiReturn(WASMOS_ERR_DMA_UNAVAILABLE);
    }
    /* Placement may have grown linear memory, so re-read the base and size
     * rather than trusting what was captured before it. out_phys_off was
     * bounds-checked against the old size, and growth only raises it. */
    mem_base = m3_GetMemory(runtime, &mem_size, 0);
    if (!mem_base || mem_size == 0) {
        dma_region_unreserve(proc->context_id, phys_base, (uint32_t)pages);
        wasm_dma_region_map_cancel(tracked);
        m3ApiReturn(WASMOS_ERR_DMA_UNAVAILABLE);
    }

    uint32_t off32 = (uint32_t)off64;
    uint64_t virt = 0;
    if (wasm_user_va_from_offset(proc->context_id, off32, (uint32_t)region_bytes, &virt) != 0 ||
        mm_user_range_permitted(proc->context_id, virt, region_bytes, MEM_REGION_FLAG_WRITE) != 0 ||
        (virt & 0xFFFULL) != 0) {
        dma_region_unreserve(proc->context_id, phys_base, (uint32_t)pages);
        wasm_dma_region_map_cancel(tracked);
        m3ApiReturn(WASMOS_ERR_DMA_INVALID);
    }
    if (mm_context_map_physical(proc->context_id,
                                virt,
                                phys_base,
                                region_bytes,
                                MEM_REGION_FLAG_READ | MEM_REGION_FLAG_WRITE |
                                    MEM_REGION_FLAG_USER) != 0) {
        dma_region_unreserve(proc->context_id, phys_base, (uint32_t)pages);
        wasm_dma_region_map_cancel(tracked);
        m3ApiReturn(WASMOS_ERR_DMA_UNAVAILABLE);
    }

    /* The pages are already exclusively allocated from the PFA, so unlike
     * shared mappings they remain stable for the process lifetime without an
     * extra pin reference; wasm3_release_pid() returns them on reap. */
    wasm_dma_region_map_set(tracked, off32, (uint32_t)region_bytes, phys_base, (uint32_t)pages);
    __builtin_memcpy(mem_base + (uint32_t)out_phys_off, &phys_base, sizeof(uint64_t));
    m3ApiReturn(off32);
}

/* Map the firmware ACPI table memory holding [phys, phys+size) into the caller's linear
 * memory and return the wasm32 offset of the byte at `phys` (abi/hostcalls.yaml `phys_map`).
 * phys_lo/phys_hi form the 64-bit address; neither it nor `size` need be page-aligned.  The
 * window covers the whole pages the range touches, is placed in the pinned arena above the
 * module's data (wasm_linmem_place_overlay), and is a remap in the process's own address
 * space: the kernel's linear-memory slot alias keeps its own frames, so teardown frees only
 * those and never the firmware's.  The window is reserved in the DMA-region table with no
 * physical backing, so reap releases nothing for it, and recorded in phys_map.h's table so a
 * range inside it resolves to it instead of mapping again.  Requires POLICY_ACTION_MMIO_MAP.
 * Returns the offset (>= 0), else WASMOS_INVAL, WASMOS_ERR_KERNEL_NO_CALLER,
 * WASMOS_ERR_KERNEL_NOT_AUTHORIZED, WASMOS_ERR_KERNEL_PHYS_NOT_FIRMWARE,
 * WASMOS_ERR_KERNEL_NO_WINDOW, WASMOS_ERR_KERNEL_MAP_FAILED, or WASMOS_ERR_KERNEL_TOO_LARGE
 * when the offset does not fit the signed result. */
m3ApiRawFunction(wasmos_phys_map) {
    m3ApiReturnType(int32_t) m3ApiGetArg(int32_t, phys_lo) m3ApiGetArg(int32_t, phys_hi)
        m3ApiGetArg(int32_t, size)

            uint64_t phys = ((uint64_t)(uint32_t)phys_hi << 32) | (uint64_t)(uint32_t)phys_lo;
    uint64_t page = 0;
    uint32_t pages = 0;
    if (size <= 0 || phys_map_span(phys, (uint64_t)(uint32_t)size, &page, &pages) != 0) {
        m3ApiReturn(WASMOS_INVAL);
    }

    process_t* proc = process_get(process_current_pid());
    if (!proc || proc->context_id == 0) {
        m3ApiReturn(WASMOS_ERR_KERNEL_NO_CALLER);
    }
    if (require_mmio_capability(proc->context_id) != 0) {
        m3ApiReturn(WASMOS_ERR_KERNEL_NOT_AUTHORIZED);
    }
    const uint64_t region_bytes = (uint64_t)pages * 0x1000ULL;
    if (!pfa_range_is_firmware_table(page, region_bytes)) {
        m3ApiReturn(WASMOS_ERR_KERNEL_PHYS_NOT_FIRMWARE);
    }

    uint32_t held = 0;
    if (!phys_map_window_find(proc->pid, phys, (uint64_t)(uint32_t)size, &held)) {
        wasm_dma_region_map_t* tracked = wasm_dma_region_map_reserve(proc->pid);
        if (!tracked) {
            m3ApiReturn(WASMOS_ERR_LINMEM_UNTRACKED);
        }
        uint32_t placed_off = 0;
        if (wasm_linmem_place_overlay(runtime, proc, region_bytes, &placed_off) != WASMOS_OK) {
            wasm_dma_region_map_cancel(tracked);
            m3ApiReturn(WASMOS_ERR_KERNEL_NO_WINDOW);
        }
        uint64_t virt = 0;
        if (wasm_user_va_from_offset(proc->context_id, placed_off, (uint32_t)region_bytes, &virt) !=
                0 ||
            (virt & 0xFFFULL) != 0) {
            wasm_dma_region_map_cancel(tracked);
            m3ApiReturn(WASMOS_ERR_KERNEL_NO_WINDOW);
        }
        if (mm_context_map_physical(proc->context_id,
                                    virt,
                                    page,
                                    region_bytes,
                                    MEM_REGION_FLAG_READ | MEM_REGION_FLAG_WRITE |
                                        MEM_REGION_FLAG_USER) != 0) {
            wasm_dma_region_map_cancel(tracked);
            m3ApiReturn(WASMOS_ERR_KERNEL_MAP_FAILED);
        }
        wasm_dma_region_map_set(tracked, placed_off, (uint32_t)region_bytes, 0, 0);
        phys_map_window_t window = {
            .pid = proc->pid, .offset = placed_off, .phys = page, .pages = pages, .slot_va = 0};
        if (phys_map_window_record(&window) != 0) {
            m3ApiReturn(WASMOS_ERR_KERNEL_NO_WINDOW);
        }
        held = placed_off + (uint32_t)(phys - page);
    }
    if (held > 0x7FFFFFFFu) {
        m3ApiReturn(WASMOS_ERR_KERNEL_TOO_LARGE);
    }
    m3ApiReturn((int32_t)held);
}

/* Register the caller's BUFFER_KIND_TRANSFER xfer-buffer (id) as the kernel klog ring.  The
 * caller (the VT) has already acquired + mapped + wasmos_ringbuf_init'd it; the kernel takes
 * no retain and reaches the pages through the higher-half alias, so the caller must hold the
 * buffer for as long as the kernel logs into it.  Ownership is enforced by
 * xfer_buffer_describe inside klog_register_ring, which resolves the id against the caller's
 * context, so no extra capability gate is needed here.  notify_endpoint receives the
 * VT_IPC_KLOG_NOTIFY doorbell and must be owned by the caller (checked in
 * klog_register_ring); a negative value registers the ring without a doorbell.  Returns 0,
 * WASMOS_INVAL for a non-positive id, WASMOS_ERR_KERNEL_NO_CALLER, or klog_register_ring's
 * packed code when the id or the notify endpoint is foreign, or the region does not hold an
 * initialised ring. */
m3ApiRawFunction(wasmos_klog_register_ring) {
    m3ApiReturnType(int32_t) m3ApiGetArg(int32_t, id) m3ApiGetArg(int32_t, notify_endpoint)

        process_t* proc = process_get(process_current_pid());
    if (!proc || proc->context_id == 0) {
        m3ApiReturn(WASMOS_ERR_KERNEL_NO_CALLER);
    }
    if (id <= 0) {
        m3ApiReturn(WASMOS_INVAL);
    }
    uint32_t notify = (notify_endpoint > 0) ? (uint32_t)notify_endpoint : 0u;
    m3ApiReturn(klog_register_ring(proc->context_id, (uint32_t)id, notify));
}

/* Transmit `len` bytes of the caller's linear memory at `ptr` on COM1 for the console ring's
 * owner (serial_owner_write).  A zero `len` is a no-op success; a negative one is WASMOS_INVAL,
 * and a range outside linear memory TRAPS the module via m3ApiCheckMem.  Returns 0,
 * WASMOS_ERR_KERNEL_NO_CALLER, or WASMOS_ERR_KERNEL_NOT_AUTHORIZED when the caller did not
 * register the console ring. */
m3ApiRawFunction(wasmos_serial_owner_write) {
    m3ApiReturnType(int32_t) m3ApiGetArgMem(const char*, ptr) m3ApiGetArg(int32_t, len)

        if (len < 0) {
        m3ApiReturn(WASMOS_INVAL);
    }
    if (len == 0) {
        m3ApiReturn(0);
    }
    m3ApiCheckMem(ptr, (uint32_t)len);
    uint32_t context_id = 0;
    if (current_process_context(&context_id) != 0) {
        m3ApiReturn(WASMOS_ERR_KERNEL_NO_CALLER);
    }
    m3ApiReturn(serial_owner_write(context_id, ptr, (uint32_t)len));
}

/* hostcalls.yaml `console_ring_consumed`: wake the writers waiting for room in the
 * console ring the caller registered (console_ring_consumed). */
m3ApiRawFunction(wasmos_console_ring_consumed) {
    m3ApiReturnType(int32_t) uint32_t context_id = 0;
    if (current_process_context(&context_id) != 0) {
        m3ApiReturn(WASMOS_ERR_KERNEL_NO_CALLER);
    }
    m3ApiReturn(console_ring_consumed(context_id));
}

/* hostcalls.yaml `console_pty_owner_set`: record or forget a pseudo slot's
 * owner for the process manager's pin check (console_pty_owner_set). */
m3ApiRawFunction(wasmos_console_pty_owner_set) {
    m3ApiReturnType(int32_t) m3ApiGetArg(uint32_t, slot) m3ApiGetArg(uint32_t, owner_context)
        uint32_t context_id = 0;
    if (current_process_context(&context_id) != 0) {
        m3ApiReturn(WASMOS_ERR_KERNEL_NO_CALLER);
    }
    m3ApiReturn(console_pty_owner_set(context_id, slot, owner_context));
}

/* hostcalls.yaml `xfer_buffer_lent_by`: whether the caller's borrow on a
 * transfer buffer came from `lender_context` with `flags`
 * (xfer_buffer_check_lent). */
m3ApiRawFunction(wasmos_xfer_buffer_lent_by) {
    m3ApiReturnType(int32_t) m3ApiGetArg(uint32_t, buffer_id) m3ApiGetArg(uint32_t, lender_context)
        m3ApiGetArg(uint32_t, flags) uint32_t context_id = 0;
    if (current_process_context(&context_id) != 0) {
        m3ApiReturn(WASMOS_ERR_XFER_BUFFER_INVALID_CONTEXT);
    }
    m3ApiReturn(xfer_buffer_check_lent(buffer_id, context_id, lender_context, flags, NULL));
}

/* hostcalls.yaml `xfer_buffer_lent_borrow`: xfer_buffer_lent_by answering with
 * the id of the borrow it checked (xfer_buffer_check_lent). */
m3ApiRawFunction(wasmos_xfer_buffer_lent_borrow) {
    m3ApiReturnType(int32_t) m3ApiGetArg(uint32_t, buffer_id) m3ApiGetArg(uint32_t, lender_context)
        m3ApiGetArg(uint32_t, flags) uint32_t context_id = 0;
    uint32_t borrow_id = 0;
    if (current_process_context(&context_id) != 0) {
        m3ApiReturn(WASMOS_ERR_XFER_BUFFER_INVALID_CONTEXT);
    }
    int rc = xfer_buffer_check_lent(buffer_id, context_id, lender_context, flags, &borrow_id);
    m3ApiReturn(rc != WASMOS_ERR_NONE ? rc : (int32_t)borrow_id);
}

/* hostcalls.yaml `console_ctty_of`: a process's controlling vt slot, for the
 * vt only (console_ctty_of); an `out` outside linear memory traps the module
 * via m3ApiCheckMem. */
m3ApiRawFunction(wasmos_console_ctty_of) {
    m3ApiReturnType(int32_t) m3ApiGetArg(uint32_t, context) m3ApiGetArgMem(uint32_t*, out)
        m3ApiCheckMem(out, sizeof(uint32_t));
    uint32_t context_id = 0;
    if (current_process_context(&context_id) != 0) {
        m3ApiReturn(WASMOS_ERR_KERNEL_NO_CALLER);
    }
    uint32_t ctty = 0;
    int32_t rc = console_ctty_of(context_id, context, &ctty);
    if (rc == 0) {
        memcpy(out, &ctty, sizeof(ctty));
    }
    m3ApiReturn(rc);
}

/* Route hardware IRQ line `irq_line` to the caller's context, delivering each interrupt as an
 * IPC message to `msg_endpoint`.  Requires POLICY_ACTION_IRQ_CONTROL.  Returns irq_register's
 * result (0 on success), WASMOS_ERR_IRQ_BAD_LINE, WASMOS_ERR_IRQ_BAD_ENDPOINT, or
 * WASMOS_ERR_IRQ_NOT_AUTHORIZED. */
m3ApiRawFunction(wasmos_irq_route_ipc) {
    m3ApiReturnType(int32_t) m3ApiGetArg(int32_t, irq_line) m3ApiGetArg(int32_t, msg_endpoint)

        uint32_t context_id = 0;
    if (irq_line < 0) {
        m3ApiReturn(WASMOS_ERR_IRQ_BAD_LINE);
    }
    if (msg_endpoint < 0) {
        m3ApiReturn(WASMOS_ERR_IRQ_BAD_ENDPOINT);
    }
    if (current_process_context(&context_id) != 0 ||
        require_irq_route_capability(context_id) != 0) {
        m3ApiReturn(WASMOS_ERR_IRQ_NOT_AUTHORIZED);
    }
    m3ApiReturn(irq_register(context_id, (uint32_t)irq_line, (uint32_t)msg_endpoint));
}

/* Acknowledge and re-arm IRQ line `irq_line` for the caller after handling a delivered
 * interrupt; a level-triggered line stays masked until this runs.  No capability is enforced
 * -- the ack is applied to the caller's own registration on that line, so it is only
 * meaningful for a line the caller already had routed.  Returns irq_ack's result,
 * WASMOS_ERR_IRQ_BAD_LINE, or WASMOS_ERR_IRQ_NOT_AUTHORIZED when the caller has no
 * context. */
m3ApiRawFunction(wasmos_irq_ack) {
    m3ApiReturnType(int32_t) m3ApiGetArg(int32_t, irq_line)

        uint32_t context_id = 0;
    if (irq_line < 0) {
        m3ApiReturn(WASMOS_ERR_IRQ_BAD_LINE);
    }
    if (current_process_context(&context_id) != 0) {
        m3ApiReturn(WASMOS_ERR_IRQ_NOT_AUTHORIZED);
    }
    m3ApiReturn(irq_ack(context_id, (uint32_t)irq_line));
}

/* Set trigger mode and polarity for IRQ line `irq_line` (WASMOS_IRQ_TRIGGER_LEVEL /
 * WASMOS_IRQ_POLARITY_LOW), as pci-bus does for PCI INTx lines.  Requires
 * POLICY_ACTION_IRQ_CONTROL.  Acts on the line globally, not per context.  Returns
 * irq_configure's result, WASMOS_ERR_IRQ_BAD_LINE, or WASMOS_ERR_IRQ_NOT_AUTHORIZED. */
m3ApiRawFunction(wasmos_irq_configure) {
    m3ApiReturnType(int32_t) m3ApiGetArg(int32_t, irq_line) m3ApiGetArg(int32_t, flags)

        uint32_t context_id = 0;
    if (irq_line < 0) {
        m3ApiReturn(WASMOS_ERR_IRQ_BAD_LINE);
    }
    if (current_process_context(&context_id) != 0 ||
        require_irq_route_capability(context_id) != 0) {
        m3ApiReturn(WASMOS_ERR_IRQ_NOT_AUTHORIZED);
    }
    m3ApiReturn(irq_configure((uint32_t)irq_line, (uint32_t)flags));
}

/* Remove the caller's routing of IRQ line `irq_line`.  Requires POLICY_ACTION_IRQ_CONTROL.
 * Returns irq_unregister's result, WASMOS_ERR_IRQ_BAD_LINE, or
 * WASMOS_ERR_IRQ_NOT_AUTHORIZED. */
m3ApiRawFunction(wasmos_irq_unroute) {
    m3ApiReturnType(int32_t) m3ApiGetArg(int32_t, irq_line)

        uint32_t context_id = 0;
    if (irq_line < 0) {
        m3ApiReturn(WASMOS_ERR_IRQ_BAD_LINE);
    }
    if (current_process_context(&context_id) != 0 ||
        require_irq_route_capability(context_id) != 0) {
        m3ApiReturn(WASMOS_ERR_IRQ_NOT_AUTHORIZED);
    }
    m3ApiReturn(irq_unregister(context_id, (uint32_t)irq_line));
}

/* Allocate an MSI vector bound to one of the caller's endpoints. The kernel owns
 * the vector namespace; the caller passes the returned address/data pair to the
 * bus driver that programs the device (pci-bus, PCI_IPC_MSI_BIND).  An MSI vector is
 * edge-triggered and exclusively owned, so its events need no wasmos_irq_ack.  `out` is a
 * wasm32 linear-memory offset at which the 16-byte descriptor (address_lo, address_hi, data,
 * vector) is written through the interpreter's own pointer; a range outside linear memory
 * TRAPS the module via m3ApiCheckMem.  Requires POLICY_ACTION_IRQ_CONTROL.  Returns msi_alloc's
 * result (0 on success), WASMOS_ERR_MSI_BAD_ENDPOINT, or WASMOS_ERR_MSI_NOT_AUTHORIZED. */
m3ApiRawFunction(wasmos_msi_alloc) {
    typedef struct {
        uint32_t address_lo;
        uint32_t address_hi;
        uint32_t data;
        uint32_t vector;
    } msi_desc_t;
    m3ApiReturnType(int32_t) m3ApiGetArg(int32_t, endpoint) m3ApiGetArgMem(msi_desc_t*, out)
        m3ApiCheckMem(out, sizeof(msi_desc_t));
    uint32_t context_id = 0;
    if (endpoint < 0) {
        m3ApiReturn(WASMOS_ERR_MSI_BAD_ENDPOINT);
    }
    if (current_process_context(&context_id) != 0 ||
        require_irq_route_capability(context_id) != 0) {
        m3ApiReturn(WASMOS_ERR_MSI_NOT_AUTHORIZED);
    }
    m3ApiReturn(msi_alloc(context_id,
                          (uint32_t)endpoint,
                          &out->address_lo,
                          &out->address_hi,
                          &out->data,
                          &out->vector));
}

/* Release MSI vector `vector`, which must have been allocated by the caller, returning it to
 * the free pool.  Mask the device's table entry first (PCI_IPC_MSI_UNBIND) or the device can
 * still raise a vector that is no longer bound.  Requires POLICY_ACTION_IRQ_CONTROL.  Returns
 * msi_free's result (0 on success), WASMOS_ERR_MSI_BAD_VECTOR, or
 * WASMOS_ERR_MSI_NOT_AUTHORIZED. */
m3ApiRawFunction(wasmos_msi_free) {
    m3ApiReturnType(int32_t) m3ApiGetArg(int32_t, vector)

        uint32_t context_id = 0;
    if (vector < 0) {
        m3ApiReturn(WASMOS_ERR_MSI_BAD_VECTOR);
    }
    if (current_process_context(&context_id) != 0 ||
        require_irq_route_capability(context_id) != 0) {
        m3ApiReturn(WASMOS_ERR_MSI_NOT_AUTHORIZED);
    }
    m3ApiReturn(msi_free(context_id, (uint32_t)vector));
}

/* Poke a memory-mapped device register (pci-bus placing an MSI-X table entry).
 * mmio_write32_phys refuses anything overlapping system RAM, so the mmio.map
 * capability buys MMIO access, not arbitrary physical memory access.  phys_lo/phys_hi form the
 * 64-bit target address.  Requires POLICY_ACTION_MMIO_MAP.  Returns mmio_write32_phys's result
 * (0 on success) or WASMOS_ERR_MSI_NOT_AUTHORIZED when the caller has no context or lacks the
 * capability. */
m3ApiRawFunction(wasmos_mmio_write32) {
    m3ApiReturnType(int32_t) m3ApiGetArg(int32_t, phys_lo) m3ApiGetArg(int32_t, phys_hi)
        m3ApiGetArg(int32_t, value)

            uint32_t context_id = 0;
    if (current_process_context(&context_id) != 0 || require_mmio_capability(context_id) != 0) {
        m3ApiReturn(WASMOS_ERR_MSI_NOT_AUTHORIZED);
    }
    uint64_t phys = ((uint64_t)(uint32_t)phys_hi << 32) | (uint64_t)(uint32_t)phys_lo;
    m3ApiReturn(mmio_write32_phys(phys, (uint32_t)value));
}

/* Power the machine off.  Gated by policy_require, which KILLS a denied caller rather than
 * answering it, so WASMOS_ERR_KERNEL_NOT_AUTHORIZED is only reached if the process could not
 * be killed; on success the call does not return.  WASMOS_ERR_KERNEL_NO_CALLER when the
 * caller's context cannot be resolved. */
m3ApiRawFunction(wasmos_system_halt) {
    m3ApiReturnType(int32_t) uint32_t context_id = 0;
    if (current_process_context(&context_id) != 0) {
        m3ApiReturn(WASMOS_ERR_KERNEL_NO_CALLER);
    }
    if (require_system_control_capability(context_id) != 0) {
        m3ApiReturn(WASMOS_ERR_KERNEL_NOT_AUTHORIZED);
    }
    kernel_system_shutdown(WASMOS_SHUTDOWN_REASON_HALT, context_id);
    m3ApiReturn(0);
}

/* Reboot the machine.  Same capability handling and same codes as wasmos_system_halt. */
m3ApiRawFunction(wasmos_system_reboot) {
    m3ApiReturnType(int32_t) uint32_t context_id = 0;
    if (current_process_context(&context_id) != 0) {
        m3ApiReturn(WASMOS_ERR_KERNEL_NO_CALLER);
    }
    if (require_system_control_capability(context_id) != 0) {
        m3ApiReturn(WASMOS_ERR_KERNEL_NOT_AUTHORIZED);
    }
    kernel_system_shutdown(WASMOS_SHUTDOWN_REASON_REBOOT, context_id);
    m3ApiReturn(0);
}

/* Copy the ACPI RSDP blob handed over at boot into the caller's linear memory at out_ptr and
 * store its byte length as a u32 at out_len_ptr.  Both are wasm32 linear-memory offsets
 * written by the kernel, and a range outside linear memory TRAPS the module via m3ApiCheckMem.
 * The blob is copied whole or not at all: it is refused with WASMOS_ERR_KERNEL_TOO_LARGE when
 * it exceeds `max_len`, never truncated.  Returns 0 on success, WASMOS_INVAL for a
 * non-positive `max_len`, WASMOS_NOENT when no RSDP was handed over,
 * WASMOS_ERR_KERNEL_BAD_POINTER, WASMOS_ERR_KERNEL_NO_CALLER, or
 * WASMOS_ERR_KERNEL_COPY_FAILED. */
m3ApiRawFunction(wasmos_acpi_rsdp_info) {
    m3ApiReturnType(int32_t) m3ApiGetArgMem(uint8_t*, out_ptr)
        m3ApiGetArgMem(uint32_t*, out_len_ptr) m3ApiGetArg(int32_t, max_len)

            if (max_len <= 0) {
        m3ApiReturn(WASMOS_INVAL);
    }
    if (!g_wasm_boot_info || !g_wasm_boot_info->rsdp || g_wasm_boot_info->rsdp_length == 0) {
        m3ApiReturn(WASMOS_NOENT); /* no ACPI RSDP was handed over at boot */
    }
    uint32_t len = g_wasm_boot_info->rsdp_length;
    if (len > (uint32_t)max_len) {
        m3ApiReturn(WASMOS_ERR_KERNEL_TOO_LARGE);
    }
    m3ApiCheckMem(out_ptr, len);
    m3ApiCheckMem(out_len_ptr, sizeof(uint32_t));
    process_t* proc = process_get(process_current_pid());
    if (!proc || proc->context_id == 0) {
        m3ApiReturn(WASMOS_ERR_KERNEL_NO_CALLER);
    }
    uint64_t out_user = 0;
    uint64_t out_len_user = 0;
    if (wasm_user_va_from_host_ptr(proc->context_id,
                                   (const uint8_t*)_mem,
                                   (uint64_t)m3_GetMemorySize(runtime),
                                   out_ptr,
                                   len,
                                   &out_user) != 0 ||
        mm_user_range_permitted(proc->context_id, out_user, len, MEM_REGION_FLAG_WRITE) != 0 ||
        wasm_user_va_from_host_ptr(proc->context_id,
                                   (const uint8_t*)_mem,
                                   (uint64_t)m3_GetMemorySize(runtime),
                                   out_len_ptr,
                                   sizeof(uint32_t),
                                   &out_len_user) != 0 ||
        mm_user_range_permitted(
            proc->context_id, out_len_user, sizeof(uint32_t), MEM_REGION_FLAG_WRITE) != 0) {
        m3ApiReturn(WASMOS_ERR_KERNEL_BAD_POINTER);
    }

    const uint8_t* src = ptr_cast(uint8_t, g_wasm_boot_info->rsdp);
    if (wasm_copy_to_user_bytes(proc->context_id, out_user, src, len) != 0) {
        m3ApiReturn(WASMOS_ERR_KERNEL_COPY_FAILED);
    }
    if (wasm_copy_to_user_bytes(proc->context_id, out_len_user, &len, sizeof(len)) != 0) {
        m3ApiReturn(WASMOS_ERR_KERNEL_COPY_FAILED);
    }
    m3ApiReturn(0);
}

/* hostcalls.yaml `acpi_rsdp_phys`: store the RSDP's firmware physical address
 * (kernel_boot_rsdp_phys) at out_ptr.  Returns 0, WASMOS_NOENT when no RSDP was handed
 * over, WASMOS_ERR_KERNEL_BAD_POINTER, WASMOS_ERR_KERNEL_NO_CALLER, or
 * WASMOS_ERR_KERNEL_COPY_FAILED. */
m3ApiRawFunction(wasmos_acpi_rsdp_phys) {
    m3ApiReturnType(int32_t);
    m3ApiGetArgMem(uint64_t*, out_ptr);
    uint64_t phys = kernel_boot_rsdp_phys();
    if (phys == 0) {
        m3ApiReturn(WASMOS_NOENT);
    }
    m3ApiCheckMem(out_ptr, sizeof(uint64_t));
    process_t* proc = process_get(process_current_pid());
    if (!proc || proc->context_id == 0) {
        m3ApiReturn(WASMOS_ERR_KERNEL_NO_CALLER);
    }
    uint64_t out_user = 0;
    if (wasm_user_va_from_host_ptr(proc->context_id,
                                   (const uint8_t*)_mem,
                                   (uint64_t)m3_GetMemorySize(runtime),
                                   out_ptr,
                                   sizeof(uint64_t),
                                   &out_user) != 0 ||
        mm_user_range_permitted(
            proc->context_id, out_user, sizeof(uint64_t), MEM_REGION_FLAG_WRITE) != 0) {
        m3ApiReturn(WASMOS_ERR_KERNEL_BAD_POINTER);
    }
    if (wasm_copy_to_user_bytes(proc->context_id, out_user, &phys, sizeof(phys)) != 0) {
        m3ApiReturn(WASMOS_ERR_KERNEL_COPY_FAILED);
    }
    m3ApiReturn(0);
}

/* Copy the NUL-terminated name of boot module `index` into the caller's linear memory at
 * out_ptr, truncated to out_len-1 bytes.  Only modules of type BOOT_MODULE_TYPE_WASMOS_APP
 * that parse as an app image are visible.  out_ptr is a wasm32 linear-memory offset written by
 * the kernel; a range outside linear memory TRAPS the module via m3ApiCheckMem.  Returns the
 * TRUE name length so a caller can detect truncation -- note the name is staged through a
 * 64-byte kernel buffer, so a name of 64 bytes or more is truncated to 63 even when out_len
 * would have held it, while the returned length still reports the full one.  Otherwise
 * WASMOS_INVAL, WASMOS_NOENT when there is no such module,
 * WASMOS_ERR_KERNEL_BAD_POINTER, WASMOS_ERR_KERNEL_NO_CALLER, or
 * WASMOS_ERR_KERNEL_COPY_FAILED. */
m3ApiRawFunction(wasmos_boot_module_name) {
    m3ApiReturnType(int32_t) m3ApiGetArg(int32_t, index) m3ApiGetArgMem(char*, out_ptr)
        m3ApiGetArg(int32_t, out_len)

            if (index < 0 || out_len <= 0) {
        m3ApiReturn(WASMOS_INVAL);
    }
    m3ApiCheckMem(out_ptr, (uint32_t)out_len);
    process_t* proc = process_get(process_current_pid());
    if (!proc || proc->context_id == 0) {
        m3ApiReturn(WASMOS_ERR_KERNEL_NO_CALLER);
    }
    uint64_t out_user = 0;
    if (wasm_user_va_from_host_ptr(proc->context_id,
                                   (const uint8_t*)_mem,
                                   (uint64_t)m3_GetMemorySize(runtime),
                                   out_ptr,
                                   (uint32_t)out_len,
                                   &out_user) != 0 ||
        mm_user_range_permitted(
            proc->context_id, out_user, (uint64_t)(uint32_t)out_len, MEM_REGION_FLAG_WRITE) != 0) {
        m3ApiReturn(WASMOS_ERR_KERNEL_BAD_POINTER);
    }

    char local_name[64];
    uint32_t name_len = 0;
    if (boot_module_name_at((uint32_t)index, local_name, sizeof(local_name), &name_len) != 0) {
        m3ApiReturn(WASMOS_NOENT); /* no module at that index */
    }
    uint32_t copy_len = name_len;
    if (copy_len >= (uint32_t)out_len) {
        copy_len = (uint32_t)out_len - 1U;
    }
    if (wasm_copy_to_user_bytes(proc->context_id, out_user, local_name, copy_len) != 0) {
        m3ApiReturn(WASMOS_ERR_KERNEL_COPY_FAILED);
    }
    char nul = '\0';
    if (wasm_copy_to_user_bytes(proc->context_id, out_user + (uint64_t)copy_len, &nul, 1) != 0) {
        m3ApiReturn(WASMOS_ERR_KERNEL_COPY_FAILED);
    }
    m3ApiReturn((int32_t)name_len);
}

/* Return the number of entries in the boot initfs image, after validating its header (magic,
 * version, entry size, and that the entry table lies inside the image).  Returns the count,
 * WASMOS_ERR_FS_NO_IMAGE when the image is absent or its header does not validate, or
 * hostcall_value_check's WASMOS_ERR_KERNEL_TOO_LARGE if the count cannot be expressed on the
 * i32 it shares with the error codes. */
m3ApiRawFunction(wasmos_initfs_entry_count) {
    m3ApiReturnType(int32_t) const wasmos_initfs_header_t* hdr = 0;
    const uint8_t* base = 0;
    if (initfs_header_get(&hdr, &base) != 0) {
        m3ApiReturn(WASMOS_ERR_FS_NO_IMAGE);
    }
    wasmos_error_code_t count_rc = hostcall_value_check(hdr->entry_count);
    if (count_rc != WASMOS_OK) {
        m3ApiReturn(count_rc);
    }
    m3ApiReturn((int32_t)hdr->entry_count);
}

/* Copy the NUL-terminated path of initfs entry `index` into the caller's linear memory at
 * out_ptr, truncated to out_len-1 bytes.  out_ptr is a wasm32 linear-memory offset written by
 * the kernel; a range outside linear memory TRAPS the module via m3ApiCheckMem.  Returns the
 * TRUE path length, not the truncated one, so a caller can tell its buffer was too small.
 * Otherwise WASMOS_INVAL, WASMOS_ERR_FS_NOT_FOUND, hostcall_name_clamp's code,
 * WASMOS_ERR_KERNEL_BAD_POINTER, WASMOS_ERR_KERNEL_NO_CALLER, or
 * WASMOS_ERR_KERNEL_COPY_FAILED. */
m3ApiRawFunction(wasmos_initfs_entry_name) {
    m3ApiReturnType(int32_t) m3ApiGetArg(int32_t, index) m3ApiGetArgMem(char*, out_ptr)
        m3ApiGetArg(int32_t, out_len)

            if (index < 0 || out_len <= 0) {
        m3ApiReturn(WASMOS_INVAL);
    }
    m3ApiCheckMem(out_ptr, (uint32_t)out_len);
    process_t* proc = process_get(process_current_pid());
    if (!proc || proc->context_id == 0) {
        m3ApiReturn(WASMOS_ERR_KERNEL_NO_CALLER);
    }
    uint64_t out_user = 0;
    if (wasm_user_va_from_host_ptr(proc->context_id,
                                   (const uint8_t*)_mem,
                                   (uint64_t)m3_GetMemorySize(runtime),
                                   out_ptr,
                                   (uint32_t)out_len,
                                   &out_user) != 0 ||
        mm_user_range_permitted(
            proc->context_id, out_user, (uint64_t)(uint32_t)out_len, MEM_REGION_FLAG_WRITE) != 0) {
        m3ApiReturn(WASMOS_ERR_KERNEL_BAD_POINTER);
    }

    wasmos_initfs_entry_t entry;
    if (initfs_entry_at((uint32_t)index, &entry) != 0) {
        m3ApiReturn(WASMOS_ERR_FS_NOT_FOUND);
    }
    uint32_t name_len = 0;
    uint32_t copy_len = 0;
    wasmos_error_code_t clamp_rc = hostcall_name_clamp(
        entry.path, (uint32_t)sizeof(entry.path), (uint32_t)out_len, &name_len, &copy_len);
    if (clamp_rc != WASMOS_OK) {
        m3ApiReturn(clamp_rc);
    }
    if (copy_len > 0 &&
        wasm_copy_to_user_bytes(proc->context_id, out_user, entry.path, copy_len) != 0) {
        m3ApiReturn(WASMOS_ERR_KERNEL_COPY_FAILED);
    }

    char nul = '\0';
    if (wasm_copy_to_user_bytes(proc->context_id, out_user + (uint64_t)copy_len, &nul, 1) != 0) {
        m3ApiReturn(WASMOS_ERR_KERNEL_COPY_FAILED);
    }

    /* The TRUE length, so a caller can tell its buffer was too small. */
    m3ApiReturn((int32_t)name_len);
}

/* Return the payload size in bytes of initfs entry `index`, WASMOS_ERR_FS_NOT_FOUND for a
 * negative index or one past the end, or hostcall_value_check's WASMOS_ERR_KERNEL_TOO_LARGE if
 * the size cannot be expressed on the i32 it shares with the error codes. */
m3ApiRawFunction(wasmos_initfs_entry_size) {
    m3ApiReturnType(int32_t) m3ApiGetArg(int32_t, index) wasmos_initfs_entry_t entry;
    if (index < 0 || initfs_entry_at((uint32_t)index, &entry) != 0) {
        m3ApiReturn(WASMOS_ERR_FS_NOT_FOUND);
    }
    wasmos_error_code_t size_rc = hostcall_value_check(entry.size);
    if (size_rc != WASMOS_OK) {
        m3ApiReturn(size_rc);
    }
    m3ApiReturn((int32_t)entry.size);
}

/* Copy up to `len` bytes of initfs entry `index`, starting at byte `offset`, into the caller's
 * linear memory at out_ptr (a wasm32 linear-memory offset; a range outside linear memory TRAPS
 * the module via m3ApiCheckMem).  Returns the number of bytes actually copied: a trailing
 * chunk is CLAMPED to what remains rather than refused, and an `offset` at or past the end
 * copies nothing and returns 0.  Otherwise WASMOS_INVAL for a negative `index`/`offset` or a
 * non-positive `len`, WASMOS_ERR_FS_NOT_FOUND, WASMOS_ERR_KERNEL_BAD_POINTER,
 * WASMOS_ERR_KERNEL_NO_CALLER, or WASMOS_ERR_KERNEL_COPY_FAILED. */
m3ApiRawFunction(wasmos_initfs_entry_copy) {
    m3ApiReturnType(int32_t) m3ApiGetArg(int32_t, index) m3ApiGetArgMem(uint8_t*, out_ptr)
        m3ApiGetArg(int32_t, len) m3ApiGetArg(int32_t, offset)

            if (index < 0 || len <= 0 || offset < 0) {
        m3ApiReturn(WASMOS_INVAL);
    }
    m3ApiCheckMem(out_ptr, (uint32_t)len);
    process_t* proc = process_get(process_current_pid());
    if (!proc || proc->context_id == 0) {
        m3ApiReturn(WASMOS_ERR_KERNEL_NO_CALLER);
    }
    uint64_t out_user = 0;
    if (wasm_user_va_from_host_ptr(proc->context_id,
                                   (const uint8_t*)_mem,
                                   (uint64_t)m3_GetMemorySize(runtime),
                                   out_ptr,
                                   (uint32_t)len,
                                   &out_user) != 0 ||
        mm_user_range_permitted(
            proc->context_id, out_user, (uint64_t)(uint32_t)len, MEM_REGION_FLAG_WRITE) != 0) {
        m3ApiReturn(WASMOS_ERR_KERNEL_BAD_POINTER);
    }

    wasmos_initfs_entry_t entry;
    if (initfs_entry_at((uint32_t)index, &entry) != 0) {
        m3ApiReturn(WASMOS_ERR_FS_NOT_FOUND);
    }
    if ((uint32_t)offset >= entry.size) {
        m3ApiReturn(0);
    }
    uint32_t copy_len = (uint32_t)len;
    uint32_t available = entry.size - (uint32_t)offset;
    if (copy_len > available) {
        copy_len = available;
    }
    const uint8_t* src = (const uint8_t*)g_wasm_boot_info->initfs + entry.offset + (uint32_t)offset;
    if (wasm_copy_to_user_bytes(proc->context_id, out_user, src, copy_len) != 0) {
        m3ApiReturn(WASMOS_ERR_KERNEL_COPY_FAILED);
    }
    m3ApiReturn((int32_t)copy_len);
}

/* Resolve the path at path_ptr/path_len (a wasm32 linear-memory range read by the kernel; a
 * range outside linear memory TRAPS the module via m3ApiCheckMem) to an initfs entry index.
 * Leading '/' characters and one optional "init/" prefix are stripped, and the remainder is
 * matched case-insensitively against each entry's full stored path and then against its
 * basename, so "app.wasm" finds "apps/app.wasm".  Returns the entry index, WASMOS_INVAL for a
 * non-positive `path_len` or a path that is empty once stripped,
 * WASMOS_ERR_FS_PATH_TOO_LONG at 112 bytes or more, WASMOS_ERR_FS_NO_IMAGE,
 * WASMOS_ERR_FS_NOT_FOUND, WASMOS_ERR_KERNEL_BAD_POINTER, WASMOS_ERR_KERNEL_NO_CALLER, or
 * WASMOS_ERR_KERNEL_COPY_FAILED. */
m3ApiRawFunction(wasmos_initfs_find_path) {
    m3ApiReturnType(int32_t) m3ApiGetArgMem(const char*, path_ptr) m3ApiGetArg(int32_t, path_len)

        if (path_len <= 0) {
        m3ApiReturn(WASMOS_INVAL);
    }
    if (path_len >= 112) {
        m3ApiReturn(WASMOS_ERR_FS_PATH_TOO_LONG);
    }
    m3ApiCheckMem(path_ptr, (uint32_t)path_len);
    process_t* proc = process_get(process_current_pid());
    if (!proc || proc->context_id == 0) {
        m3ApiReturn(WASMOS_ERR_KERNEL_NO_CALLER);
    }
    uint64_t path_user = 0;
    if (wasm_user_va_from_host_ptr(proc->context_id,
                                   (const uint8_t*)_mem,
                                   (uint64_t)m3_GetMemorySize(runtime),
                                   path_ptr,
                                   (uint32_t)path_len,
                                   &path_user) != 0 ||
        mm_user_range_permitted(
            proc->context_id, path_user, (uint64_t)(uint32_t)path_len, MEM_REGION_FLAG_READ) != 0) {
        m3ApiReturn(WASMOS_ERR_KERNEL_BAD_POINTER);
    }

    char local_path[112];
    if (mm_copy_from_user(proc->context_id, local_path, path_user, (uint64_t)(uint32_t)path_len) !=
        0) {
        m3ApiReturn(WASMOS_ERR_KERNEL_COPY_FAILED);
    }
    local_path[path_len] = '\0';

    uint32_t ri = 0;
    while (local_path[ri] == '/') {
        ri++;
    }
    if ((local_path[ri] == 'i' || local_path[ri] == 'I') &&
        (local_path[ri + 1] == 'n' || local_path[ri + 1] == 'N') &&
        (local_path[ri + 2] == 'i' || local_path[ri + 2] == 'I') &&
        (local_path[ri + 3] == 't' || local_path[ri + 3] == 'T') && local_path[ri + 4] == '/') {
        ri += 5;
    }
    if (local_path[ri] == '\0') {
        m3ApiReturn(WASMOS_INVAL);
    }
    const wasmos_initfs_header_t* hdr = 0;
    const uint8_t* base = 0;
    if (initfs_header_get(&hdr, &base) != 0) {
        m3ApiReturn(WASMOS_ERR_FS_NO_IMAGE);
    }
    for (uint32_t i = 0; i < hdr->entry_count; ++i) {
        wasmos_initfs_entry_t entry;
        if (initfs_entry_at(i, &entry) != 0) {
            continue;
        }
        if (strcasecmp(entry.path, &local_path[ri]) == 0) {
            m3ApiReturn((int32_t)i);
        }
        const char* base_name = entry.path;
        for (uint32_t j = 0; entry.path[j] != '\0'; ++j) {
            if (entry.path[j] == '/') {
                base_name = &entry.path[j + 1];
            }
        }
        if (strcasecmp(base_name, &local_path[ri]) == 0) {
            m3ApiReturn((int32_t)i);
        }
    }
    m3ApiReturn(WASMOS_ERR_FS_NOT_FOUND);
}

/* Write `len` bytes from the caller's linear memory at `ptr` to the caller's controlling text
 * slot, or to the kernel log when it has none (console_write_slot), waiting for the vt when
 * its console ring is full.  A zero `len` is a no-op success; a negative one is WASMOS_INVAL. `ptr`
 * is a wasm32 linear-memory range and one outside linear memory TRAPS the module via
 * m3ApiCheckMem.  The vt's console ring carries the text to the screen and serial, so this
 * writes only to the kernel — both runtimes.  Returns 0. */
m3ApiRawFunction(wasmos_console_write) {
    m3ApiReturnType(int32_t) m3ApiGetArgMem(const char*, ptr) m3ApiGetArg(int32_t, len)

        if (len < 0) {
        m3ApiReturn(WASMOS_INVAL);
    }
    if (len == 0) {
        m3ApiReturn(0); /* nothing to write is not a failure */
    }
    m3ApiCheckMem(ptr, (uint32_t)len);
    /* m3ApiGetArgMem/m3ApiCheckMem bound ptr inside linear memory, and the
     * pointer they produce is the same one the interpreter dereferences, so it
     * is used as-is rather than re-derived from the offset.  console_write_slot
     * may park the thread until the vt drains the console ring, as a blocking
     * receive does; the guest buffer is only read. */
    console_write_slot(process_current_ctty(), ptr, (uint32_t)len);
    m3ApiReturn(0);
}

/* Emit `tag` and the caller's pid as hex to the serial trace, on the unlocked path so it also
 * works from contexts holding the serial lock.  The whole body is compiled out unless tracing
 * is enabled, and nothing terminates the line.  Always returns 0.  WARP's counterpart is a
 * no-op, so marks do not print there. */
m3ApiRawFunction(wasmos_debug_mark) {
    m3ApiReturnType(int32_t) m3ApiGetArg(int32_t, tag)
        trace_write_unlocked("[wasm] debug_mark tag=");
    trace_do(serial_write_hex64_unlocked((uint64_t)(uint32_t)tag));
    trace_write_unlocked("[wasm] debug_mark pid=");
    trace_do(serial_write_hex64_unlocked((uint64_t)process_current_pid()));
    m3ApiReturn(0);
}

/* Dump the caller's user page-table kernel mappings to the kernel log and, for a ring-3
 * caller, verify no low-half slot survives in its root table.  Returns 0,
 * WASMOS_ERR_KERNEL_LOW_SLOT_PRESENT when that verification fails, or
 * WASMOS_ERR_KERNEL_NO_CALLER when the caller or its root table cannot be resolved.
 *
 * The ring-3 gate means the verification does not run for a wasm3-hosted process, whose
 * context stays a kernel-mode context.  WARP's counterpart verifies unconditionally
 * instead, because its guests reach CPL=3 without proc->ctx ever being set to user mode. */
m3ApiRawFunction(wasmos_kmap_dump) {
    m3ApiReturnType(int32_t) process_t* proc = process_get(process_current_pid());
    if (!proc || proc->context_id == 0) {
        m3ApiReturn(WASMOS_ERR_KERNEL_NO_CALLER);
    }
    uint64_t root = mm_context_root_table(proc->context_id);
    if (!root) {
        m3ApiReturn(WASMOS_ERR_KERNEL_NO_CALLER);
    }
    paging_dump_user_root_kernel_mappings(root);
    if (arch_context_is_user(&proc->ctx)) {
        m3ApiReturn(paging_verify_user_root_no_low_slot(root, 1) == 0
                        ? 0
                        : WASMOS_ERR_KERNEL_LOW_SLOT_PRESENT);
    }
    m3ApiReturn(0);
}

/* Same dump as wasmos_kmap_dump, for every active process rather than the caller.  A process
 * whose entry or context cannot be resolved is skipped, and one whose root table cannot be
 * resolved counts as a failure.  Returns 0 when every context passed and
 * WASMOS_ERR_KERNEL_LOW_SLOT_PRESENT when any did not.
 *
 * The per-context label is unconditional kernel log, not trace: it is what attributes each
 * dump to a process, so gating it behind WASMOS_TRACE would leave the default build printing
 * page tables nobody can tell apart.  WARP's counterpart prints the same `pid=` and `name=`
 * fields in the same order, which is the shape tests/test_cli.py asserts.
 *
 * The trailing count is the honesty check on the loop above: every skip is silent, so without
 * it a dump that resolved NOTHING is indistinguishable from one that dumped every context.
 * Zero dumped contexts is WASMOS_ERR_KERNEL_NO_CONTEXT_DUMPED rather than success, because a
 * caller that asked for the system's mappings and received none was not served. */
m3ApiRawFunction(wasmos_kmap_dump_all) {
    m3ApiReturnType(int32_t) uint32_t count = process_count_active();
    uint32_t dumped = 0;
    int failures = 0;

    klog_write("[kmap] contexts begin\n");
    for (uint32_t i = 0; i < count; ++i) {
        uint32_t pid = 0;
        uint32_t parent_pid = 0;
        const char* name = 0;
        if (process_info_at_ex(i, &pid, &parent_pid, &name) != 0) {
            continue;
        }
        process_t* proc = process_get(pid);
        if (!proc || proc->context_id == 0) {
            continue;
        }
        uint64_t root = mm_context_root_table(proc->context_id);
        if (!root) {
            failures++;
            continue;
        }

        klog_printf("[kmap] pid=%u name=%s parent=%u ctx=%u ctx_root=%016llx\n",
                    (unsigned)pid,
                    name ? name : "(unknown)",
                    (unsigned)parent_pid,
                    (unsigned)proc->context_id,
                    (unsigned long long)root);
        dumped++;

        paging_dump_user_root_kernel_mappings(root);
        if (arch_context_is_user(&proc->ctx)) {
            if (paging_verify_user_root_no_low_slot(root, 1) != 0) {
                failures++;
            }
        }
    }
    klog_printf("[kmap] contexts end count=%u\n", (unsigned)dumped);
    if (dumped == 0) {
        m3ApiReturn(WASMOS_ERR_KERNEL_NO_CONTEXT_DUMPED);
    }
    m3ApiReturn(failures == 0 ? 0 : WASMOS_ERR_KERNEL_LOW_SLOT_PRESENT);
}

/* Read at most ONE byte from the serial console into the caller's linear memory at `ptr`.
 * `len` is only checked to be positive -- it bounds the caller's buffer, it does not batch --
 * and a zero `len` is WASMOS_INVAL rather than the no-op success console_write gives, because
 * a buffer with no room cannot receive a byte.  `ptr` is a wasm32 linear-memory offset and
 * only its first byte is checked and written.  Returns 1 when a byte was stored, otherwise
 * serial_read_char's rc (0 when nothing is queued -- this call does not block),
 * WASMOS_INVAL, WASMOS_ERR_KERNEL_BAD_POINTER, WASMOS_ERR_KERNEL_NO_CALLER, or
 * WASMOS_ERR_KERNEL_COPY_FAILED. */
m3ApiRawFunction(wasmos_console_read) {
    m3ApiReturnType(int32_t) m3ApiGetArgMem(char*, ptr) m3ApiGetArg(int32_t, len)

        /* A zero-capacity buffer cannot receive a byte, so it is INVAL, not the
         * no-op success console_write gives a zero-length write. Reporting 0
         * here would say "no byte was available", which is a different fact and
         * hides the caller's bug. WARP refuses it the same way. */
        if (len <= 0) {
        m3ApiReturn(WASMOS_INVAL);
    }
    m3ApiCheckMem(ptr, 1);
    process_t* proc = process_get(process_current_pid());
    if (!proc || proc->context_id == 0) {
        m3ApiReturn(WASMOS_ERR_KERNEL_NO_CALLER);
    }
    uint64_t ptr_user = 0;
    if (wasm_user_va_from_host_ptr(proc->context_id,
                                   (const uint8_t*)_mem,
                                   (uint64_t)m3_GetMemorySize(runtime),
                                   ptr,
                                   1,
                                   &ptr_user) != 0 ||
        mm_user_range_permitted(proc->context_id, ptr_user, 1, MEM_REGION_FLAG_WRITE) != 0) {
        m3ApiReturn(WASMOS_ERR_KERNEL_BAD_POINTER);
    }
    uint8_t ch = 0;
    int rc = serial_read_char(&ch);
    if (rc <= 0) {
        m3ApiReturn(rc);
    }
    char out = (char)ch;
    if (wasm_copy_to_user_bytes(proc->context_id, ptr_user, &out, 1) != 0) {
        m3ApiReturn(WASMOS_ERR_KERNEL_COPY_FAILED);
    }
    m3ApiReturn(1);
}

/* Re-read `len` bytes at wasm32 offset `ptr` through the caller's user mapping and copy them
 * back over the interpreter's own view of that range, so the two agree after something wrote
 * the pages behind the interpreter's back.  A zero `len` is a no-op success.  Returns 0,
 * WASMOS_INVAL for a negative `len`, WASMOS_ERR_KERNEL_BAD_POINTER,
 * WASMOS_ERR_KERNEL_NO_CALLER, or WASMOS_ERR_KERNEL_COPY_FAILED.  WARP's counterpart instead
 * touches the range with volatile reads, since there the two views are the same memory. */
m3ApiRawFunction(wasmos_sync_user_read) {
    m3ApiReturnType(int32_t) m3ApiGetArgMem(uint8_t*, ptr) m3ApiGetArg(int32_t, len)

        if (len < 0) {
        m3ApiReturn(WASMOS_INVAL);
    }
    if (len == 0) {
        m3ApiReturn(0);
    }
    m3ApiCheckMem(ptr, (uint32_t)len);
    process_t* proc = process_get(process_current_pid());
    if (!proc || proc->context_id == 0) {
        m3ApiReturn(WASMOS_ERR_KERNEL_NO_CALLER);
    }
    uint64_t ptr_user = 0;
    if (wasm_user_va_from_host_ptr(proc->context_id,
                                   (const uint8_t*)_mem,
                                   (uint64_t)m3_GetMemorySize(runtime),
                                   ptr,
                                   (uint32_t)len,
                                   &ptr_user) != 0 ||
        mm_user_range_permitted(
            proc->context_id, ptr_user, (uint64_t)(uint32_t)len, MEM_REGION_FLAG_READ) != 0) {
        m3ApiReturn(WASMOS_ERR_KERNEL_BAD_POINTER);
    }
    if (mm_copy_from_user(proc->context_id, ptr, ptr_user, (uint64_t)(uint32_t)len) != 0) {
        m3ApiReturn(WASMOS_ERR_KERNEL_COPY_FAILED);
    }
    m3ApiReturn(0);
}

/* Push the low byte of `ch` into the kernel serial input ring, where wasmos_input_read and
 * the console layer pick it up (the VT keyboard path).  A full ring drops the byte silently.
 * Always returns 0. */
m3ApiRawFunction(wasmos_input_push) {
    m3ApiReturnType(int32_t) m3ApiGetArg(int32_t, ch) serial_input_push((uint8_t)(ch & 0xFF));
    m3ApiReturn(0);
}

/* Take one byte from the kernel serial input ring.  Does not block: returns the byte as
 * 0..255, or WASMOS_AGAIN when the ring is empty, which is "nothing yet" rather than a
 * failure. */
m3ApiRawFunction(wasmos_input_read) {
    m3ApiReturnType(int32_t) uint8_t ch = 0;
    if (serial_input_read(&ch)) {
        m3ApiReturn((int32_t)ch);
    }
    m3ApiReturn(WASMOS_AGAIN); /* nothing queued, not a failure */
}

/* Register the context owning `endpoint` as the remote serial backend, resetting the kernel's
 * remote serial state so console reads are relayed to it.  Returns 0 on success, WASMOS_INVAL
 * for a negative `endpoint`, or serial_register_remote_driver's -1 when the endpoint is
 * IPC_ENDPOINT_NONE, unowned, or kernel-owned. */
m3ApiRawFunction(wasmos_serial_register) {
    m3ApiReturnType(int32_t) m3ApiGetArg(int32_t, endpoint) uint32_t endpoint_u32 = 0;
    if (wasm_arg_u32_nonneg(endpoint, &endpoint_u32) != 0) {
        m3ApiReturn(WASMOS_INVAL);
    }
    m3ApiReturn(serial_register_remote_driver(endpoint_u32));
}

m3ApiRawFunction(wasmos_proc_count) {
    m3ApiReturnType(int32_t) m3ApiReturn((int32_t)process_count_active());
}

/* Terminate the calling process with exit status `status`: the status is recorded and the
 * process yields as EXITED, so control does not come back and the trailing return is
 * unreachable.  Returns WASMOS_ERR_KERNEL_NO_CALLER only when the caller cannot be
 * resolved. */
m3ApiRawFunction(wasmos_proc_exit) {
    m3ApiReturnType(int32_t) m3ApiGetArg(int32_t, status) process_t* proc =
        process_get(process_current_pid());
    if (!proc) {
        m3ApiReturn(WASMOS_ERR_KERNEL_NO_CALLER);
    }
    process_set_exit_status(proc, status);
    process_yield(PROCESS_RUN_EXITED);
    m3ApiReturn(0);
}

/* Terminate the calling process with exit status `status` and exit reason `reason`, which
 * must be EXITED or DEVICE_GONE (process_exit_reason_self_ok): recorded, then the process
 * yields as EXITED and control does not come back. Returns
 * WASMOS_ERR_PROC_PM_BAD_EXIT_REASON for any other reason and WASMOS_ERR_KERNEL_NO_CALLER
 * when the caller cannot be resolved. */
m3ApiRawFunction(wasmos_proc_exit_reason) {
    m3ApiReturnType(int32_t) m3ApiGetArg(int32_t, status) m3ApiGetArg(uint32_t, reason)
        process_t* proc = process_get(process_current_pid());
    if (!proc) {
        m3ApiReturn(WASMOS_ERR_KERNEL_NO_CALLER);
    }
    if (!process_exit_reason_self_ok(reason)) {
        m3ApiReturn(WASMOS_ERR_PROC_PM_BAD_EXIT_REASON);
    }
    process_set_exit(proc, status, reason);
    process_yield(PROCESS_RUN_EXITED);
    m3ApiReturn(0);
}

/* Set the calling process's ready flag, the signal that its initialisation finished and a
 * spawner may treat the service as usable.  Setting the flag is all this does -- it wakes
 * nothing.  Returns 0 even when the caller cannot be resolved, in which case no flag is
 * set. */
m3ApiRawFunction(wasmos_proc_notify_ready) {
    m3ApiReturnType(int32_t) process_t* proc = process_get(process_current_pid());
    if (proc) {
        process_notify_ready(proc);
    }
    m3ApiReturn(0);
}

m3ApiRawFunction(wasmos_sched_ticks) {
    /* Monotonic: kept positive and wrapping at 2^31 so deltas stay correct.
     * A plain cast went negative at ~99 days of uptime at 250 Hz, and a
     * negative return is how this ABI spells "error". */
    m3ApiReturnType(int32_t) m3ApiReturn(hostcall_value_counter(timer_ticks()));
}

/* Return the number of processes currently in the ready queues.  WARP's counterpart is a stub
 * returning 0, so this number is only meaningful under wasm3. */
m3ApiRawFunction(wasmos_sched_ready_count) {
    m3ApiReturnType(int32_t) m3ApiReturn((int32_t)process_ready_count());
}

m3ApiRawFunction(wasmos_sched_cpu_count) {
    m3ApiReturnType(int32_t) m3ApiReturn((int32_t)g_cpu_count);
}

/* Fill the 16-byte record at `out` with the page-frame allocator's total and free byte counts.
 * `out` is a wasm32 linear-memory offset the kernel writes through the interpreter's own
 * pointer; a range outside linear memory TRAPS the module via m3ApiCheckMem.  Always
 * returns 0. */
m3ApiRawFunction(wasmos_physmem_stats) {
    typedef struct {
        uint64_t total_bytes;
        uint64_t free_bytes;
    } physmem_stats_t;
    m3ApiReturnType(int32_t) m3ApiGetArgMem(physmem_stats_t*, out)
        m3ApiCheckMem(out, sizeof(physmem_stats_t));
    out->total_bytes = pfa_total_bytes();
    out->free_bytes = pfa_free_bytes();
    m3ApiReturn(0);
}

/* hostcalls.yaml `ipc_endpoint_next`: the next endpoint after `after` owned by `pid`
 * (0 = any) into the record at `out`; an `out` outside linear memory traps the module
 * via m3ApiCheckMem. */
m3ApiRawFunction(wasmos_ipc_endpoint_next) {
    m3ApiReturnType(int32_t) m3ApiGetArg(uint32_t, after) m3ApiGetArg(uint32_t, pid)
        m3ApiGetArgMem(hostcall_ipc_endpoint_info_t*, out)
            m3ApiCheckMem(out, sizeof(hostcall_ipc_endpoint_info_t));
    hostcall_ipc_endpoint_info_t tmp;
    int32_t rc = hostcall_ipc_endpoint_next(after, pid, &tmp);
    if (rc == WASMOS_OK) {
        memcpy(out, &tmp, sizeof(tmp));
    }
    m3ApiReturn(rc);
}

/* hostcalls.yaml `ipc_endpoint_contacts`: `endpoint`'s hangup destinations from
 * `start`, as u32s into the `len` bytes at `out`; returns the total. */
m3ApiRawFunction(wasmos_ipc_endpoint_contacts) {
    m3ApiReturnType(int32_t) m3ApiGetArg(uint32_t, endpoint) m3ApiGetArg(uint32_t, start)
        m3ApiGetArgMem(uint32_t*, out) m3ApiGetArg(uint32_t, len) uint32_t cap =
            len / (uint32_t)sizeof(uint32_t);
    if (cap) {
        m3ApiCheckMem(out, cap * sizeof(uint32_t));
    }
    m3ApiReturn(hostcall_ipc_endpoint_contacts(endpoint, start, out, cap));
}

/* hostcalls.yaml `linmem_slots`: {used, limit, total} into the record at `out`; an
 * `out` outside linear memory traps the module via m3ApiCheckMem. */
m3ApiRawFunction(wasmos_linmem_slots) {
    typedef struct {
        uint32_t used;
        uint32_t limit;
        uint32_t total;
    } linmem_slot_stats_t;
    m3ApiReturnType(int32_t) m3ApiGetArgMem(linmem_slot_stats_t*, out)
        m3ApiCheckMem(out, sizeof(linmem_slot_stats_t));
    linmem_slot_stats(&out->used, &out->limit, &out->total);
    m3ApiReturn(0);
}

m3ApiRawFunction(wasmos_kernel_runtime) {
    m3ApiReturnType(int32_t) m3ApiReturn(0); /* wasm3 */
}

/* Fill the record at `out` with per-CPU scheduler counters for `cpu_id`: ready_count summed
 * over every priority band, the pid running there (0 if idle), and the steal, dispatch and
 * last-dispatched-pid counters.  `out` is a wasm32 linear-memory offset written through the
 * interpreter's own pointer; a range outside linear memory TRAPS the module via m3ApiCheckMem.
 * The counters are read without a lock, so the record is a sample rather than a consistent
 * snapshot.  Returns 0, or WASMOS_INVAL when `cpu_id` names no CPU. */
m3ApiRawFunction(wasmos_sched_cpu_stats) {
    typedef struct {
        uint32_t ready_count;
        uint32_t running_pid;
        uint32_t steal_count;
        uint32_t dispatch_count;
        uint32_t last_pid;
    } cpu_stats_t;
    m3ApiReturnType(int32_t) m3ApiGetArg(int32_t, cpu_id) m3ApiGetArgMem(cpu_stats_t*, out)
        m3ApiCheckMem(out, sizeof(cpu_stats_t));
    if (cpu_id < 0 || (uint32_t)cpu_id >= g_cpu_count) {
        m3ApiReturn(WASMOS_INVAL);
    }
    cpu_sched_t* cs = &g_cpus[(uint32_t)cpu_id].sched;
    uint32_t ready = 0;
    for (int p = 0; p < SCHED_PRIO_MAX; p++) {
        ready += cs->thread_count[p];
    }
    out->ready_count = ready;
    /* Read once: that CPU may switch away meanwhile and clear it. Process slots
     * are a static table, so a stale pointer still names a readable pid. */
    process_t* running =
        __atomic_load_n(&g_cpus[(uint32_t)cpu_id].current_process, __ATOMIC_ACQUIRE);
    out->running_pid = running ? running->pid : 0;
    out->steal_count = g_cpus[(uint32_t)cpu_id].steal_count;
    out->dispatch_count = g_cpus[(uint32_t)cpu_id].dispatch_count;
    out->last_pid = g_cpus[(uint32_t)cpu_id].last_dispatched_pid;
    m3ApiReturn(0);
}

m3ApiRawFunction(wasmos_sched_current_pid) {
    m3ApiReturnType(int32_t) m3ApiReturn((int32_t)process_current_pid());
}

/* Yield the CPU, leaving the caller runnable.  Returns 0 once it is scheduled again. */
m3ApiRawFunction(wasmos_sched_yield) {
    m3ApiReturnType(int32_t) process_yield(PROCESS_RUN_YIELDED);
    m3ApiReturn(0);
}

/* hostcalls.yaml `sched_sleep_ms`: block for at least `ms` milliseconds
 * (sched_sleep_ms in sched_event.h). */
m3ApiRawFunction(wasmos_sched_sleep_ms) {
    m3ApiReturnType(int32_t);
    m3ApiGetArg(int32_t, ms);
    if (ms < 0) {
        m3ApiReturn(WASMOS_INVAL);
    }
    sched_sleep_ms((uint32_t)ms);
    m3ApiReturn(0);
}

/* dl_load and dl_sym: wasm3 runs no link sets (docs/architecture/41-dynamic-
 * libraries.md, "wasm3"), so there is no library to load or look up. */
m3ApiRawFunction(wasmos_dl_load) {
    m3ApiReturnType(int32_t);
    m3ApiReturn(WASMOS_ERR_DL_RUNTIME);
}

m3ApiRawFunction(wasmos_dl_sym) {
    m3ApiReturnType(int32_t);
    m3ApiReturn(WASMOS_ERR_DL_RUNTIME);
}

m3ApiRawFunction(wasmos_thread_gettid) {
    m3ApiReturnType(int32_t) m3ApiReturn((int32_t)thread_current_tid());
}

/* Identical to wasmos_sched_yield: the yield is per process, and this name exists for the
 * threading-flavoured guest API. */
m3ApiRawFunction(wasmos_thread_yield) {
    m3ApiReturnType(int32_t) process_yield(PROCESS_RUN_YIELDED);
    m3ApiReturn(0);
}

/* Enumerate processes: look up the one at enumeration `index` and write its NUL-terminated
 * name into the caller's linear memory at `buf`, truncated to buf_len-1 bytes and staged
 * through a 256-byte kernel bounce buffer.  `buf` is a wasm32 linear-memory offset written by
 * the kernel; a range outside linear memory TRAPS the module via m3ApiCheckMem.  `index` is a
 * position in the active-process table, not a pid, and shifts as processes come and go.
 * Returns the pid, WASMOS_INVAL, WASMOS_NOENT when there is no process at `index`,
 * WASMOS_ERR_KERNEL_BAD_POINTER, WASMOS_ERR_KERNEL_NO_CALLER, or
 * WASMOS_ERR_KERNEL_COPY_FAILED. */
m3ApiRawFunction(wasmos_proc_info) {
    m3ApiReturnType(int32_t) m3ApiGetArg(int32_t, index) m3ApiGetArgMem(char*, buf)
        m3ApiGetArg(int32_t, buf_len)

            if (index < 0 || buf_len <= 0) {
        m3ApiReturn(WASMOS_INVAL);
    }
    m3ApiCheckMem(buf, (uint32_t)buf_len);
    process_t* proc = process_get(process_current_pid());
    if (!proc || proc->context_id == 0) {
        m3ApiReturn(WASMOS_ERR_KERNEL_NO_CALLER);
    }
    uint64_t buf_user = 0;
    if (wasm_user_va_from_host_ptr(proc->context_id,
                                   (const uint8_t*)_mem,
                                   (uint64_t)m3_GetMemorySize(runtime),
                                   buf,
                                   (uint32_t)buf_len,
                                   &buf_user) != 0 ||
        mm_user_range_permitted(
            proc->context_id, buf_user, (uint64_t)(uint32_t)buf_len, MEM_REGION_FLAG_WRITE) != 0) {
        m3ApiReturn(WASMOS_ERR_KERNEL_BAD_POINTER);
    }

    uint32_t pid = 0;
    const char* name = 0;
    if (process_info_at((uint32_t)index, &pid, &name) != 0) {
        m3ApiReturn(WASMOS_NOENT); /* no process at that index */
    }
    uint32_t out_cap = (uint32_t)buf_len;
    uint32_t copied = 0;
    char bounce[256];
    if (name) {
        while (name[copied] && copied + 1U < out_cap) {
            copied++;
        }
    }
    uint32_t out_len = copied + 1U; /* NUL-terminated */
    for (uint32_t i = 0; i < copied; ++i) {
        bounce[i % sizeof(bounce)] = name[i];
        if ((i % sizeof(bounce)) == (sizeof(bounce) - 1U)) {
            uint32_t chunk_base = i + 1U - (uint32_t)sizeof(bounce);
            if (mm_copy_to_user(proc->context_id,
                                buf_user + (uint64_t)chunk_base,
                                bounce,
                                (uint64_t)sizeof(bounce)) != 0) {
                m3ApiReturn(WASMOS_ERR_KERNEL_COPY_FAILED);
            }
        }
    }
    uint32_t tail = copied % (uint32_t)sizeof(bounce);
    if (tail > 0) {
        if (mm_copy_to_user(
                proc->context_id, buf_user + (uint64_t)(copied - tail), bounce, (uint64_t)tail) !=
            0) {
            m3ApiReturn(WASMOS_ERR_KERNEL_COPY_FAILED);
        }
    }
    bounce[0] = '\0';
    if (mm_copy_to_user(proc->context_id, buf_user + (uint64_t)(out_len - 1U), bounce, 1) != 0) {
        m3ApiReturn(WASMOS_ERR_KERNEL_COPY_FAILED);
    }
    m3ApiReturn((int32_t)pid);
}

/* wasmos_proc_info plus the parent pid, written as a u32 at `parent_ptr`.  Same enumeration
 * semantics, same truncation, same trap-on-out-of-range for both offsets, and the same return
 * value and code set. */
m3ApiRawFunction(wasmos_proc_info_ex) {
    m3ApiReturnType(int32_t) m3ApiGetArg(int32_t, index) m3ApiGetArgMem(char*, buf)
        m3ApiGetArg(int32_t, buf_len) m3ApiGetArgMem(uint32_t*, parent_ptr)

            if (index < 0 || buf_len <= 0) {
        m3ApiReturn(WASMOS_INVAL);
    }
    m3ApiCheckMem(buf, (uint32_t)buf_len);
    m3ApiCheckMem(parent_ptr, sizeof(uint32_t));
    process_t* proc = process_get(process_current_pid());
    if (!proc || proc->context_id == 0) {
        m3ApiReturn(WASMOS_ERR_KERNEL_NO_CALLER);
    }
    uint64_t buf_user = 0;
    uint64_t parent_user = 0;
    if (wasm_user_va_from_host_ptr(proc->context_id,
                                   (const uint8_t*)_mem,
                                   (uint64_t)m3_GetMemorySize(runtime),
                                   buf,
                                   (uint32_t)buf_len,
                                   &buf_user) != 0 ||
        mm_user_range_permitted(
            proc->context_id, buf_user, (uint64_t)(uint32_t)buf_len, MEM_REGION_FLAG_WRITE) != 0 ||
        wasm_user_va_from_host_ptr(proc->context_id,
                                   (const uint8_t*)_mem,
                                   (uint64_t)m3_GetMemorySize(runtime),
                                   parent_ptr,
                                   sizeof(uint32_t),
                                   &parent_user) != 0 ||
        mm_user_range_permitted(
            proc->context_id, parent_user, sizeof(uint32_t), MEM_REGION_FLAG_WRITE) != 0) {
        m3ApiReturn(WASMOS_ERR_KERNEL_BAD_POINTER);
    }

    uint32_t pid = 0;
    uint32_t parent_pid = 0;
    const char* name = 0;
    if (process_info_at_ex((uint32_t)index, &pid, &parent_pid, &name) != 0) {
        m3ApiReturn(WASMOS_NOENT); /* no process at that index */
    }
    if (mm_copy_to_user(proc->context_id, parent_user, &parent_pid, sizeof(parent_pid)) != 0) {
        m3ApiReturn(WASMOS_ERR_KERNEL_COPY_FAILED);
    }

    uint32_t out_cap = (uint32_t)buf_len;
    uint32_t copied = 0;
    char bounce[256];
    if (name) {
        while (name[copied] && copied + 1U < out_cap) {
            copied++;
        }
    }
    uint32_t out_len = copied + 1U; /* NUL-terminated */
    for (uint32_t i = 0; i < copied; ++i) {
        bounce[i % sizeof(bounce)] = name[i];
        if ((i % sizeof(bounce)) == (sizeof(bounce) - 1U)) {
            uint32_t chunk_base = i + 1U - (uint32_t)sizeof(bounce);
            if (mm_copy_to_user(proc->context_id,
                                buf_user + (uint64_t)chunk_base,
                                bounce,
                                (uint64_t)sizeof(bounce)) != 0) {
                m3ApiReturn(WASMOS_ERR_KERNEL_COPY_FAILED);
            }
        }
    }
    uint32_t tail = copied % (uint32_t)sizeof(bounce);
    if (tail > 0) {
        if (mm_copy_to_user(
                proc->context_id, buf_user + (uint64_t)(copied - tail), bounce, (uint64_t)tail) !=
            0) {
            m3ApiReturn(WASMOS_ERR_KERNEL_COPY_FAILED);
        }
    }
    bounce[0] = '\0';
    if (mm_copy_to_user(proc->context_id, buf_user + (uint64_t)(out_len - 1U), bounce, 1) != 0) {
        m3ApiReturn(WASMOS_ERR_KERNEL_COPY_FAILED);
    }
    m3ApiReturn((int32_t)pid);
}

/* wasmos_proc_info_ex plus a full per-process statistics record at `stats_ptr` (state,
 * block_reason, an 8-byte runtime tag, thread counts, current tid, context id, cpu ticks, and
 * the linear-memory/kstack/runtime/total byte figures).  Same enumeration semantics, same
 * truncation, same trap-on-out-of-range for all three offsets, and the same return value and code
 * set. */
m3ApiRawFunction(wasmos_proc_info_stats) {
    typedef struct {
        uint32_t state;
        uint32_t block_reason;
        char runtime_tag[8];
        uint32_t thread_count;
        uint32_t live_thread_count;
        uint32_t current_tid;
        uint32_t context_id;
        uint64_t cpu_ticks;
        uint64_t linmem_bytes;
        uint64_t thread_kstack_total_bytes;
        uint64_t runtime_bytes;
        uint64_t mem_total_bytes;
        uint32_t last_cpu;
    } wasm_proc_stats_t;

    m3ApiReturnType(int32_t) m3ApiGetArg(int32_t, index) m3ApiGetArgMem(char*, buf)
        m3ApiGetArg(int32_t, buf_len) m3ApiGetArgMem(uint32_t*, parent_ptr)
            m3ApiGetArgMem(wasm_proc_stats_t*, stats_ptr)

                if (index < 0 || buf_len <= 0) {
        m3ApiReturn(WASMOS_INVAL);
    }
    m3ApiCheckMem(buf, (uint32_t)buf_len);
    m3ApiCheckMem(parent_ptr, sizeof(uint32_t));
    m3ApiCheckMem(stats_ptr, sizeof(wasm_proc_stats_t));
    process_t* proc = process_get(process_current_pid());
    if (!proc || proc->context_id == 0) {
        m3ApiReturn(WASMOS_ERR_KERNEL_NO_CALLER);
    }
    uint64_t buf_user = 0;
    uint64_t parent_user = 0;
    uint64_t stats_user = 0;
    if (wasm_user_va_from_host_ptr(proc->context_id,
                                   (const uint8_t*)_mem,
                                   (uint64_t)m3_GetMemorySize(runtime),
                                   buf,
                                   (uint32_t)buf_len,
                                   &buf_user) != 0 ||
        mm_user_range_permitted(
            proc->context_id, buf_user, (uint64_t)(uint32_t)buf_len, MEM_REGION_FLAG_WRITE) != 0 ||
        wasm_user_va_from_host_ptr(proc->context_id,
                                   (const uint8_t*)_mem,
                                   (uint64_t)m3_GetMemorySize(runtime),
                                   parent_ptr,
                                   sizeof(uint32_t),
                                   &parent_user) != 0 ||
        mm_user_range_permitted(
            proc->context_id, parent_user, sizeof(uint32_t), MEM_REGION_FLAG_WRITE) != 0 ||
        wasm_user_va_from_host_ptr(proc->context_id,
                                   (const uint8_t*)_mem,
                                   (uint64_t)m3_GetMemorySize(runtime),
                                   stats_ptr,
                                   sizeof(wasm_proc_stats_t),
                                   &stats_user) != 0 ||
        mm_user_range_permitted(
            proc->context_id, stats_user, sizeof(wasm_proc_stats_t), MEM_REGION_FLAG_WRITE) != 0) {
        m3ApiReturn(WASMOS_ERR_KERNEL_BAD_POINTER);
    }

    uint32_t pid = 0;
    uint32_t parent_pid = 0;
    const char* name = 0;
    process_stats_t stats = {0};
    if (process_info_at_stats((uint32_t)index, &pid, &parent_pid, &name, &stats) != 0) {
        m3ApiReturn(WASMOS_NOENT); /* no process at that index */
    }
    wasm_proc_stats_t out_stats = {.state = stats.state,
                                   .block_reason = stats.block_reason,
                                   .thread_count = stats.thread_count,
                                   .live_thread_count = stats.live_thread_count,
                                   .current_tid = stats.current_tid,
                                   .context_id = stats.context_id,
                                   .cpu_ticks = stats.cpu_ticks,
                                   .linmem_bytes = stats.linmem_bytes,
                                   .thread_kstack_total_bytes = stats.thread_kstack_total_bytes,
                                   .runtime_bytes = stats.runtime_bytes,
                                   .mem_total_bytes = stats.mem_total_bytes,
                                   .last_cpu = stats.last_cpu};
    for (uint32_t i = 0; i < sizeof(out_stats.runtime_tag); ++i) {
        out_stats.runtime_tag[i] = stats.runtime_tag[i];
    }
    if (mm_copy_to_user(proc->context_id, parent_user, &parent_pid, sizeof(parent_pid)) != 0 ||
        mm_copy_to_user(proc->context_id, stats_user, &out_stats, sizeof(out_stats)) != 0) {
        m3ApiReturn(WASMOS_ERR_KERNEL_COPY_FAILED);
    }

    uint32_t out_cap = (uint32_t)buf_len;
    uint32_t copied = 0;
    char bounce[256];
    if (name) {
        while (name[copied] && copied + 1U < out_cap) {
            copied++;
        }
    }
    uint32_t out_len = copied + 1U;
    for (uint32_t i = 0; i < copied; ++i) {
        bounce[i % sizeof(bounce)] = name[i];
        if ((i % sizeof(bounce)) == (sizeof(bounce) - 1U)) {
            uint32_t chunk_base = i + 1U - (uint32_t)sizeof(bounce);
            if (mm_copy_to_user(proc->context_id,
                                buf_user + (uint64_t)chunk_base,
                                bounce,
                                (uint64_t)sizeof(bounce)) != 0) {
                m3ApiReturn(WASMOS_ERR_KERNEL_COPY_FAILED);
            }
        }
    }
    uint32_t tail = copied % (uint32_t)sizeof(bounce);
    if (tail > 0) {
        if (mm_copy_to_user(
                proc->context_id, buf_user + (uint64_t)(copied - tail), bounce, (uint64_t)tail) !=
            0) {
            m3ApiReturn(WASMOS_ERR_KERNEL_COPY_FAILED);
        }
    }
    bounce[0] = '\0';
    if (mm_copy_to_user(proc->context_id, buf_user + (uint64_t)(out_len - 1U), bounce, 1) != 0) {
        m3ApiReturn(WASMOS_ERR_KERNEL_COPY_FAILED);
    }
    m3ApiReturn((int32_t)pid);
}

/* env.strlen, linked only under wasm3 (the IDL lists it outside the ring-3/AOT id space):
 * length of the NUL-terminated string at `ptr`, scanning at most to the end of linear memory
 * and reading byte by byte through the caller's user mapping.  Every failure -- unresolvable
 * caller, unreadable or out-of-range pointer, a copy that fails mid-scan -- returns 0, which
 * is indistinguishable from an empty string. */
m3ApiRawFunction(wasmos_strlen) {
    m3ApiReturnType(int32_t) m3ApiGetArgMem(const char*, ptr)

        process_t* proc = process_get(process_current_pid());
    if (!proc || proc->context_id == 0) {
        m3ApiReturn(0);
    }
    uint64_t ptr_user = 0;
    if (wasm_user_va_from_host_ptr(proc->context_id,
                                   (const uint8_t*)_mem,
                                   (uint64_t)m3_GetMemorySize(runtime),
                                   ptr,
                                   1,
                                   &ptr_user) != 0 ||
        mm_user_range_permitted(proc->context_id, ptr_user, 1, MEM_REGION_FLAG_READ) != 0) {
        m3ApiReturn(0);
    }

    const uint8_t* start = (const uint8_t*)ptr;
    const uint8_t* end = (const uint8_t*)_mem + m3_GetMemorySize(runtime);
    if ((const uint8_t*)ptr < (const uint8_t*)_mem || start >= end) {
        m3ApiReturn(0);
    }
    int32_t len = 0;
    uint64_t max_len = (uint64_t)(end - start);
    for (uint64_t i = 0; i < max_len; ++i) {
        char ch = 0;
        if (wasm_copy_from_user_bytes(proc->context_id, ptr_user + i, &ch, 1) != 0) {
            m3ApiReturn(0);
        }
        if (ch == '\0') {
            break;
        }
        len++;
    }
    m3ApiReturn(len);
}

/* Block the caller while the 32-bit word at wasm32 linear-memory offset `addr` still equals
 * `expected`, for at most `timeout_ms` milliseconds (0 waits indefinitely).  The offset is
 * translated to a physical address and used as the wait key, so two processes sharing those
 * pages wait on the same futex.  Returns 0 when woken or when the word already differed --
 * which the caller must read as "re-check the word yourself", not as "the word still equals
 * `expected`" -- IPC_ERR_INVALID when the caller's context or the address cannot be resolved,
 * IPC_ERR_FULL when the futex table is exhausted, and IPC_ERR_TIMEOUT when the window
 * elapses. */
m3ApiRawFunction(wasmos_futex_wait) {
    m3ApiReturnType(int32_t) m3ApiGetArg(int32_t, addr) m3ApiGetArg(int32_t, expected)
        m3ApiGetArg(int32_t, timeout_ms) uint32_t context_id = 0;
    if (current_process_context(&context_id) != 0) {
        /* Named, not a bare -1: futex_wait's own returns are packed codes, and
         * a guest cannot act on a value it cannot tell apart from a timeout. */
        m3ApiReturn(IPC_ERR_INVALID);
    }
    int result = futex_wait((uint32_t)addr, (uint32_t)expected, (uint32_t)timeout_ms, context_id);
    m3ApiReturn((int32_t)result);
}

/* Wake up to `count` contexts waiting on the word at wasm32 linear-memory offset `addr`.
 * Returns the number actually woken, which is 0 when none were waiting, when the address
 * resolves to no futex, or when the caller has no context -- a caller cannot tell those
 * apart. */
m3ApiRawFunction(wasmos_futex_wake) {
    m3ApiReturnType(int32_t) m3ApiGetArg(int32_t, addr) m3ApiGetArg(int32_t, count)
        uint32_t context_id = 0;
    if (current_process_context(&context_id) != 0) {
        m3ApiReturn(0);
    }
    int woken = futex_wake((uint32_t)addr, (uint32_t)count, context_id);
    m3ApiReturn((int32_t)woken);
}

/* env.abort, the AssemblyScript abort hook.  Its four arguments (message, file, line, column)
 * are guest pointers and values that are deliberately ignored -- nothing is reported.  The
 * caller is terminated with exit status -1 and does not return; the void return exists only to
 * satisfy the import signature. */
m3ApiRawFunction(wasmos_env_abort) {
    m3ApiReturnType(void)(void) raw_return;
    m3ApiGetArg(int32_t, msg) m3ApiGetArg(int32_t, file) m3ApiGetArg(int32_t, line)
        m3ApiGetArg(int32_t, column)(void) msg;
    (void)file;
    (void)line;
    (void)column;

    process_t* proc = process_get(process_current_pid());
    if (proc) {
        process_set_exit(proc, -1, PROC_EXIT_REASON_TRAPPED);
        process_yield(PROCESS_RUN_EXITED);
    }
    m3ApiSuccess();
}

static void wasm3_link_error(const char* name, const char* res) {
    klog_write("[wasm3] link failed ");
    klog_write(name);
    klog_write(": ");
    klog_write(res ? res : "unknown");
    klog_write("\n");
}

static int wasm3_link_raw(IM3Module module, const char* mod, const char* name, const char* sig,
                          M3RawCall fn) {
    M3Result res = m3_LinkRawFunction(module, mod, name, sig, fn);
    if (res && res != m3Err_functionLookupFailed) {
        wasm3_link_error(name, res);
        return -1;
    }
    return 0;
}

/* One "wasmos" host call as linked into a module: the generated link entry
 * (wasmos_link_wasm3.inc) with the guest ranges its body writes. */
typedef struct {
    const char* module;
    const char* name;
    const char* sig;
    M3RawCall fn;
    const wasmos_w3_out_range_t* outs;
    uint32_t nouts;
} wasm3_hostcall_t;

#define X(mod, name, sig, fn, outs, nouts) {mod, name, sig, fn, outs, nouts},
static const wasm3_hostcall_t g_wasm3_hostcalls[] = {WASMOS_WASM3_LINKS(X)};
#undef X

/* Every "wasmos" host call enters through here. A call whose body would write
 * guest memory overlapping one of the caller's read-only windows is answered
 * with WASMOS_ERR_KERNEL_BAD_POINTER before the body runs: the body writes
 * through the interpreter's user window, and a fault there could not be
 * recovered (wasm3_trap.h). The body itself runs marked as a host call, so a
 * fault in it is never mistaken for a guest store. */
static const void* wasm3_hostcall_trampoline(IM3Runtime runtime, IM3ImportContext _ctx,
                                             uint64_t* _sp, void* _mem) {
    const wasm3_hostcall_t* hc = (const wasm3_hostcall_t*)_ctx->userdata;
    if (hc->nouts != 0) {
        /* A value-returning raw call keeps its result in _sp[0], ahead of the
         * arguments. */
        const uint32_t first = hc->sig[0] == 'v' ? 0u : 1u;
        uint32_t pid = process_current_pid();
        for (uint32_t i = 0; i < hc->nouts; ++i) {
            const wasmos_w3_out_range_t* r = &hc->outs[i];
            uint32_t off = (uint32_t)_sp[first + r->ptr_arg];
            uint32_t len =
                r->len_arg == WASMOS_W3_FIXED_LEN ? r->bytes : (uint32_t)_sp[first + r->len_arg];
            if (!wasm3_guest_out_writable(pid, off, len)) {
                if (first) {
                    *(int32_t*)&_sp[0] = WASMOS_ERR_KERNEL_BAD_POINTER;
                }
                return m3Err_none;
            }
        }
    }
    wasm3_hostcall_enter();
    const void* res = hc->fn(runtime, _ctx, _sp, _mem);
    wasm3_hostcall_leave();
    return res;
}

/* Publish the boot handover to this translation unit (the boot-module, initfs, ACPI RSDP and
 * boot-config host calls read it).  The per-pid side tables start empty and grow on use.  Call once
 * during kernel bring-up, before any module is instantiated; boot_info is retained by pointer, not
 * copied, so it must outlive every guest. */
void wasm3_link_init(const boot_info_t* boot_info) {
    g_wasm_boot_info = boot_info;
}

/* Link the generated "wasmos" host-call table into `module`.  A module that does not import a
 * given host call is not an error (m3Err_functionLookupFailed is tolerated), so the same table
 * serves every guest.  Returns 0 when every import that was present linked, -1 on a null
 * module or any real link failure, each of which is logged by name. */
int wasm3_link_wasmos(IM3Module module) {
    if (!module) {
        return -1;
    }
    int rc = 0;
    /* Module "wasmos" links, generated from abi/hostcalls.yaml
     * (scripts/gen_abi_hostcalls.py).  Module "env" is linked separately by
     * wasm3_link_env below; wasm3 registers no wasi_snapshot_preview1 imports
     * (those entries are marked warp-only in the IDL). */
    for (uint32_t i = 0; i < sizeof(g_wasm3_hostcalls) / sizeof(g_wasm3_hostcalls[0]); ++i) {
        const wasm3_hostcall_t* hc = &g_wasm3_hostcalls[i];
        M3Result res = m3_LinkRawFunctionEx(
            module, hc->module, hc->name, hc->sig, wasm3_hostcall_trampoline, hc);
        if (res && res != m3Err_functionLookupFailed) {
            wasm3_link_error(hc->name, res);
            rc = -1;
        }
    }
    if (rc != 0) {
        klog_write("[kernel] wasm3 link errors\n");
        return -1;
    }
    return 0;
}

int wasm3_import_known(const uint8_t* module, uint32_t module_len, const uint8_t* name,
                       uint32_t name_len) {
#define X(mod, sym, sig, fn, outs, nouts)                                                          \
    if (str_eq_bytes(module, module_len, mod) && str_eq_bytes(name, name_len, sym)) {              \
        return 1;                                                                                  \
    }
    WASMOS_WASM3_LINKS(X)
#undef X
    /* The links wasm3_link_env makes. */
    return str_eq_bytes(module, module_len, "env") &&
           (str_eq_bytes(name, name_len, "strlen") || str_eq_bytes(name, name_len, "abort"));
}

/* Link the "env" module imports that are not part of the generated table: env.strlen (wasm3
 * only) and env.abort (the AssemblyScript abort hook).  Same tolerance for absent imports and
 * same return convention as wasm3_link_wasmos. */
int wasm3_link_env(IM3Module module) {
    if (!module) {
        return -1;
    }
    int rc = 0;
    rc |= wasm3_link_raw(module, "env", "strlen", "i(*)", wasmos_strlen);
    rc |= wasm3_link_raw(module, "env", "abort", "v(iiii)", wasmos_env_abort);
    if (rc != 0) {
        klog_write("[kernel] wasm3 env link errors\n");
        return -1;
    }
    return 0;
}
