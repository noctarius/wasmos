#ifndef WASMOS_KERNEL_HOSTCALL_DMA_H
#define WASMOS_KERNEL_HOSTCALL_DMA_H

#include <stdint.h>

#include "wasmos_status.h"

/*
 * hostcall_dma.h — the policy decision behind the dma_* host calls, once.
 *
 * `abi/hostcalls.yaml` declares dma_map_borrow, dma_sync_borrow and
 * dma_unmap_borrow; WARP's shim for them (`warp/link_dma.cpp`) only marshals
 * its widened scalar arguments. What a guest is PERMITTED to do lives here, so
 * every caller -- the WARP shim, the native driver API and the native
 * syscalls -- applies the same
 * capability, direction, length and window checks, and a shim that only
 * marshals cannot drift from them.
 *
 * Arguments are signed on purpose. A guest passes a wasm i32, but WARP widens
 * it to uint32_t before the call, so a negative handle arrives above
 * INT32_MAX; taking int32_t here means the sign is re-checked in one place and
 * a malformed handle is WASMOS_ERR_DMA_INVALID rather than whatever the
 * wrapped value happened to select.
 *
 * The caller's context is resolved here from the current process, not passed
 * in: a guest must not be able to name the context its rights are checked
 * against.
 */

/*
 * Map [offset, offset+length) of the caller's borrow `borrow_id` for device DMA
 * in `direction_flags` (WASMOS_DMA_DIR_*). Requires POLICY_ACTION_DMA_BUFFER,
 * that the caller is the borrower, and that the direction is within both the
 * borrow's rights and the context's DMA capability.
 *
 * Returns the device DMA address as a positive i32. Failures are negative:
 *
 *   WASMOS_ERR_DMA_INVALID      a non-positive argument, or a negative offset
 *   WASMOS_ERR_DMA_DENY         no current process, no dma.buffer capability,
 *                               an unresolvable borrow, a direction the
 *                               capability does not grant, or a failed mapping
 *   WASMOS_ERR_DMA_RANGE        `length` exceeds the capability's per-mapping
 *                               byte budget, or the resulting device address
 *                               falls outside every granted window
 *   WASMOS_ERR_DMA_ADDR_TOO_LARGE  the mapping succeeded but its device address
 *                               does not fit the i32 return channel
 *
 * The RANGE and ADDR_TOO_LARGE paths tear the mapping down before returning: a
 * refused call must not leave the device holding a live window.
 */
int32_t hostcall_dma_map_borrow(int32_t borrow_id, int32_t offset, int32_t length,
                                int32_t direction_flags);

/*
 * Synchronise [offset, offset+length) of the mapping behind `borrow_id` for
 * cache coherency, where the range is relative to the mapped range and not to
 * the object. `sync_op` must be WASMOS_DMA_SYNC_TO_DEVICE, _FROM_DEVICE or
 * _BIDIR; it is validated but not forwarded, because this architecture is
 * DMA-coherent and xfer_buffer_dma_sync receives only the range, so all three
 * directions behave identically. Validating it anyway keeps a guest that passes
 * a garbage opcode from believing it asked for something.
 *
 * Requires POLICY_ACTION_DMA_BUFFER and that the caller is the borrower.
 * Returns WASMOS_ERR_NONE, WASMOS_ERR_DMA_INVALID for a bad argument, or
 * WASMOS_ERR_DMA_DENY for the capability, borrow or sync failing.
 */
int32_t hostcall_dma_sync_borrow(int32_t borrow_id, int32_t offset, int32_t length,
                                 int32_t sync_op);

/*
 * Tear down the DMA mapping established for `borrow_id`, after which the device
 * address hostcall_dma_map_borrow returned is no longer valid. Requires
 * POLICY_ACTION_DMA_BUFFER and that the caller is the borrower. The borrow
 * need not be active any more: a mapping whose borrow was revoked under it
 * (xfer_buffer_dma_unmap_borrow) is ended the same way. Returns
 * WASMOS_ERR_NONE, WASMOS_ERR_DMA_INVALID for a non-positive borrow_id, or
 * WASMOS_ERR_DMA_DENY when the borrow or its mapping cannot be resolved or the
 * unmap fails.
 */
int32_t hostcall_dma_unmap_borrow(int32_t borrow_id);

/* The largest driver-owned DMA region one call reserves, in pages (4 MiB). */
#define DMA_REGION_MAX_PAGES 1024u

/*
 * Reserve the physical backing of a driver-owned DMA region for context_id
 * (docs/architecture/12-dma-transfers.md "Driver-Owned DMA Regions"): `pages`
 * contiguous frames below 2 GiB, so the legacy virtqueue PFN register and the
 * signed 32-bit device-address contract hold, zero-filled, so no driver reads
 * what the frames last held. Requires POLICY_ACTION_DMA_BUFFER,
 * a range inside one of the context's approved DMA windows, and room in its
 * declared page budget.
 *
 * Every region allocator -- WARP's `region_alloc`, the native driver API's
 * dma_region_alloc -- calls this and then maps the frames its own
 * way, without clearing them again. A granted reservation is already charged against the budget, so
 * reservations outstanding at once on several CPUs never exceed it together;
 * when the mapping fails the caller owes dma_region_unreserve.
 *
 * Returns WASMOS_ERR_NONE and *out_phys, else, with nothing allocated:
 *   WASMOS_ERR_DMA_INVALID      `pages` is 0 or above DMA_REGION_MAX_PAGES
 *   WASMOS_ERR_DMA_DENY         no dma.buffer capability
 *   WASMOS_ERR_DMA_UNAVAILABLE  no contiguous run below 2 GiB
 *   WASMOS_ERR_DMA_RANGE        the run falls outside every approved window, or
 *                               would exceed the declared page budget
 */
int32_t dma_region_reserve(uint32_t context_id, uint32_t pages, uint64_t* out_phys);

/* Undo a dma_region_reserve whose mapping failed: return its `pages` frames at
 * `phys` and its charge against context_id's budget. */
void dma_region_unreserve(uint32_t context_id, uint64_t phys, uint32_t pages);

#endif /* WASMOS_KERNEL_HOSTCALL_DMA_H */
