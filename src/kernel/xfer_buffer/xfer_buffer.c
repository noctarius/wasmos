/* xfer_buffer.c - object/owner/borrow xfer-buffer implementation.
 *
 * A xfer buffer is a first-class object with one current owner. The owner can
 * lend the object to any number of borrowers simultaneously, each borrow is an
 * independent handle with its own rights and reborrow tree, and DMA attaches to
 * a single owned object or a single borrow handle. A one-active-borrow-per-(kind,
 * context) slot model cannot represent this: a borrower may hold multiple grants
 * to distinct owners at once.
 */
#include "xfer_buffer.h"

#include "framebuffer.h"
#include "list.h"
#include "physmem.h"
#include "sync/spinlock.h"
#include "wasmos_driver_abi.h"

#include <string.h>

#ifdef WASMOS_XFER_BUFFER_TEST_SEAMS
/* Supplied by the host test. The seam runs between the resolve of a copy and
 * the copy itself; the pointer function backs the fake physical map with host
 * memory for the `len` bytes at `phys`. */
void xfer_buffer_test_copy_seam(void);
void* xfer_buffer_test_phys_ptr(uint64_t phys, uint32_t len);
#else
#include "physmap.h"
#endif

/* Standard TRANSFER buffer size reported by xfer_buffer_size()/the
 * wasmos_xfer_buffer_size() hostcall. Callers use it as the chunk size for FS
 * transfers, so it is kept stable. Individual buffers are right-sized to the
 * requested minimum_size (page-rounded) at acquire time; this is just the
 * conventional/default size. Kept equal to the process manager's
 * PM_XFER_BUFFER_SIZE (process_manager_internal.h). */
#define XFER_TRANSFER_CAPACITY (2u * 1024u * 1024u)
/* Hard upper bound a single TRANSFER buffer may request. Sized to admit a
 * full-resolution compositor backbuffer (e.g. 1280x800x4 = 4 MiB) with headroom. */
#define XFER_TRANSFER_MAX_SIZE (16u * 1024u * 1024u)
#define XFER_PAGE_SIZE 4096u

typedef struct {
    uint8_t active;
    uint32_t kind;
    uint32_t buffer_id;
    uint32_t size_bytes;
    uint32_t owner_context_id;
    /* Bumped by every ownership transfer, so an owner window mapped before a
     * transfer away and back does not pass as the current owner's. */
    uint32_t owner_epoch;
    uint64_t phys_base;
    uint8_t dma_active;
    uint32_t dma_offset;
    uint32_t dma_length;
    uint32_t dma_direction_flags;
} object_slot_t;

/* A borrow edge and the DMA mapping its borrower may attach to it.
 *
 * The mapping outlives the borrow's authority (docs/architecture/12-dma-transfers.md,
 * "DMA window ≠ buffer lifecycle"): a release or a context teardown that revokes
 * the borrow clears `active` but leaves a mapped slot's `dma_active` set, and
 * the slot keeps the frame reference the mapping took (`dma_pin_base`,
 * `dma_pin_pages`) until the mapper unmaps it or its context is dropped with its
 * device quiesced (xfer_buffer_dma_release_context). Such a slot is found only
 * by borrow_find_mapping, never by the lookups that grant access, and is not
 * reused while `dma_active` is set.
 *
 * `dma_stranded` marks a mapping whose mapper died with no quiesced device: no
 * context can unmap it, and its frames stay allocated. `dma_orphaned` marks a
 * mapping whose pages are counted in g_dma_orphaned_pages. */
typedef struct {
    uint8_t active;
    uint32_t borrow_id;
    uint32_t parent_borrow_id;
    uint32_t buffer_id;
    uint32_t kind;
    uint32_t lender_context_id;
    uint32_t borrower_context_id;
    uint32_t flags;
    uint8_t dma_active;
    uint8_t dma_stranded;
    uint8_t dma_orphaned;
    uint32_t dma_offset;
    uint32_t dma_length;
    uint32_t dma_direction_flags;
    uint32_t dma_generation; /* this mapping's xfer_buffer_dma_mapping_t.generation */
    uint64_t dma_pin_base;   /* first frame the mapping holds a reference on */
    uint32_t dma_pin_pages;  /* frames referenced; 0 for a FRAMEBUFFER object */
} borrow_slot_t;

static list_t g_objects;
static list_t g_borrows;
static uint8_t g_initialized;
static uint32_t g_next_buffer_id = 1u;
static uint32_t g_next_borrow_id = 1u;
/* Frame references, in pages summed over mappings, that borrow-side DMA
 * mappings hold after their object's owner released it or exited, or after
 * their mapper died with no quiesced device (stranded). A page enters when its
 * mapping becomes either; it leaves at the unmap that drops the reference, and
 * a stranded mapping's pages never leave. Guarded by g_xfer_lock. */
static uint64_t g_dma_orphaned_pages;
/* Next borrow mapping's generation; never 0, which names an owner mapping. */
static uint32_t g_next_dma_generation = 1u;

/* SMP guard for the whole object/borrow registry (g_objects, g_borrows, the id
 * counters, and the init-once flag). The kernel runs multi-core and every
 * spawn/reap touches the registry (each process owns a spawn-info buffer), so
 * acquire/release/borrow/drop_context run concurrently across CPUs. Every
 * public xfer_buffer_* entry takes this lock via its wrapper; the internal
 * *_locked cores and helpers assume it is already held. Zero-initialized state
 * (== unlocked) is a valid starting value, so no explicit init is required. */
static ksync_spinlock_t g_xfer_lock;

/* Detaches CPU mappings that lost their authority (xfer_buffer_set_revoke_hook).
 * Read without the lock: it is set once during bring-up, before any mapping. */
static xfer_buffer_revoke_hook_t g_revoke_hook;

static void notify_revoked(uint32_t buffer_id) {
    xfer_buffer_revoke_hook_t hook = __atomic_load_n(&g_revoke_hook, __ATOMIC_ACQUIRE);
    if (hook) {
        hook(buffer_id);
    }
}

static int registry_init_once(void) {
    if (g_initialized) {
        return 0;
    }
    if (list_init(&g_objects, (uint32_t)sizeof(object_slot_t), LIST_IMPL_LINKED, 0u) != 0) {
        return -1;
    }
    if (list_init(&g_borrows, (uint32_t)sizeof(borrow_slot_t), LIST_IMPL_LINKED, 0u) != 0) {
        return -1;
    }
    g_initialized = 1u;
    return 0;
}

static int valid_flags(uint32_t flags) {
    const uint32_t allowed = BUFFER_BORROW_READ | BUFFER_BORROW_WRITE;

    return flags != 0u && (flags & allowed) == flags;
}

static object_slot_t* object_alloc(void) {
    list_iter_t it;
    object_slot_t* slot = 0;

    /* Reuse a freed slot before growing the list to keep the store bounded. */
    slot = (object_slot_t*)list_first(&g_objects, &it);
    while (slot) {
        if (!slot->active) {
            return slot;
        }
        slot = (object_slot_t*)list_next(&it);
    }
    return (object_slot_t*)list_alloc(&g_objects);
}

static borrow_slot_t* borrow_alloc(void) {
    list_iter_t it;
    borrow_slot_t* slot = 0;

    /* A revoked slot whose DMA mapping is still live is not free. */
    slot = (borrow_slot_t*)list_first(&g_borrows, &it);
    while (slot) {
        if (!slot->active && !slot->dma_active) {
            return slot;
        }
        slot = (borrow_slot_t*)list_next(&it);
    }
    return (borrow_slot_t*)list_alloc(&g_borrows);
}

static object_slot_t* object_find(const xfer_buffer_t* buffer) {
    list_iter_t it;
    object_slot_t* slot = 0;

    if (!buffer || buffer->buffer_id == 0u || registry_init_once() != 0) {
        return 0;
    }
    slot = (object_slot_t*)list_first(&g_objects, &it);
    while (slot) {
        if (slot->active && slot->buffer_id == buffer->buffer_id && slot->kind == buffer->kind) {
            return slot;
        }
        slot = (object_slot_t*)list_next(&it);
    }
    return 0;
}

static object_slot_t* object_find_by_id(uint32_t buffer_id) {
    list_iter_t it;
    object_slot_t* slot = 0;

    if (buffer_id == 0u || registry_init_once() != 0) {
        return 0;
    }
    slot = (object_slot_t*)list_first(&g_objects, &it);
    while (slot) {
        if (slot->active && slot->buffer_id == buffer_id) {
            return slot;
        }
        slot = (object_slot_t*)list_next(&it);
    }
    return 0;
}

static borrow_slot_t* borrow_find(uint32_t borrow_id) {
    list_iter_t it;
    borrow_slot_t* slot = 0;

    if (borrow_id == 0u || registry_init_once() != 0) {
        return 0;
    }
    slot = (borrow_slot_t*)list_first(&g_borrows, &it);
    while (slot) {
        if (slot->active && slot->borrow_id == borrow_id) {
            return slot;
        }
        slot = (borrow_slot_t*)list_next(&it);
    }
    return 0;
}

/* The slot carrying borrow_id's DMA mapping: the borrow while it is active, or
 * after it was revoked while its mapping is still live. Borrow ids are never
 * reissued, so at most one slot matches. */
static borrow_slot_t* borrow_find_mapping(uint32_t borrow_id) {
    list_iter_t it;
    borrow_slot_t* slot = 0;

    if (borrow_id == 0u || registry_init_once() != 0) {
        return 0;
    }
    slot = (borrow_slot_t*)list_first(&g_borrows, &it);
    while (slot) {
        if ((slot->active || slot->dma_active) && slot->borrow_id == borrow_id) {
            return slot;
        }
        slot = (borrow_slot_t*)list_next(&it);
    }
    return 0;
}

/* Active borrow held by borrower_context_id on a specific object, if any. A
 * borrower holds at most one active borrow per object. */
static borrow_slot_t* borrow_find_for(uint32_t buffer_id, uint32_t borrower_context_id) {
    list_iter_t it;
    borrow_slot_t* slot = 0;

    if (registry_init_once() != 0) {
        return 0;
    }
    slot = (borrow_slot_t*)list_first(&g_borrows, &it);
    while (slot) {
        if (slot->active && slot->buffer_id == buffer_id &&
            slot->borrower_context_id == borrower_context_id) {
            return slot;
        }
        slot = (borrow_slot_t*)list_next(&it);
    }
    return 0;
}

static int object_has_active_borrow(uint32_t buffer_id) {
    list_iter_t it;
    borrow_slot_t* slot = 0;

    if (registry_init_once() != 0) {
        return 0;
    }
    slot = (borrow_slot_t*)list_first(&g_borrows, &it);
    while (slot) {
        if (slot->active && slot->buffer_id == buffer_id) {
            return 1;
        }
        slot = (borrow_slot_t*)list_next(&it);
    }
    return 0;
}

/* Takes the frame reference a borrow-side mapping of [offset, offset+length)
 * holds: one on every page of the object the range touches, all or none. A
 * frame that cannot take one more (pfa_try_pin_page: its count saturated, #939,
 * or the frame quarantined) refuses the whole mapping with FRAME_REFS, after
 * the references already taken are dropped again, so the slot never records a
 * reference it does not hold. A FRAMEBUFFER object's firmware frames are not
 * the allocator's and get none. */
static int borrow_dma_pin(borrow_slot_t* slot, const object_slot_t* object, uint32_t offset,
                          uint32_t length) {
    slot->dma_pin_base = 0u;
    slot->dma_pin_pages = 0u;
    if (object->kind != BUFFER_KIND_TRANSFER) {
        return WASMOS_ERR_NONE;
    }
    uint32_t first = offset / XFER_PAGE_SIZE;
    uint32_t last = (offset + length - 1u) / XFER_PAGE_SIZE;
    uint64_t base = object->phys_base + (uint64_t)first * XFER_PAGE_SIZE;
    uint32_t pages = last - first + 1u;
    for (uint32_t i = 0; i < pages; i++) {
        if (!pfa_try_pin_page(base + (uint64_t)i * XFER_PAGE_SIZE)) {
            if (i != 0u) {
                pfa_free_pages(base, i);
            }
            return WASMOS_ERR_XFER_BUFFER_FRAME_REFS;
        }
    }
    slot->dma_pin_base = base;
    slot->dma_pin_pages = pages;
    return WASMOS_ERR_NONE;
}

/* Counts a live mapping's pages in g_dma_orphaned_pages, once. */
static void borrow_dma_orphan(borrow_slot_t* slot) {
    if (!slot->dma_orphaned) {
        g_dma_orphaned_pages += slot->dma_pin_pages;
        slot->dma_orphaned = 1u;
    }
}

/* Ends a borrow-side mapping and drops its frame reference. Frames whose owner
 * already released the object are freed here. */
static void borrow_dma_release(borrow_slot_t* slot) {
    if (slot->dma_pin_pages != 0u) {
        pfa_free_pages(slot->dma_pin_base, slot->dma_pin_pages);
    }
    if (slot->dma_orphaned) {
        g_dma_orphaned_pages -= slot->dma_pin_pages;
    }
    slot->dma_active = 0u;
    slot->dma_stranded = 0u;
    slot->dma_orphaned = 0u;
    slot->dma_pin_base = 0u;
    slot->dma_pin_pages = 0u;
}

/* 1 when the borrow or any active reborrow downstream of it has a live DMA
 * mapping, else 0. */
static int borrow_tree_dma_mapped(uint32_t borrow_id) {
    list_iter_t it;
    borrow_slot_t* slot = 0;

    slot = (borrow_slot_t*)list_first(&g_borrows, &it);
    while (slot) {
        if (slot->active && slot->borrow_id == borrow_id && slot->dma_active) {
            return 1;
        }
        slot = (borrow_slot_t*)list_next(&it);
    }
    slot = (borrow_slot_t*)list_first(&g_borrows, &it);
    while (slot) {
        if (slot->active && slot->parent_borrow_id == borrow_id &&
            borrow_tree_dma_mapped(slot->borrow_id)) {
            return 1;
        }
        slot = (borrow_slot_t*)list_next(&it);
    }
    return 0;
}

/* Detaches an object's borrows from it as its owner lets go (release or exit):
 * deactivates every active borrow of it (top-level borrows and all their
 * reborrows share the object's buffer_id) -- the "transient unborrow" of a
 * release -- and counts every live borrow-side mapping of it, active or
 * already revoked, as orphaned. Each mapping keeps its frame reference until
 * its mapper unmaps it. */
static void object_revoke_all_borrows(uint32_t buffer_id) {
    list_iter_t it;
    borrow_slot_t* slot = 0;

    if (registry_init_once() != 0) {
        return;
    }
    slot = (borrow_slot_t*)list_first(&g_borrows, &it);
    while (slot) {
        if ((slot->active || slot->dma_active) && slot->buffer_id == buffer_id) {
            slot->active = 0u;
            if (slot->dma_active) {
                borrow_dma_orphan(slot);
            }
        }
        slot = (borrow_slot_t*)list_next(&it);
    }
}

/* Deactivate a borrow and cascade-revoke every downstream reborrow rooted in
 * it. A revoked borrow's live DMA mapping stays, with its frame reference,
 * until its mapper unmaps it. */
static void borrow_revoke_tree(uint32_t borrow_id) {
    list_iter_t it;
    borrow_slot_t* slot = 0;

    if (registry_init_once() != 0) {
        return;
    }
    slot = (borrow_slot_t*)list_first(&g_borrows, &it);
    while (slot) {
        if (slot->active && slot->parent_borrow_id == borrow_id) {
            borrow_revoke_tree(slot->borrow_id);
        }
        slot = (borrow_slot_t*)list_next(&it);
    }
    slot = (borrow_slot_t*)list_first(&g_borrows, &it);
    while (slot) {
        if (slot->active && slot->borrow_id == borrow_id) {
            slot->active = 0u;
            return;
        }
        slot = (borrow_slot_t*)list_next(&it);
    }
}

static uint32_t transfer_capacity(void) {
    return XFER_TRANSFER_CAPACITY;
}

static uint32_t framebuffer_capacity(void) {
    framebuffer_info_t fb_info = {0};

    if (framebuffer_get_info(&fb_info) != 0) {
        return 0u;
    }
    if (fb_info.framebuffer_size > 0xFFFFFFFFu) {
        return 0xFFFFFFFFu;
    }
    return (uint32_t)fb_info.framebuffer_size;
}

/* Lock-free, unlike every other public entry point here, because it reads no
 * registry state: TRANSFER answers the fixed conventional chunk size and
 * FRAMEBUFFER queries the recorded aperture.  0 for an unrecognised kind and for
 * a framebuffer that is not present, so 0 is not distinguishable from an error.
 * An aperture above 4 GiB saturates at 0xFFFFFFFF rather than truncating. */
uint32_t xfer_buffer_size(uint32_t kind) {
    if (kind == BUFFER_KIND_TRANSFER) {
        return transfer_capacity();
    }
    if (kind == BUFFER_KIND_FRAMEBUFFER) {
        return framebuffer_capacity();
    }
    return 0u;
}

static uint64_t xfer_buffer_object_phys_locked(const xfer_buffer_t* buffer) {
    object_slot_t* slot = object_find(buffer);

    return slot ? slot->phys_base : 0u;
}

static int xfer_buffer_describe_locked(uint32_t buffer_id, uint32_t kind, uint32_t context_id,
                                       xfer_buffer_t* out) {
    xfer_buffer_t key;
    object_slot_t* slot = 0;

    if (!out) {
        return WASMOS_ERR_XFER_BUFFER_NULL_ARG;
    }
    if (context_id == 0u) {
        return WASMOS_ERR_XFER_BUFFER_INVALID_CONTEXT;
    }
    if (buffer_id == 0u) {
        /* Ids are issued from 1; 0 never names a live object. */
        return WASMOS_ERR_XFER_BUFFER_NOT_FOUND;
    }
    key.kind = kind;
    key.buffer_id = buffer_id;
    key.size_bytes = 0u;
    slot = object_find(&key);
    if (!slot) {
        return WASMOS_ERR_XFER_BUFFER_NOT_FOUND;
    }
    if (slot->owner_context_id != context_id && !borrow_find_for(slot->buffer_id, context_id)) {
        return WASMOS_ERR_XFER_BUFFER_NO_ACCESS;
    }
    out->kind = slot->kind;
    out->buffer_id = slot->buffer_id;
    out->size_bytes = slot->size_bytes;
    return WASMOS_ERR_NONE;
}

static int xfer_buffer_get_borrowed_locked(uint32_t borrow_id, uint32_t context_id,
                                           xfer_buffer_borrow_t* out_borrow,
                                           xfer_buffer_dma_mapping_t* out_mapping) {
    borrow_slot_t* slot = 0;
    object_slot_t* object = 0;

    if (!out_borrow) {
        return WASMOS_ERR_XFER_BUFFER_NULL_ARG;
    }
    if (context_id == 0u) {
        return WASMOS_ERR_XFER_BUFFER_INVALID_CONTEXT;
    }
    if (borrow_id == 0u) {
        return WASMOS_ERR_XFER_BUFFER_INACTIVE_BORROW;
    }
    slot = borrow_find(borrow_id);
    if (!slot) {
        return WASMOS_ERR_XFER_BUFFER_INACTIVE_BORROW;
    }
    if (slot->borrower_context_id != context_id) {
        return WASMOS_ERR_XFER_BUFFER_NO_ACCESS;
    }
    object = object_find_by_id(slot->buffer_id);
    if (!object) {
        return WASMOS_ERR_XFER_BUFFER_NOT_FOUND;
    }

    out_borrow->buffer.kind = slot->kind;
    out_borrow->buffer.buffer_id = slot->buffer_id;
    out_borrow->buffer.size_bytes = object->size_bytes;
    out_borrow->lender_context_id = slot->lender_context_id;
    out_borrow->borrower_context_id = slot->borrower_context_id;
    out_borrow->flags = slot->flags;
    out_borrow->borrow_id = slot->borrow_id;

    if (out_mapping) {
        if (slot->dma_active) {
            out_mapping->buffer.kind = object->kind;
            out_mapping->buffer.buffer_id = object->buffer_id;
            out_mapping->buffer.size_bytes = object->size_bytes;
            out_mapping->owner_context_id = 0u;
            out_mapping->borrow_id = slot->borrow_id;
            out_mapping->offset = slot->dma_offset;
            out_mapping->length = slot->dma_length;
            out_mapping->direction_flags = slot->dma_direction_flags;
            out_mapping->device_addr = object->phys_base + (uint64_t)slot->dma_offset;
            out_mapping->generation = slot->dma_generation;
            out_mapping->attached_via_borrow = 1u;
            out_mapping->active = 1u;
        } else {
            out_mapping->buffer.kind = 0u;
            out_mapping->buffer.buffer_id = 0u;
            out_mapping->buffer.size_bytes = 0u;
            out_mapping->owner_context_id = 0u;
            out_mapping->borrow_id = 0u;
            out_mapping->offset = 0u;
            out_mapping->length = 0u;
            out_mapping->direction_flags = 0u;
            out_mapping->device_addr = 0u;
            out_mapping->generation = 0u;
            out_mapping->attached_via_borrow = 0u;
            out_mapping->active = 0u;
        }
    }
    return WASMOS_ERR_NONE;
}

/* Physical backing for a new object, or 0 if none is available.  A TRANSFER
 * object OWNS freshly allocated frames, which object_free_backing returns; they
 * are zeroed here, once per object, so a fresh TRANSFER buffer reads as zeros
 * and no borrow, map or copy path clears anything.  A FRAMEBUFFER object merely
 * points at the firmware framebuffer, which the object never owns and must
 * never free or clear. */
static uint64_t object_alloc_backing(uint32_t kind, uint32_t size_bytes) {
    if (kind == BUFFER_KIND_TRANSFER) {
        uint64_t pages = ((uint64_t)size_bytes + XFER_PAGE_SIZE - 1u) / XFER_PAGE_SIZE;
        return pfa_alloc_pages_zeroed(pages);
    }
    if (kind == BUFFER_KIND_FRAMEBUFFER) {
        framebuffer_info_t fb_info = {0};
        if (framebuffer_get_info(&fb_info) != 0) {
            return 0u;
        }
        return fb_info.framebuffer_base;
    }
    return 0u;
}

/* Returns backing object_alloc_backing handed out for an object of `kind` and
 * `size_bytes`: a TRANSFER object's frames go back to the allocator, a
 * FRAMEBUFFER object's firmware framebuffer is left alone. */
static void backing_free(uint32_t kind, uint64_t phys_base, uint32_t size_bytes) {
    if (kind == BUFFER_KIND_TRANSFER && phys_base != 0u) {
        uint64_t pages = ((uint64_t)size_bytes + XFER_PAGE_SIZE - 1u) / XFER_PAGE_SIZE;
        pfa_free_pages(phys_base, pages);
    }
}

static void object_free_backing(const object_slot_t* slot) {
    backing_free(slot->kind, slot->phys_base, slot->size_bytes);
}

/* Range [offset, offset+length) fully inside [0, size). */
static int range_within(uint32_t size, uint32_t offset, uint32_t length) {
    if (length == 0u || offset > size) {
        return 0;
    }
    return length <= size - offset;
}

static int dma_direction_allowed(uint32_t flags, uint32_t direction_flags) {
    if (direction_flags == 0u) {
        return 0;
    }
    if ((direction_flags & WASMOS_DMA_DIR_TO_DEVICE) != 0u && (flags & BUFFER_BORROW_READ) == 0u) {
        return 0;
    }
    if ((direction_flags & WASMOS_DMA_DIR_FROM_DEVICE) != 0u &&
        (flags & BUFFER_BORROW_WRITE) == 0u) {
        return 0;
    }
    return 1;
}

static int xfer_buffer_acquire_locked(uint32_t kind, uint32_t owner_context_id,
                                      uint32_t minimum_size, xfer_buffer_owner_t* out_owner) {
    uint32_t size = 0u;
    uint64_t phys_base = 0u;
    object_slot_t* slot = 0;

    if (!out_owner) {
        return WASMOS_ERR_XFER_BUFFER_NULL_ARG;
    }
    if (kind != BUFFER_KIND_TRANSFER && kind != BUFFER_KIND_FRAMEBUFFER) {
        return WASMOS_ERR_XFER_BUFFER_INVALID_KIND;
    }
    if (owner_context_id == 0u) {
        return WASMOS_ERR_XFER_BUFFER_INVALID_CONTEXT;
    }
    if (minimum_size == 0u) {
        return WASMOS_ERR_XFER_BUFFER_INVALID_SIZE;
    }
    if (registry_init_once() != 0) {
        return WASMOS_ERR_XFER_BUFFER_INTERNAL;
    }
    if (kind == BUFFER_KIND_FRAMEBUFFER) {
        /* The FRAMEBUFFER object always spans the whole hardware framebuffer. */
        size = framebuffer_capacity();
        if (size == 0u) {
            return WASMOS_ERR_XFER_BUFFER_NO_BACKING;
        }
        if (minimum_size > size) {
            return WASMOS_ERR_XFER_BUFFER_CAPACITY_EXCEEDED;
        }
    } else {
        /* TRANSFER buffers are right-sized to the request, rounded up to a whole
         * number of pages (backing is always mapped page-by-page), bounded by
         * XFER_TRANSFER_MAX_SIZE. */
        if (minimum_size > XFER_TRANSFER_MAX_SIZE) {
            return WASMOS_ERR_XFER_BUFFER_CAPACITY_EXCEEDED;
        }
        size = (minimum_size + (XFER_PAGE_SIZE - 1u)) & ~(XFER_PAGE_SIZE - 1u);
    }
    phys_base = object_alloc_backing(kind, size);
    /* Object backing is mapped as whole pages by callers, so the base must be
     * page-aligned. DMA device addresses (base + offset) may be sub-page. */
    if (phys_base == 0u || (phys_base & (XFER_PAGE_SIZE - 1u)) != 0u) {
        return WASMOS_ERR_XFER_BUFFER_NO_BACKING;
    }
    slot = object_alloc();
    if (!slot) {
        /* No slot records the object, so nothing else would ever return its
         * backing. */
        backing_free(kind, phys_base, size);
        return WASMOS_ERR_XFER_BUFFER_INTERNAL;
    }
    slot->active = 1u;
    slot->kind = kind;
    slot->buffer_id = g_next_buffer_id++;
    slot->size_bytes = size;
    slot->owner_context_id = owner_context_id;
    slot->owner_epoch = 0u;
    slot->phys_base = phys_base;
    slot->dma_active = 0u;
    slot->dma_offset = 0u;
    slot->dma_length = 0u;
    slot->dma_direction_flags = 0u;

    out_owner->buffer.kind = kind;
    out_owner->buffer.buffer_id = slot->buffer_id;
    out_owner->buffer.size_bytes = size;
    out_owner->owner_context_id = owner_context_id;
    return WASMOS_ERR_NONE;
}

static int xfer_buffer_get_owned_locked(const xfer_buffer_t* buffer, uint32_t context_id,
                                        xfer_buffer_owner_t* out_owner) {
    object_slot_t* slot = 0;

    if (!buffer || !out_owner) {
        return WASMOS_ERR_XFER_BUFFER_NULL_ARG;
    }
    if (context_id == 0u) {
        return WASMOS_ERR_XFER_BUFFER_INVALID_CONTEXT;
    }
    slot = object_find(buffer);
    if (!slot) {
        return WASMOS_ERR_XFER_BUFFER_NOT_FOUND;
    }
    if (slot->owner_context_id != context_id) {
        return WASMOS_ERR_XFER_BUFFER_NOT_OWNER;
    }
    out_owner->buffer.kind = slot->kind;
    out_owner->buffer.buffer_id = slot->buffer_id;
    out_owner->buffer.size_bytes = slot->size_bytes;
    out_owner->owner_context_id = context_id;
    return WASMOS_ERR_NONE;
}

static int xfer_buffer_release_owned_locked(const xfer_buffer_owner_t* owner) {
    object_slot_t* slot = 0;

    if (!owner) {
        return WASMOS_ERR_XFER_BUFFER_NULL_ARG;
    }
    slot = object_find(&owner->buffer);
    if (!slot) {
        return WASMOS_ERR_XFER_BUFFER_NOT_FOUND;
    }
    if (slot->owner_context_id != owner->owner_context_id) {
        return WASMOS_ERR_XFER_BUFFER_NOT_OWNER;
    }
    if (slot->dma_active) {
        /* Owner-side DMA is the owner's own window: it unmaps it first. */
        return WASMOS_ERR_XFER_BUFFER_DMA_MAPPED;
    }
    /* Transient unborrow: destroying the object cascade-revokes every borrow of
     * it. The owner holds the lifecycle (owner-push), so release alone tears the
     * whole borrow tree down; borrowers need not have unborrowed first, and a
     * borrower's live DMA mapping does not hold the release back. The owner's
     * frame reference goes here; each live borrow-side mapping keeps its own
     * until its mapper unmaps, so a device never writes into freed frames
     * (docs/architecture/12-dma-transfers.md, "DMA window ≠ buffer lifecycle"). */
    object_revoke_all_borrows(slot->buffer_id);
    object_free_backing(slot);
    slot->active = 0u;
    return WASMOS_ERR_NONE;
}

static int xfer_buffer_transfer_ownership_locked(const xfer_buffer_owner_t* current_owner,
                                                 uint32_t new_owner_context_id) {
    object_slot_t* slot = 0;

    if (!current_owner) {
        return WASMOS_ERR_XFER_BUFFER_NULL_ARG;
    }
    slot = object_find(&current_owner->buffer);
    if (!slot) {
        return WASMOS_ERR_XFER_BUFFER_NOT_FOUND;
    }
    if (slot->owner_context_id != current_owner->owner_context_id) {
        return WASMOS_ERR_XFER_BUFFER_NOT_OWNER;
    }
    if (new_owner_context_id == 0u) {
        return WASMOS_ERR_XFER_BUFFER_INVALID_CONTEXT;
    }
    if (new_owner_context_id == current_owner->owner_context_id) {
        return WASMOS_ERR_XFER_BUFFER_SAME_OWNER;
    }
    if (slot->kind != BUFFER_KIND_TRANSFER) {
        return WASMOS_ERR_XFER_BUFFER_KIND_NOT_TRANSFERABLE;
    }
    if (object_has_active_borrow(slot->buffer_id)) {
        return WASMOS_ERR_XFER_BUFFER_ACTIVE_BORROWS;
    }
    slot->owner_context_id = new_owner_context_id;
    slot->owner_epoch++;
    return WASMOS_ERR_NONE;
}

static int attach_borrow(object_slot_t* object, uint32_t parent_borrow_id,
                         uint32_t lender_context_id, uint32_t borrower_context_id, uint32_t flags,
                         xfer_buffer_borrow_t* out_borrow) {
    borrow_slot_t* slot = borrow_alloc();

    if (!slot) {
        return WASMOS_ERR_XFER_BUFFER_INTERNAL;
    }
    slot->active = 1u;
    slot->borrow_id = g_next_borrow_id++;
    slot->parent_borrow_id = parent_borrow_id;
    slot->buffer_id = object->buffer_id;
    slot->kind = object->kind;
    slot->lender_context_id = lender_context_id;
    slot->borrower_context_id = borrower_context_id;
    slot->flags = flags;
    slot->dma_active = 0u;
    slot->dma_stranded = 0u;
    slot->dma_orphaned = 0u;
    slot->dma_offset = 0u;
    slot->dma_length = 0u;
    slot->dma_direction_flags = 0u;
    slot->dma_pin_base = 0u;
    slot->dma_pin_pages = 0u;

    out_borrow->buffer.kind = object->kind;
    out_borrow->buffer.buffer_id = object->buffer_id;
    out_borrow->buffer.size_bytes = object->size_bytes;
    out_borrow->lender_context_id = lender_context_id;
    out_borrow->borrower_context_id = borrower_context_id;
    out_borrow->flags = flags;
    out_borrow->borrow_id = slot->borrow_id;
    return WASMOS_ERR_NONE;
}

static int xfer_buffer_borrow_locked(const xfer_buffer_owner_t* owner, uint32_t borrower_context_id,
                                     uint32_t flags, xfer_buffer_borrow_t* out_borrow) {
    object_slot_t* slot = 0;

    if (!owner || !out_borrow) {
        return WASMOS_ERR_XFER_BUFFER_NULL_ARG;
    }
    if (borrower_context_id == 0u) {
        return WASMOS_ERR_XFER_BUFFER_INVALID_CONTEXT;
    }
    if (!valid_flags(flags)) {
        return WASMOS_ERR_XFER_BUFFER_INVALID_FLAGS;
    }
    slot = object_find(&owner->buffer);
    if (!slot) {
        return WASMOS_ERR_XFER_BUFFER_NOT_FOUND;
    }
    if (slot->owner_context_id != owner->owner_context_id) {
        return WASMOS_ERR_XFER_BUFFER_NOT_OWNER;
    }
    if (slot->kind == BUFFER_KIND_FRAMEBUFFER) {
        /* Framebuffer is local-only: only the owner may borrow it, and only one
         * borrow may be active at a time. */
        if (borrower_context_id != slot->owner_context_id) {
            return WASMOS_ERR_XFER_BUFFER_KIND_NOT_BORROWABLE;
        }
    } else {
        /* A transfer object may not be borrowed by its own owner. */
        if (borrower_context_id == slot->owner_context_id) {
            return WASMOS_ERR_XFER_BUFFER_SELF_BORROW;
        }
    }
    /* A borrower holds at most one active borrow per object. */
    if (borrow_find_for(slot->buffer_id, borrower_context_id)) {
        return WASMOS_ERR_XFER_BUFFER_ALREADY_BORROWED;
    }
    return attach_borrow(slot, 0u, slot->owner_context_id, borrower_context_id, flags, out_borrow);
}

static int xfer_buffer_reborrow_locked(const xfer_buffer_borrow_t* upstream,
                                       uint32_t borrower_context_id, uint32_t flags,
                                       xfer_buffer_borrow_t* out_borrow) {
    borrow_slot_t* up = 0;
    object_slot_t* object = 0;

    if (!upstream || !out_borrow) {
        return WASMOS_ERR_XFER_BUFFER_NULL_ARG;
    }
    if (borrower_context_id == 0u) {
        return WASMOS_ERR_XFER_BUFFER_INVALID_CONTEXT;
    }
    if (!valid_flags(flags)) {
        return WASMOS_ERR_XFER_BUFFER_INVALID_FLAGS;
    }
    up = borrow_find(upstream->borrow_id);
    if (!up) {
        return WASMOS_ERR_XFER_BUFFER_INACTIVE_BORROW;
    }
    if ((flags & up->flags) != flags) {
        return WASMOS_ERR_XFER_BUFFER_RIGHTS_AMPLIFICATION;
    }
    if (up->kind == BUFFER_KIND_FRAMEBUFFER) {
        return WASMOS_ERR_XFER_BUFFER_NOT_REBORROWABLE;
    }
    object = object_find_by_id(up->buffer_id);
    if (!object) {
        return WASMOS_ERR_XFER_BUFFER_NOT_FOUND;
    }
    /* A borrower holds at most one active borrow per object. */
    if (borrow_find_for(up->buffer_id, borrower_context_id)) {
        return WASMOS_ERR_XFER_BUFFER_ALREADY_BORROWED;
    }
    return attach_borrow(
        object, up->borrow_id, up->borrower_context_id, borrower_context_id, flags, out_borrow);
}

static int xfer_buffer_unborrow_locked(const xfer_buffer_borrow_t* borrow) {
    borrow_slot_t* slot = 0;

    if (!borrow) {
        return WASMOS_ERR_XFER_BUFFER_NULL_ARG;
    }
    slot = borrow_find(borrow->borrow_id);
    if (!slot) {
        return WASMOS_ERR_XFER_BUFFER_INACTIVE_BORROW;
    }
    /* The DMA window is the mapper's transient, operational concern (scoped to
     * the device access); a borrow can't be torn down while its DMA is still
     * mapped — the mapper must unmap it first. The unborrow tears down every
     * reborrow downstream too, so a mapping on any of them refuses it the same
     * way. Buffer/borrow lifecycle (this unborrow) is separate and the lender's. */
    if (borrow_tree_dma_mapped(slot->borrow_id)) {
        return WASMOS_ERR_XFER_BUFFER_DMA_MAPPED;
    }
    borrow_revoke_tree(slot->borrow_id);
    return WASMOS_ERR_NONE;
}

/* Resolve a borrow binding for its GRANTOR (owner-push): authorizes the context
 * that created the borrow — its lender (the owner for a top-level borrow, or the
 * upstream borrower for a reborrow). Sibling of xfer_buffer_get_borrowed (which
 * authorizes the borrower, e.g. for DMA); feed the result to
 * xfer_buffer_unborrow so the grantor — and only the grantor — may drop it. */
static int xfer_buffer_get_lent_locked(uint32_t borrow_id, uint32_t lender_context_id,
                                       xfer_buffer_borrow_t* out_borrow) {
    borrow_slot_t* slot = 0;
    object_slot_t* object = 0;

    if (!out_borrow) {
        return WASMOS_ERR_XFER_BUFFER_NULL_ARG;
    }
    if (lender_context_id == 0u) {
        return WASMOS_ERR_XFER_BUFFER_INVALID_CONTEXT;
    }
    if (borrow_id == 0u) {
        return WASMOS_ERR_XFER_BUFFER_INACTIVE_BORROW;
    }
    slot = borrow_find(borrow_id);
    if (!slot) {
        return WASMOS_ERR_XFER_BUFFER_INACTIVE_BORROW;
    }
    if (slot->lender_context_id != lender_context_id) {
        return WASMOS_ERR_XFER_BUFFER_NO_ACCESS;
    }
    object = object_find_by_id(slot->buffer_id);
    if (!object) {
        return WASMOS_ERR_XFER_BUFFER_NOT_FOUND;
    }
    out_borrow->buffer.kind = slot->kind;
    out_borrow->buffer.buffer_id = slot->buffer_id;
    out_borrow->buffer.size_bytes = object->size_bytes;
    out_borrow->lender_context_id = slot->lender_context_id;
    out_borrow->borrower_context_id = slot->borrower_context_id;
    out_borrow->flags = slot->flags;
    out_borrow->borrow_id = slot->borrow_id;
    return WASMOS_ERR_NONE;
}

static int xfer_buffer_check_lent_locked(uint32_t buffer_id, uint32_t borrower_context_id,
                                         uint32_t lender_context_id, uint32_t requested_flags,
                                         uint32_t* out_borrow_id) {
    if (borrower_context_id == 0u || lender_context_id == 0u) {
        return WASMOS_ERR_XFER_BUFFER_INVALID_CONTEXT;
    }
    if (!valid_flags(requested_flags)) {
        return WASMOS_ERR_XFER_BUFFER_INVALID_FLAGS;
    }
    object_slot_t* object = object_find_by_id(buffer_id);
    if (!object || object->kind != BUFFER_KIND_TRANSFER) {
        return WASMOS_ERR_XFER_BUFFER_NOT_FOUND;
    }
    borrow_slot_t* borrow = borrow_find_for(buffer_id, borrower_context_id);
    if (!borrow) {
        return WASMOS_ERR_XFER_BUFFER_NO_ACCESS;
    }
    if (borrow->lender_context_id != lender_context_id) {
        return WASMOS_ERR_XFER_BUFFER_NOT_LENDER;
    }
    if ((borrow->flags & requested_flags) != requested_flags) {
        return WASMOS_ERR_XFER_BUFFER_INSUFFICIENT_RIGHTS;
    }
    if (out_borrow_id) {
        *out_borrow_id = borrow->borrow_id;
    }
    return WASMOS_ERR_NONE;
}

static int xfer_buffer_can_access_locked(const xfer_buffer_t* buffer, uint32_t accessor_context_id,
                                         uint32_t requested_flags) {
    object_slot_t* slot = object_find(buffer);
    borrow_slot_t* borrow = 0;

    if (!slot || accessor_context_id == 0u || !valid_flags(requested_flags)) {
        return 0;
    }
    if (slot->owner_context_id == accessor_context_id) {
        return 1;
    }
    borrow = borrow_find_for(slot->buffer_id, accessor_context_id);
    if (!borrow) {
        return 0;
    }
    return (borrow->flags & requested_flags) == requested_flags;
}

static int xfer_buffer_same_object_locked(const xfer_buffer_t* buffer, uint32_t accessor_context_id,
                                          uint32_t owner_context_id) {
    object_slot_t* slot = object_find(buffer);

    if (!slot || accessor_context_id == 0u || owner_context_id == 0u) {
        return 0;
    }
    if (slot->owner_context_id != owner_context_id) {
        return 0;
    }
    if (accessor_context_id == slot->owner_context_id) {
        return 1;
    }
    return borrow_find_for(slot->buffer_id, accessor_context_id) != 0;
}

static int xfer_buffer_dma_map_owned_locked(const xfer_buffer_owner_t* owner, uint32_t offset,
                                            uint32_t length, uint32_t direction_flags,
                                            xfer_buffer_dma_mapping_t* out_mapping) {
    object_slot_t* slot = 0;

    if (!owner || !out_mapping) {
        return WASMOS_ERR_XFER_BUFFER_NULL_ARG;
    }
    slot = object_find(&owner->buffer);
    if (!slot) {
        return WASMOS_ERR_XFER_BUFFER_NOT_FOUND;
    }
    if (slot->owner_context_id != owner->owner_context_id) {
        return WASMOS_ERR_XFER_BUFFER_NOT_OWNER;
    }
    if (!range_within(slot->size_bytes, offset, length)) {
        return WASMOS_ERR_XFER_BUFFER_RANGE;
    }
    /* Owner has implicit read/write, so any nonzero direction is permitted. */
    if (direction_flags == 0u) {
        return WASMOS_ERR_XFER_BUFFER_DIRECTION;
    }
    if (slot->dma_active) {
        return WASMOS_ERR_XFER_BUFFER_DMA_ACTIVE;
    }
    slot->dma_active = 1u;
    slot->dma_offset = offset;
    slot->dma_length = length;
    slot->dma_direction_flags = direction_flags;

    out_mapping->buffer.kind = slot->kind;
    out_mapping->buffer.buffer_id = slot->buffer_id;
    out_mapping->buffer.size_bytes = slot->size_bytes;
    out_mapping->owner_context_id = slot->owner_context_id;
    out_mapping->borrow_id = 0u;
    out_mapping->offset = offset;
    out_mapping->length = length;
    out_mapping->direction_flags = direction_flags;
    out_mapping->device_addr = slot->phys_base + (uint64_t)offset;
    out_mapping->generation = 0u;
    out_mapping->attached_via_borrow = 0u;
    out_mapping->active = 1u;
    return WASMOS_ERR_NONE;
}

static int xfer_buffer_dma_map_borrow_locked(const xfer_buffer_borrow_t* borrow, uint32_t offset,
                                             uint32_t length, uint32_t direction_flags,
                                             xfer_buffer_dma_mapping_t* out_mapping) {
    borrow_slot_t* slot = 0;
    object_slot_t* object = 0;

    if (!borrow || !out_mapping) {
        return WASMOS_ERR_XFER_BUFFER_NULL_ARG;
    }
    slot = borrow_find(borrow->borrow_id);
    if (!slot) {
        return WASMOS_ERR_XFER_BUFFER_INACTIVE_BORROW;
    }
    object = object_find_by_id(slot->buffer_id);
    if (!object) {
        return WASMOS_ERR_XFER_BUFFER_NOT_FOUND;
    }
    if (!range_within(object->size_bytes, offset, length)) {
        return WASMOS_ERR_XFER_BUFFER_RANGE;
    }
    if (!dma_direction_allowed(slot->flags, direction_flags)) {
        return WASMOS_ERR_XFER_BUFFER_DIRECTION;
    }
    if (slot->dma_active) {
        return WASMOS_ERR_XFER_BUFFER_DMA_ACTIVE;
    }
    int pin_rc = borrow_dma_pin(slot, object, offset, length);
    if (pin_rc != WASMOS_ERR_NONE) {
        return pin_rc;
    }
    slot->dma_active = 1u;
    slot->dma_stranded = 0u;
    slot->dma_orphaned = 0u;
    slot->dma_offset = offset;
    slot->dma_length = length;
    slot->dma_direction_flags = direction_flags;
    slot->dma_generation = g_next_dma_generation++;
    if (g_next_dma_generation == 0u) {
        g_next_dma_generation = 1u;
    }

    out_mapping->buffer.kind = object->kind;
    out_mapping->buffer.buffer_id = object->buffer_id;
    out_mapping->buffer.size_bytes = object->size_bytes;
    out_mapping->owner_context_id = 0u;
    out_mapping->borrow_id = slot->borrow_id;
    out_mapping->offset = offset;
    out_mapping->length = length;
    out_mapping->direction_flags = direction_flags;
    out_mapping->device_addr = object->phys_base + (uint64_t)offset;
    out_mapping->generation = slot->dma_generation;
    out_mapping->attached_via_borrow = 1u;
    out_mapping->active = 1u;
    return WASMOS_ERR_NONE;
}

static int xfer_buffer_dma_sync_locked(const xfer_buffer_dma_mapping_t* mapping, uint32_t offset,
                                       uint32_t length) {
    if (!mapping) {
        return WASMOS_ERR_XFER_BUFFER_NULL_ARG;
    }
    if (!mapping->active) {
        return WASMOS_ERR_XFER_BUFFER_INACTIVE_MAPPING;
    }
    if (!range_within(mapping->length, offset, length)) {
        return WASMOS_ERR_XFER_BUFFER_RANGE;
    }
    return WASMOS_ERR_NONE;
}

static int xfer_buffer_dma_unmap_locked(xfer_buffer_dma_mapping_t* mapping) {
    if (!mapping) {
        return WASMOS_ERR_XFER_BUFFER_NULL_ARG;
    }
    if (!mapping->active) {
        return WASMOS_ERR_XFER_BUFFER_INACTIVE_MAPPING;
    }
    if (mapping->attached_via_borrow) {
        borrow_slot_t* slot = borrow_find_mapping(mapping->borrow_id);
        if (!slot || !slot->dma_active || slot->dma_stranded ||
            slot->dma_generation != mapping->generation) {
            return WASMOS_ERR_XFER_BUFFER_INACTIVE_MAPPING;
        }
        borrow_dma_release(slot);
    } else {
        object_slot_t* slot = object_find_by_id(mapping->buffer.buffer_id);
        if (slot) {
            slot->dma_active = 0u;
        }
    }
    mapping->active = 0u;
    return WASMOS_ERR_NONE;
}

static int xfer_buffer_dma_unmap_borrow_locked(uint32_t borrow_id, uint32_t context_id) {
    if (context_id == 0u) {
        return WASMOS_ERR_XFER_BUFFER_INVALID_CONTEXT;
    }
    borrow_slot_t* slot = borrow_find_mapping(borrow_id);
    if (!slot) {
        return WASMOS_ERR_XFER_BUFFER_INACTIVE_BORROW;
    }
    if (slot->borrower_context_id != context_id) {
        return WASMOS_ERR_XFER_BUFFER_NO_ACCESS;
    }
    if (!slot->dma_active || slot->dma_stranded) {
        return WASMOS_ERR_XFER_BUFFER_INACTIVE_MAPPING;
    }
    borrow_dma_release(slot);
    return WASMOS_ERR_NONE;
}

static void xfer_buffer_dma_release_context_locked(uint32_t context_id) {
    list_iter_t it;
    borrow_slot_t* slot = 0;

    if (context_id == 0u || registry_init_once() != 0) {
        return;
    }
    slot = (borrow_slot_t*)list_first(&g_borrows, &it);
    while (slot) {
        if (slot->dma_active && !slot->dma_stranded && slot->borrower_context_id == context_id) {
            borrow_dma_release(slot);
        }
        slot = (borrow_slot_t*)list_next(&it);
    }
}

static void xfer_buffer_drop_context_locked(uint32_t context_id) {
    list_iter_t it;
    borrow_slot_t* borrow = 0;
    object_slot_t* object = 0;

    if (context_id == 0u || registry_init_once() != 0) {
        return;
    }
    /* Revoke every borrow this context issued (as lender) or holds (as
     * borrower), cascading through downstream reborrows. */
    borrow = (borrow_slot_t*)list_first(&g_borrows, &it);
    while (borrow) {
        if (borrow->active && (borrow->lender_context_id == context_id ||
                               borrow->borrower_context_id == context_id)) {
            borrow_revoke_tree(borrow->borrow_id);
        }
        borrow = (borrow_slot_t*)list_next(&it);
    }
    /* Destroy objects owned by this context, revoking any borrows still rooted
     * in them and freeing the owner's reference on their backing; a live
     * borrow-side mapping keeps its own. */
    object = (object_slot_t*)list_first(&g_objects, &it);
    while (object) {
        if (object->active && object->owner_context_id == context_id) {
            object_revoke_all_borrows(object->buffer_id);
            object_free_backing(object);
            object->active = 0u;
        }
        object = (object_slot_t*)list_next(&it);
    }
    /* A DMA mapping the context still holds as mapper was not released through
     * xfer_buffer_dma_release_context, so nothing reported its device quiesced:
     * the device may still write the frames. The mapping is stranded and keeps
     * its frame reference for good -- a bounded leak in place of a write into
     * recycled memory. */
    borrow = (borrow_slot_t*)list_first(&g_borrows, &it);
    while (borrow) {
        if (borrow->dma_active && borrow->borrower_context_id == context_id) {
            borrow->dma_stranded = 1u;
            borrow_dma_orphan(borrow);
        }
        borrow = (borrow_slot_t*)list_next(&it);
    }
}

/* -------------------------------------------------------------------------
 * Public API: SMP-locking wrappers around the *_locked registry cores.
 * Each takes g_xfer_lock for the whole operation so concurrent acquire/
 * release/borrow/drop_context across CPUs cannot corrupt the object/borrow
 * lists. xfer_buffer_size() is intentionally lock-free (it touches no
 * registry state).
 * ---------------------------------------------------------------------- */

int xfer_buffer_acquire(uint32_t kind, uint32_t owner_context_id, uint32_t minimum_size,
                        xfer_buffer_owner_t* out_owner) {
    ksync_spinlock_lock(&g_xfer_lock);
    int rc = xfer_buffer_acquire_locked(kind, owner_context_id, minimum_size, out_owner);
    ksync_spinlock_unlock(&g_xfer_lock);
    return rc;
}

int xfer_buffer_get_owned(const xfer_buffer_t* buffer, uint32_t context_id,
                          xfer_buffer_owner_t* out_owner) {
    ksync_spinlock_lock(&g_xfer_lock);
    int rc = xfer_buffer_get_owned_locked(buffer, context_id, out_owner);
    ksync_spinlock_unlock(&g_xfer_lock);
    return rc;
}

/* Release, transfer, unborrow and drop_context notify the revoke hook after
 * dropping the lock: the hook edits page tables and shoots TLBs down, and a
 * mapping's own frame reference keeps the frames alive until it has. */
int xfer_buffer_release_owned(const xfer_buffer_owner_t* owner) {
    ksync_spinlock_lock(&g_xfer_lock);
    int rc = xfer_buffer_release_owned_locked(owner);
    ksync_spinlock_unlock(&g_xfer_lock);
    if (rc == WASMOS_ERR_NONE) {
        notify_revoked(owner->buffer.buffer_id);
    }
    return rc;
}

int xfer_buffer_transfer_ownership(const xfer_buffer_owner_t* current_owner,
                                   uint32_t new_owner_context_id) {
    ksync_spinlock_lock(&g_xfer_lock);
    int rc = xfer_buffer_transfer_ownership_locked(current_owner, new_owner_context_id);
    ksync_spinlock_unlock(&g_xfer_lock);
    if (rc == WASMOS_ERR_NONE) {
        notify_revoked(current_owner->buffer.buffer_id);
    }
    return rc;
}

int xfer_buffer_borrow(const xfer_buffer_owner_t* owner, uint32_t borrower_context_id,
                       uint32_t flags, xfer_buffer_borrow_t* out_borrow) {
    ksync_spinlock_lock(&g_xfer_lock);
    int rc = xfer_buffer_borrow_locked(owner, borrower_context_id, flags, out_borrow);
    ksync_spinlock_unlock(&g_xfer_lock);
    return rc;
}

int xfer_buffer_reborrow(const xfer_buffer_borrow_t* upstream, uint32_t borrower_context_id,
                         uint32_t flags, xfer_buffer_borrow_t* out_borrow) {
    ksync_spinlock_lock(&g_xfer_lock);
    int rc = xfer_buffer_reborrow_locked(upstream, borrower_context_id, flags, out_borrow);
    ksync_spinlock_unlock(&g_xfer_lock);
    return rc;
}

int xfer_buffer_unborrow(const xfer_buffer_borrow_t* borrow) {
    ksync_spinlock_lock(&g_xfer_lock);
    int rc = xfer_buffer_unborrow_locked(borrow);
    ksync_spinlock_unlock(&g_xfer_lock);
    if (rc == WASMOS_ERR_NONE) {
        notify_revoked(borrow->buffer.buffer_id);
    }
    return rc;
}

int xfer_buffer_get_lent(uint32_t borrow_id, uint32_t lender_context_id,
                         xfer_buffer_borrow_t* out_borrow) {
    ksync_spinlock_lock(&g_xfer_lock);
    int rc = xfer_buffer_get_lent_locked(borrow_id, lender_context_id, out_borrow);
    ksync_spinlock_unlock(&g_xfer_lock);
    return rc;
}

int xfer_buffer_check_lent(uint32_t buffer_id, uint32_t borrower_context_id,
                           uint32_t lender_context_id, uint32_t requested_flags,
                           uint32_t* out_borrow_id) {
    ksync_spinlock_lock(&g_xfer_lock);
    int rc = xfer_buffer_check_lent_locked(
        buffer_id, borrower_context_id, lender_context_id, requested_flags, out_borrow_id);
    ksync_spinlock_unlock(&g_xfer_lock);
    return rc;
}

int xfer_buffer_can_access(const xfer_buffer_t* buffer, uint32_t accessor_context_id,
                           uint32_t requested_flags) {
    ksync_spinlock_lock(&g_xfer_lock);
    int rc = xfer_buffer_can_access_locked(buffer, accessor_context_id, requested_flags);
    ksync_spinlock_unlock(&g_xfer_lock);
    return rc;
}

/* Pure arithmetic; takes no lock. Both values are non-negative once the sign
 * tests pass, so their 64-bit sum is below 2^32 and cannot wrap. */
int xfer_buffer_check_copy_range(int32_t offset, int32_t len, uint64_t size_bytes) {
    if (len < 0) {
        return WASMOS_ERR_XFER_BUFFER_INVALID_SIZE;
    }
    if (offset < 0) {
        return WASMOS_ERR_XFER_BUFFER_RANGE;
    }
    if ((uint64_t)offset + (uint64_t)len > size_bytes) {
        return WASMOS_ERR_XFER_BUFFER_RANGE;
    }
    return WASMOS_ERR_NONE;
}

int xfer_buffer_same_object(const xfer_buffer_t* buffer, uint32_t accessor_context_id,
                            uint32_t owner_context_id) {
    ksync_spinlock_lock(&g_xfer_lock);
    int rc = xfer_buffer_same_object_locked(buffer, accessor_context_id, owner_context_id);
    ksync_spinlock_unlock(&g_xfer_lock);
    return rc;
}

int xfer_buffer_dma_map_owned(const xfer_buffer_owner_t* owner, uint32_t offset, uint32_t length,
                              uint32_t direction_flags, xfer_buffer_dma_mapping_t* out_mapping) {
    ksync_spinlock_lock(&g_xfer_lock);
    int rc = xfer_buffer_dma_map_owned_locked(owner, offset, length, direction_flags, out_mapping);
    ksync_spinlock_unlock(&g_xfer_lock);
    return rc;
}

int xfer_buffer_dma_map_borrow(const xfer_buffer_borrow_t* borrow, uint32_t offset, uint32_t length,
                               uint32_t direction_flags, xfer_buffer_dma_mapping_t* out_mapping) {
    ksync_spinlock_lock(&g_xfer_lock);
    int rc =
        xfer_buffer_dma_map_borrow_locked(borrow, offset, length, direction_flags, out_mapping);
    ksync_spinlock_unlock(&g_xfer_lock);
    return rc;
}

int xfer_buffer_dma_sync(const xfer_buffer_dma_mapping_t* mapping, uint32_t offset,
                         uint32_t length) {
    ksync_spinlock_lock(&g_xfer_lock);
    int rc = xfer_buffer_dma_sync_locked(mapping, offset, length);
    ksync_spinlock_unlock(&g_xfer_lock);
    return rc;
}

int xfer_buffer_dma_unmap(xfer_buffer_dma_mapping_t* mapping) {
    ksync_spinlock_lock(&g_xfer_lock);
    int rc = xfer_buffer_dma_unmap_locked(mapping);
    ksync_spinlock_unlock(&g_xfer_lock);
    return rc;
}

int xfer_buffer_dma_unmap_borrow(uint32_t borrow_id, uint32_t context_id) {
    ksync_spinlock_lock(&g_xfer_lock);
    int rc = xfer_buffer_dma_unmap_borrow_locked(borrow_id, context_id);
    ksync_spinlock_unlock(&g_xfer_lock);
    return rc;
}

void xfer_buffer_dma_release_context(uint32_t context_id) {
    ksync_spinlock_lock(&g_xfer_lock);
    xfer_buffer_dma_release_context_locked(context_id);
    ksync_spinlock_unlock(&g_xfer_lock);
}

uint64_t xfer_buffer_dma_orphaned_pages(void) {
    ksync_spinlock_lock(&g_xfer_lock);
    uint64_t pages = g_dma_orphaned_pages;
    ksync_spinlock_unlock(&g_xfer_lock);
    return pages;
}

void xfer_buffer_drop_context(uint32_t context_id) {
    ksync_spinlock_lock(&g_xfer_lock);
    xfer_buffer_drop_context_locked(context_id);
    ksync_spinlock_unlock(&g_xfer_lock);
    if (context_id != 0u) {
        notify_revoked(0u);
    }
}

/* The authority a CPU mapping was taken under, re-checked: the object alive and
 * owned by the context (borrow_id 0) in the ownership epoch the mapping
 * recorded, or the borrow active, held by the context and over that object.
 * check_epoch is 0 when the mapping is being taken and has no epoch yet.
 * Reports the object; NULL when the authority is gone. */
static object_slot_t* cpu_authority_locked(uint32_t buffer_id, uint32_t borrow_id,
                                           uint32_t context_id, int check_epoch,
                                           uint32_t owner_epoch, uint32_t* out_rights,
                                           int* out_rc) {
    object_slot_t* object = object_find_by_id(buffer_id);
    if (!object) {
        *out_rc = WASMOS_ERR_XFER_BUFFER_NOT_FOUND;
        return 0;
    }
    if (borrow_id == 0u) {
        if (object->owner_context_id != context_id ||
            (check_epoch && object->owner_epoch != owner_epoch)) {
            *out_rc = WASMOS_ERR_XFER_BUFFER_NOT_OWNER;
            return 0;
        }
        *out_rights = BUFFER_BORROW_READ | BUFFER_BORROW_WRITE;
        return object;
    }
    borrow_slot_t* borrow = borrow_find(borrow_id);
    if (!borrow || borrow->buffer_id != buffer_id || borrow->borrower_context_id != context_id) {
        *out_rc = WASMOS_ERR_XFER_BUFFER_INACTIVE_BORROW;
        return 0;
    }
    *out_rights = borrow->flags;
    return object;
}

int xfer_buffer_cpu_pin(uint32_t buffer_id, uint32_t borrow_id, uint32_t context_id,
                        xfer_buffer_cpu_window_t* out) {
    if (!out) {
        return WASMOS_ERR_XFER_BUFFER_NULL_ARG;
    }
    ksync_spinlock_lock(&g_xfer_lock);
    int rc = WASMOS_ERR_NONE;
    uint32_t rights = 0u;
    object_slot_t* object =
        cpu_authority_locked(buffer_id, borrow_id, context_id, 0, 0u, &rights, &rc);
    if (object && object->kind != BUFFER_KIND_TRANSFER) {
        rc = WASMOS_ERR_XFER_BUFFER_INVALID_KIND;
        object = 0;
    }
    if (object && (object->phys_base == 0u || (object->phys_base & (XFER_PAGE_SIZE - 1u)) != 0u ||
                   object->size_bytes == 0u)) {
        rc = WASMOS_ERR_XFER_BUFFER_NO_BACKING;
        object = 0;
    }
    if (object) {
        uint64_t pages = ((uint64_t)object->size_bytes + XFER_PAGE_SIZE - 1u) / XFER_PAGE_SIZE;
        pfa_pin_pages(object->phys_base, pages);
        out->phys_base = object->phys_base;
        out->size_bytes = object->size_bytes;
        out->rights = rights;
        out->owner_epoch = object->owner_epoch;
    }
    ksync_spinlock_unlock(&g_xfer_lock);
    return rc;
}

int xfer_buffer_cpu_authorized(uint32_t buffer_id, uint32_t borrow_id, uint32_t owner_epoch,
                               uint32_t context_id) {
    ksync_spinlock_lock(&g_xfer_lock);
    int rc = WASMOS_ERR_NONE;
    uint32_t rights = 0u;
    int authorized =
        cpu_authority_locked(buffer_id, borrow_id, context_id, 1, owner_epoch, &rights, &rc) != 0;
    ksync_spinlock_unlock(&g_xfer_lock);
    return authorized;
}

/* Kernel pointer to the `len` object bytes at `phys`. */
static uint8_t* copy_frame_ptr(uint64_t phys, uint32_t len) {
#ifdef WASMOS_XFER_BUFFER_TEST_SEAMS
    return (uint8_t*)xfer_buffer_test_phys_ptr(phys, len);
#else
    (void)len;
    return (uint8_t*)phys_to_virt(phys);
#endif
}

/* Authorizes a copy of [offset, offset+len) of a TRANSFER object for
 * `context_id` with `rights`: the owner, or a borrower whose borrow carries
 * them. Reports the object. */
static int copy_authorize_locked(uint32_t buffer_id, uint32_t context_id, uint32_t rights,
                                 int32_t offset, int32_t len, const object_slot_t** out) {
    if (context_id == 0u) {
        return WASMOS_ERR_XFER_BUFFER_INVALID_CONTEXT;
    }
    const object_slot_t* object = object_find_by_id(buffer_id);
    if (!object || object->kind != BUFFER_KIND_TRANSFER) {
        return WASMOS_ERR_XFER_BUFFER_NOT_FOUND;
    }
    if (object->owner_context_id != context_id) {
        const borrow_slot_t* borrow = borrow_find_for(object->buffer_id, context_id);
        if (!borrow || (borrow->flags & rights) != rights) {
            return WASMOS_ERR_XFER_BUFFER_NO_ACCESS;
        }
    }
    int rc = xfer_buffer_check_copy_range(offset, len, object->size_bytes);
    if (rc != WASMOS_ERR_NONE) {
        return rc;
    }
    if (object->phys_base == 0u) {
        return WASMOS_ERR_XFER_BUFFER_NO_BACKING;
    }
    *out = object;
    return WASMOS_ERR_NONE;
}

/* Takes one frame reference on every page of `object` that the non-empty
 * range [offset, offset+len) touches, all or none, and reports the first page
 * and the page count. A page that cannot take one (pfa_try_pin_page: count
 * saturated, #939, or quarantined) refuses the copy with FRAME_REFS after the
 * references already taken are dropped again. */
static int copy_pin_locked(const object_slot_t* object, uint32_t offset, uint32_t len,
                           uint64_t* out_base, uint32_t* out_pages) {
    uint32_t first = offset / XFER_PAGE_SIZE;
    uint32_t last = (offset + len - 1u) / XFER_PAGE_SIZE;
    uint64_t base = object->phys_base + (uint64_t)first * XFER_PAGE_SIZE;
    uint32_t pages = last - first + 1u;
    for (uint32_t i = 0; i < pages; i++) {
        if (!pfa_try_pin_page(base + (uint64_t)i * XFER_PAGE_SIZE)) {
            if (i != 0u) {
                pfa_free_pages(base, i);
            }
            return WASMOS_ERR_XFER_BUFFER_FRAME_REFS;
        }
    }
    *out_base = base;
    *out_pages = pages;
    return WASMOS_ERR_NONE;
}

/* The copy behind xfer_buffer_copy_out (`rights` READ: object to the kernel
 * side) and xfer_buffer_copy_in (`rights` WRITE: kernel side to object).
 *
 * The kernel side is resolved only once the copy is authorized, with no lock
 * held: resolving a guest range can commit linear memory, which a refused call
 * must not do, and the authorized range bounds `len` by the object's size.
 * The authority check runs again under g_xfer_lock together with the frame
 * references, so no release or owner exit fits between the check that counts
 * and the pin; one that ran while the kernel side was resolved is reported as
 * that check's code. The copy runs after the lock is dropped: the kernel side
 * may be a guest's linear memory, whose access can take a page fault
 * (paging_sync_linmem_window), and a copy of up to a whole object under the
 * registry lock would stall every transfer-buffer operation on every CPU. The
 * references are dropped after the copy: a release or an owner exit during it
 * leaves the frames allocated until that drop, which frees them. */
static int xfer_buffer_copy(uint32_t buffer_id, uint32_t context_id, uint32_t rights,
                            int32_t offset, int32_t len, xfer_buffer_copy_resolve_t resolve,
                            void* arg) {
    const object_slot_t* object = 0;
    uint64_t pin_base = 0u;
    uint32_t pin_pages = 0u;

    if (!resolve) {
        return WASMOS_ERR_XFER_BUFFER_NULL_ARG;
    }
    ksync_spinlock_lock(&g_xfer_lock);
    int rc = copy_authorize_locked(buffer_id, context_id, rights, offset, len, &object);
    ksync_spinlock_unlock(&g_xfer_lock);
    if (rc != WASMOS_ERR_NONE || len == 0) {
        return rc;
    }
    uint8_t* kernel = (uint8_t*)resolve(arg, (uint32_t)len);
    if (!kernel) {
        return WASMOS_ERR_XFER_BUFFER_RANGE;
    }
    ksync_spinlock_lock(&g_xfer_lock);
    rc = copy_authorize_locked(buffer_id, context_id, rights, offset, len, &object);
    if (rc == WASMOS_ERR_NONE) {
        rc = copy_pin_locked(object, (uint32_t)offset, (uint32_t)len, &pin_base, &pin_pages);
    }
    const uint64_t phys =
        rc == WASMOS_ERR_NONE ? object->phys_base + (uint64_t)(uint32_t)offset : 0u;
    ksync_spinlock_unlock(&g_xfer_lock);
    if (rc != WASMOS_ERR_NONE) {
        return rc;
    }
#ifdef WASMOS_XFER_BUFFER_TEST_SEAMS
    xfer_buffer_test_copy_seam();
#endif
    /* Two aliases of the same frames -- the kernel side being a guest window
     * of this very object -- copy in no specified byte order, so the bytes in
     * the overlap are unspecified. Only bytes the caller may write anyway are
     * affected: its own memory for a read, an object it holds WRITE on for a
     * write. */
    uint8_t* frames = copy_frame_ptr(phys, (uint32_t)len);
    if (rights == BUFFER_BORROW_READ) {
        memcpy(kernel, frames, (size_t)len);
    } else {
        memcpy(frames, kernel, (size_t)len);
    }
    pfa_free_pages(pin_base, pin_pages);
    return WASMOS_ERR_NONE;
}

int xfer_buffer_copy_out(uint32_t buffer_id, uint32_t context_id, int32_t offset, int32_t len,
                         xfer_buffer_copy_resolve_t resolve_dst, void* arg) {
    return xfer_buffer_copy(
        buffer_id, context_id, BUFFER_BORROW_READ, offset, len, resolve_dst, arg);
}

int xfer_buffer_copy_in(uint32_t buffer_id, uint32_t context_id, int32_t offset, int32_t len,
                        xfer_buffer_copy_resolve_t resolve_src, void* arg) {
    return xfer_buffer_copy(
        buffer_id, context_id, BUFFER_BORROW_WRITE, offset, len, resolve_src, arg);
}

void xfer_buffer_set_revoke_hook(xfer_buffer_revoke_hook_t hook) {
    __atomic_store_n(&g_revoke_hook, hook, __ATOMIC_RELEASE);
}

uint64_t xfer_buffer_object_phys(const xfer_buffer_t* buffer) {
    ksync_spinlock_lock(&g_xfer_lock);
    uint64_t phys = xfer_buffer_object_phys_locked(buffer);
    ksync_spinlock_unlock(&g_xfer_lock);
    return phys;
}

int xfer_buffer_describe(uint32_t buffer_id, uint32_t kind, uint32_t context_id,
                         xfer_buffer_t* out) {
    ksync_spinlock_lock(&g_xfer_lock);
    int rc = xfer_buffer_describe_locked(buffer_id, kind, context_id, out);
    ksync_spinlock_unlock(&g_xfer_lock);
    return rc;
}

int xfer_buffer_get_borrowed(uint32_t borrow_id, uint32_t context_id,
                             xfer_buffer_borrow_t* out_borrow,
                             xfer_buffer_dma_mapping_t* out_mapping) {
    ksync_spinlock_lock(&g_xfer_lock);
    int rc = xfer_buffer_get_borrowed_locked(borrow_id, context_id, out_borrow, out_mapping);
    ksync_spinlock_unlock(&g_xfer_lock);
    return rc;
}

/* Contract on the declaration in xfer_buffer.h. Every way the borrow is not
 * the caller's answers INACTIVE_BORROW, so a probe cannot tell another
 * context's live borrow from an ended one. */
int xfer_buffer_borrow_size(uint32_t borrow_id, uint32_t context_id, uint32_t* out_size) {
    xfer_buffer_borrow_t borrow;
    if (!out_size) {
        return WASMOS_ERR_XFER_BUFFER_NULL_ARG;
    }
    *out_size = 0u;
    if (context_id == 0u) {
        return WASMOS_ERR_XFER_BUFFER_INVALID_CONTEXT;
    }
    int rc = xfer_buffer_get_borrowed(borrow_id, context_id, &borrow, 0);
    if (rc != WASMOS_ERR_NONE) {
        return WASMOS_ERR_XFER_BUFFER_INACTIVE_BORROW;
    }
    *out_size = borrow.buffer.size_bytes;
    return WASMOS_ERR_NONE;
}
