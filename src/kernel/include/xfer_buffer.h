#ifndef WASMOS_XFER_BUFFER_H
#define WASMOS_XFER_BUFFER_H

#include <stdint.h>
#include "wasmos_status.h"

#ifdef __cplusplus
extern "C" {
#endif

/**
 * @file xfer_buffer.h
 * @brief Object/owner/borrow xfer-buffer model.
 *
 * <p>This is the real xfer-buffer subsystem surface. A xfer buffer is a
 * first-class object with a single current owner. Ownership can be transferred,
 * the owner can lend the object to any number of borrowers, and each borrow is
 * an independent first-class handle with its own rights, lifetime, reborrow
 * tree, and optional DMA attachment.
 *
 * <p>Core model:
 *
 * <ul>
 * <li>A xfer buffer is a distinct object with one current owner.</li>
 * <li>The owner may borrow the object to other contexts without giving up
 *     ownership. A borrower can hold multiple simultaneous borrows to distinct
 *     objects; there is no one-borrow-per-context slot.</li>
 * <li>A borrower may reborrow only from an active borrow it holds, and may not
 *     amplify rights beyond what it already has.</li>
 * <li>Ownership may also be transferred. After transfer, the recipient becomes
 *     the new owner and the previous owner is no longer the owner.</li>
 * <li>Only the current owner may destroy or release the buffer object itself.
 *     Borrowers release borrow handles; they never destroy the object.
 *     Destroying the object cascade-revokes every borrow of it, so borrows
 *     never outlive their object.</li>
 * </ul>
 *
 * <p>Kind rules:
 *
 * <ul>
 * <li>{@code BUFFER_KIND_TRANSFER} is a generic transferable bulk-data
 *     buffer.</li>
 * <li>{@code BUFFER_KIND_FRAMEBUFFER} is a special local-only backing class:
 *     it may only be borrowed by its own owner, may not be reborrowed, and may
 *     not be transferred between owners.</li>
 * </ul>
 *
 * <p>DMA rules:
 *
 * <ul>
 * <li>DMA attaches either to one owned buffer object or to one specific active
 *     borrow handle, never to "the borrower context as a whole".</li>
 * <li>DMA attached through a borrow must never outlive that borrow.</li>
 * <li>Owner-side release is rejected while owner-side DMA is still mapped.</li>
 * <li>Borrow-side unborrow is rejected while that borrow's DMA is still
 *     mapped.</li>
 * <li>DMA direction requirements are derived from access rights: read required
 *     for {@code TO_DEVICE}, write required for {@code FROM_DEVICE}, both
 *     required for bidirectional DMA.</li>
 * </ul>
 */

/* Transfer-buffer kinds.  TRANSFER objects are right-sized at acquire; FRAMEBUFFER names
 * the single hardware scanout buffer, whose size is fixed by the display.  0 is not a
 * kind, so it is what an unknown kind reports. */
#define BUFFER_KIND_TRANSFER 1u
#define BUFFER_KIND_FRAMEBUFFER 2u

/* Borrow access rights; they compose.  A borrow with neither bit is not useful and a
 * reborrow may never widen the rights it was given. */
#define BUFFER_BORROW_READ 0x1u
#define BUFFER_BORROW_WRITE 0x2u
/* Not a right: asks the kernel to tell the grantee endpoint about the borrow
 * with the owed WASMOS_IPC_BORROW_OFFER notice (xfer_buffer_borrow_offer;
 * docs/architecture/33-completion-ports.md, "Opening a channel"). Accepted only
 * by the borrow glue, which strips it before calling xfer_buffer_borrow; the
 * core's rights stay READ | WRITE, and a reborrow with it is refused with
 * WASMOS_ERR_XFER_BUFFER_INVALID_FLAGS. */
#define BUFFER_BORROW_OFFER 0x4u

/* Every entry point below that returns a status uses the packed xfer_buffer
 * domain in abi/errors.yaml: WASMOS_ERR_NONE (0) on success, else a negative
 * WASMOS_ERR_XFER_BUFFER_* naming the specific failure. The two predicates
 * (xfer_buffer_can_access, xfer_buffer_same_object) return 1/0 instead, and
 * xfer_buffer_size/xfer_buffer_object_phys return a value with 0 meaning
 * "unknown". */

/**
 * Stable descriptor of a buffer object, independent of its current owner or
 * borrow graph. {@code size_bytes} is this object's own capacity, fixed at
 * acquire time, and the upper bound for borrow access, transfers, and DMA
 * subranges. It is not the kind's capacity: a TRANSFER object is right-sized to
 * the requested minimum, rounded up to a whole number of pages.
 */
typedef struct {
    uint32_t kind;
    uint32_t buffer_id;
    uint32_t size_bytes;
} xfer_buffer_t;

/**
 * Current owner binding for a buffer object. Ownership grants implicit
 * read/write access and the right to borrow, transfer, and destroy the object.
 */
typedef struct {
    xfer_buffer_t buffer;
    uint32_t owner_context_id;
} xfer_buffer_owner_t;

/**
 * One active borrow edge in the borrow graph: a specific access grant from one
 * lender context (owner or an upstream borrower) to one borrower context over
 * one buffer object.
 */
typedef struct {
    xfer_buffer_t buffer;
    uint32_t lender_context_id;
    uint32_t borrower_context_id;
    uint32_t flags;
    uint32_t borrow_id;
} xfer_buffer_borrow_t;

/**
 * Active DMA attachment, either to an owner binding or to a specific active
 * borrow. {@code attached_via_borrow} distinguishes the two modes.
 */
typedef struct {
    xfer_buffer_t buffer;
    uint32_t owner_context_id; /* object's owner at map time */
    uint32_t borrow_id;        /* the borrow this is attached to; 0 for an owner mapping */
    uint32_t offset;           /* byte offset of the mapped range from the object's base */
    uint32_t length;           /* mapped range in bytes; [offset, offset+length) is in-object */
    uint32_t direction_flags;  /* TO_DEVICE / FROM_DEVICE, checked against access rights */
    /* PHYSICAL address the device is programmed with: the object's physical base plus
     * offset.  Not a kernel VA and not a user VA, so it must not be dereferenced.  The
     * backing is physically contiguous over the mapped range, which is what makes a single
     * address sufficient. */
    uint64_t device_addr;
    /* Names this borrow mapping among every mapping the borrow has had: an unmap
     * through it ends only this one, never a later mapping of the same borrow.
     * 0 for an owner mapping. */
    uint32_t generation;
    uint8_t attached_via_borrow; /* 1 = borrow mapping, 0 = owner mapping */
    uint8_t active;              /* cleared by unmap; an inactive mapping is rejected */
} xfer_buffer_dma_mapping_t;

/**
 * Conventional size of a buffer kind in bytes, or 0 for unknown kinds. For
 * {@code BUFFER_KIND_FRAMEBUFFER} this is the hardware framebuffer's size and
 * therefore also its hard bound. For {@code BUFFER_KIND_TRANSFER} it is the
 * default chunk size callers use for bulk transfers, not the acquire bound: a
 * single TRANSFER object may be acquired larger than this, up to the
 * subsystem's own maximum.
 */
uint32_t xfer_buffer_size(uint32_t kind);

/**
 * Acquire or create a buffer object owned by a context. The resulting object's
 * {@code size_bytes} is at least {@code minimum_size}: a TRANSFER object is
 * rounded up to a page multiple, a FRAMEBUFFER object always spans the whole
 * hardware framebuffer.
 *
 * @return {@code WASMOS_ERR_NONE} on success. On failure, one of:
 *
 * <ul>
 * <li>{@code WASMOS_ERR_XFER_BUFFER_NULL_ARG} - {@code out_owner} is NULL.</li>
 * <li>{@code WASMOS_ERR_XFER_BUFFER_INVALID_KIND} - {@code kind} is neither
 *     {@code BUFFER_KIND_TRANSFER} nor {@code BUFFER_KIND_FRAMEBUFFER}.</li>
 * <li>{@code WASMOS_ERR_XFER_BUFFER_INVALID_CONTEXT} - {@code owner_context_id} is
 *     zero.</li>
 * <li>{@code WASMOS_ERR_XFER_BUFFER_INVALID_SIZE} - {@code minimum_size} is zero.</li>
 * <li>{@code WASMOS_ERR_XFER_BUFFER_CAPACITY_EXCEEDED} - {@code minimum_size} exceeds
 *     the kind's maximum: the hardware framebuffer's size for FRAMEBUFFER, the
 *     subsystem's per-object TRANSFER bound otherwise. That bound is larger than
 *     the size {@code xfer_buffer_size()} reports.</li>
 * <li>{@code WASMOS_ERR_XFER_BUFFER_NO_BACKING} - the kind has no capacity available
 *     or no physical backing could be obtained for the object.</li>
 * <li>{@code WASMOS_ERR_XFER_BUFFER_INTERNAL} - the object registry could not be
 *     initialized or a slot could not be allocated.</li>
 * </ul>
 */
int xfer_buffer_acquire(uint32_t kind, uint32_t owner_context_id, uint32_t minimum_size,
                        xfer_buffer_owner_t* out_owner);

/**
 * Retrieve the current owner binding for a buffer object as seen by one
 * context. Does not claim ownership and does not modify state.
 *
 * @return {@code WASMOS_ERR_NONE} on success. On failure, one of:
 *
 * <ul>
 * <li>{@code WASMOS_ERR_XFER_BUFFER_NULL_ARG} - {@code buffer} or {@code out_owner} is
 *     NULL.</li>
 * <li>{@code WASMOS_ERR_XFER_BUFFER_INVALID_CONTEXT} - {@code context_id} is zero.</li>
 * <li>{@code WASMOS_ERR_XFER_BUFFER_NOT_FOUND} - no such object exists (stale or
 *     destroyed descriptor, or mismatched kind).</li>
 * <li>{@code WASMOS_ERR_XFER_BUFFER_NOT_OWNER} - {@code context_id} is not the object's
 *     current owner.</li>
 * </ul>
 */
int xfer_buffer_get_owned(const xfer_buffer_t* buffer, uint32_t context_id,
                          xfer_buffer_owner_t* out_owner);

/**
 * Destroy an owned buffer object and free its backing. Only the current owner
 * may destroy it. Active borrows do not block the destroy: the owner holds the
 * lifecycle, so release cascade-revokes the object's whole borrow tree and
 * clears the DMA state attached to each revoked borrow. Borrowers are left
 * holding stale handles that subsequently fail with
 * {@code WASMOS_ERR_XFER_BUFFER_INACTIVE_BORROW}.
 *
 * @return {@code WASMOS_ERR_NONE} on success. On failure, one of:
 *
 * <ul>
 * <li>{@code WASMOS_ERR_XFER_BUFFER_NULL_ARG} - {@code owner} is NULL.</li>
 * <li>{@code WASMOS_ERR_XFER_BUFFER_NOT_FOUND} - the object does not exist (stale or
 *     already-destroyed binding).</li>
 * <li>{@code WASMOS_ERR_XFER_BUFFER_NOT_OWNER} - the binding does not match the
 *     object's current owner (for example a stale pre-transfer owner).</li>
 * <li>{@code WASMOS_ERR_XFER_BUFFER_DMA_MAPPED} - owner-side DMA is still mapped on the
 *     object; unmap it first. Only owner-side DMA blocks release.</li>
 * </ul>
 *
 * <p>A release revokes every borrow of the object and drops the owner's frame
 * reference. A borrow-side DMA mapping that is still live keeps its own frame
 * reference on the pages it covers until its mapper unmaps it, so those frames
 * are freed by that unmap, not by the release.
 */
int xfer_buffer_release_owned(const xfer_buffer_owner_t* owner);

/**
 * Transfer ownership of a buffer object to another context.
 *
 * @return {@code WASMOS_ERR_NONE} on success. On failure, one of:
 *
 * <ul>
 * <li>{@code WASMOS_ERR_XFER_BUFFER_NULL_ARG} - {@code current_owner} is NULL.</li>
 * <li>{@code WASMOS_ERR_XFER_BUFFER_NOT_FOUND} - the object does not exist (stale or
 *     destroyed binding, or mismatched kind).</li>
 * <li>{@code WASMOS_ERR_XFER_BUFFER_NOT_OWNER} - the binding does not match the
 *     object's current owner.</li>
 * <li>{@code WASMOS_ERR_XFER_BUFFER_INVALID_CONTEXT} - {@code new_owner_context_id} is
 *     zero.</li>
 * <li>{@code WASMOS_ERR_XFER_BUFFER_SAME_OWNER} - {@code new_owner_context_id} is
 *     already the current owner.</li>
 * <li>{@code WASMOS_ERR_XFER_BUFFER_KIND_NOT_TRANSFERABLE} - the object kind (for
 *     example {@code BUFFER_KIND_FRAMEBUFFER}) cannot change owners.</li>
 * <li>{@code WASMOS_ERR_XFER_BUFFER_ACTIVE_BORROWS} - the object still has active
 *     borrows; transfer is only allowed once all borrows are gone.</li>
 * </ul>
 */
int xfer_buffer_transfer_ownership(const xfer_buffer_owner_t* current_owner,
                                   uint32_t new_owner_context_id);

/**
 * Borrow a buffer object from its current owner. A borrower may hold multiple
 * simultaneous borrows to distinct objects, but at most one active borrow per
 * object.
 *
 * @return {@code WASMOS_ERR_NONE} on success. On failure, one of:
 *
 * <ul>
 * <li>{@code WASMOS_ERR_XFER_BUFFER_NULL_ARG} - {@code owner} or {@code out_borrow} is
 *     NULL.</li>
 * <li>{@code WASMOS_ERR_XFER_BUFFER_INVALID_CONTEXT} - {@code borrower_context_id} is
 *     zero.</li>
 * <li>{@code WASMOS_ERR_XFER_BUFFER_INVALID_FLAGS} - {@code flags} is empty or contains
 *     bits outside {@code BUFFER_BORROW_READ | BUFFER_BORROW_WRITE}.</li>
 * <li>{@code WASMOS_ERR_XFER_BUFFER_NOT_FOUND} - the object does not exist (stale or
 *     destroyed owner binding).</li>
 * <li>{@code WASMOS_ERR_XFER_BUFFER_NOT_OWNER} - the binding does not match the
 *     object's current owner.</li>
 * <li>{@code WASMOS_ERR_XFER_BUFFER_KIND_NOT_BORROWABLE} - a framebuffer object was
 *     borrowed by a context other than its owner (framebuffers are
 *     local-only).</li>
 * <li>{@code WASMOS_ERR_XFER_BUFFER_SELF_BORROW} - a transfer object's own owner tried
 *     to borrow it.</li>
 * <li>{@code WASMOS_ERR_XFER_BUFFER_ALREADY_BORROWED} - the borrower already holds an
 *     active borrow on this object.</li>
 * <li>{@code WASMOS_ERR_XFER_BUFFER_INTERNAL} - a borrow slot could not be
 *     allocated.</li>
 * </ul>
 */
int xfer_buffer_borrow(const xfer_buffer_owner_t* owner, uint32_t borrower_context_id,
                       uint32_t flags, xfer_buffer_borrow_t* out_borrow);

/**
 * Reborrow a buffer object from an existing active borrow. Downstream rights
 * may not exceed the upstream borrow's rights.
 *
 * @return {@code WASMOS_ERR_NONE} on success. On failure, one of:
 *
 * <ul>
 * <li>{@code WASMOS_ERR_XFER_BUFFER_NULL_ARG} - {@code upstream} or {@code out_borrow}
 *     is NULL.</li>
 * <li>{@code WASMOS_ERR_XFER_BUFFER_INVALID_CONTEXT} - {@code borrower_context_id} is
 *     zero.</li>
 * <li>{@code WASMOS_ERR_XFER_BUFFER_INVALID_FLAGS} - {@code flags} is empty or contains
 *     bits outside {@code BUFFER_BORROW_READ | BUFFER_BORROW_WRITE}.</li>
 * <li>{@code WASMOS_ERR_XFER_BUFFER_INACTIVE_BORROW} - the upstream borrow is inactive,
 *     stale, or forged.</li>
 * <li>{@code WASMOS_ERR_XFER_BUFFER_RIGHTS_AMPLIFICATION} - {@code flags} requests
 *     rights the upstream borrow does not hold.</li>
 * <li>{@code WASMOS_ERR_XFER_BUFFER_NOT_REBORROWABLE} - the upstream borrow's kind (for
 *     example {@code BUFFER_KIND_FRAMEBUFFER}) may not be reborrowed.</li>
 * <li>{@code WASMOS_ERR_XFER_BUFFER_NOT_FOUND} - the underlying object no longer
 *     exists.</li>
 * <li>{@code WASMOS_ERR_XFER_BUFFER_ALREADY_BORROWED} - the borrower already holds an
 *     active borrow on this object.</li>
 * <li>{@code WASMOS_ERR_XFER_BUFFER_INTERNAL} - a borrow slot could not be
 *     allocated.</li>
 * </ul>
 */
int xfer_buffer_reborrow(const xfer_buffer_borrow_t* upstream, uint32_t borrower_context_id,
                         uint32_t flags, xfer_buffer_borrow_t* out_borrow);

/**
 * Remove one active borrow handle. Cascade-revokes all downstream reborrows
 * derived from it. Does not destroy the buffer object.
 *
 * @return {@code WASMOS_ERR_NONE} on success. On failure, one of:
 *
 * <ul>
 * <li>{@code WASMOS_ERR_XFER_BUFFER_NULL_ARG} - {@code borrow} is NULL.</li>
 * <li>{@code WASMOS_ERR_XFER_BUFFER_INACTIVE_BORROW} - the handle is inactive, stale,
 *     forged, or was already cascade-revoked by an upstream unborrow.</li>
 * <li>{@code WASMOS_ERR_XFER_BUFFER_DMA_MAPPED} - this borrow, or a reborrow downstream
 *     of it, still has DMA mapped; its mapper unmaps it first.</li>
 * </ul>
 */
int xfer_buffer_unborrow(const xfer_buffer_borrow_t* borrow);

/**
 * Resolve a borrow binding for its grantor (owner-push). Authorizes the context
 * that created the borrow — its lender (the owner for a top-level borrow, or the
 * upstream borrower for a reborrow). Sibling of {@code xfer_buffer_get_borrowed}
 * (which authorizes the borrower, e.g. for DMA); feed the result to
 * {@code xfer_buffer_unborrow} so only the grantor may drop it.
 *
 * @return {@code WASMOS_ERR_NONE} on success. On failure, one of:
 * <ul>
 * <li>{@code WASMOS_ERR_XFER_BUFFER_NULL_ARG} - {@code out_borrow} is NULL.</li>
 * <li>{@code WASMOS_ERR_XFER_BUFFER_INVALID_CONTEXT} - {@code lender_context_id} is zero.</li>
 * <li>{@code WASMOS_ERR_XFER_BUFFER_INACTIVE_BORROW} - no active borrow has that id.</li>
 * <li>{@code WASMOS_ERR_XFER_BUFFER_NO_ACCESS} - the caller is not the borrow's lender.</li>
 * <li>{@code WASMOS_ERR_XFER_BUFFER_NOT_FOUND} - the underlying object no longer exists.</li>
 * </ul>
 */
int xfer_buffer_get_lent(uint32_t borrow_id, uint32_t lender_context_id,
                         xfer_buffer_borrow_t* out_borrow);

/**
 * Whether {@code borrower_context_id} holds a borrow on transfer object
 * {@code buffer_id} that {@code lender_context_id} granted, with at least
 * {@code requested_flags}. A server that is a grantee of many clients' buffers
 * asks this before acting on a buffer a client names, so one client cannot
 * name another's buffer and have the server read or write it on its behalf.
 * A borrower holds at most one borrow per object, so the answer is exact.
 * Owning the object is not holding a borrow on it. On success, a non-NULL
 * {@code out_borrow_id} receives that borrow's id, so a relay reborrows exactly
 * the grant it checked rather than one its client names.
 *
 * @return {@code WASMOS_ERR_NONE} when it does. Otherwise one of:
 * <ul>
 * <li>{@code WASMOS_ERR_XFER_BUFFER_INVALID_CONTEXT} - a context id is zero.</li>
 * <li>{@code WASMOS_ERR_XFER_BUFFER_INVALID_FLAGS} - {@code requested_flags} is
 *     empty or has bits other than READ and WRITE.</li>
 * <li>{@code WASMOS_ERR_XFER_BUFFER_NOT_FOUND} - no live transfer object has that id.</li>
 * <li>{@code WASMOS_ERR_XFER_BUFFER_NO_ACCESS} - the borrower holds no borrow on it.</li>
 * <li>{@code WASMOS_ERR_XFER_BUFFER_NOT_LENDER} - its borrow was granted by
 *     another context.</li>
 * <li>{@code WASMOS_ERR_XFER_BUFFER_INSUFFICIENT_RIGHTS} - its borrow lacks a
 *     requested right.</li>
 * </ul>
 */
int xfer_buffer_check_lent(uint32_t buffer_id, uint32_t borrower_context_id,
                           uint32_t lender_context_id, uint32_t requested_flags,
                           uint32_t* out_borrow_id);

/**
 * Whether a context currently holds at least the requested access rights to a
 * specific buffer object. The owner satisfies any valid request; borrowers
 * satisfy only their granted rights.
 *
 * @return 1 when access is currently allowed; 0 otherwise.
 */
int xfer_buffer_can_access(const xfer_buffer_t* buffer, uint32_t accessor_context_id,
                           uint32_t requested_flags);

/**
 * Validate the byte range of an `xfer_buffer_read` / `xfer_buffer_write` copy
 * against a buffer of `size_bytes` (`abi/hostcalls.yaml`). `offset` and `len`
 * are the guest's i32 arguments: WARP receives them as raw 32-bit words and
 * reinterprets them as int32_t. The bound is computed
 * in 64 bits, so no offset can wrap it.
 *
 * @return WASMOS_ERR_NONE when [offset, offset + len) lies within the buffer;
 *         WASMOS_ERR_XFER_BUFFER_INVALID_SIZE for a negative `len`;
 *         WASMOS_ERR_XFER_BUFFER_RANGE for a negative `offset` or a range that
 *         ends past `size_bytes`. A zero `len` passes for any offset up to and
 *         including `size_bytes`; callers return before copying nothing.
 */
int xfer_buffer_check_copy_range(int32_t offset, int32_t len, uint64_t size_bytes);

/**
 * Resolves the kernel side of a transfer-buffer copy: a kernel pointer to the
 * `len` bytes the copy reads from or writes to, or NULL when the caller cannot
 * provide them. Called at most once per copy, with no registry lock held, and
 * only after the copy is authorized: `len` is then within the object's size.
 */
typedef void* (*xfer_buffer_copy_resolve_t)(void* arg, uint32_t len);

/**
 * Copy `len` bytes of TRANSFER object `buffer_id`, from `offset`, to the kernel
 * side `resolve_dst(arg, len)` names: the body of the `xfer_buffer_read` host
 * call (`abi/hostcalls.yaml`). `context_id` must own the object or hold a
 * borrow on it with BUFFER_BORROW_READ. `offset` and `len` are the guest's i32
 * arguments, bounded by {@code xfer_buffer_check_copy_range}.
 *
 * <p>The kernel side is resolved only for an authorized, non-empty copy, so a
 * refused call never touches it (a guest range is not committed by a call that
 * fails). The copy then holds one frame reference on every page of the object
 * the range touches, taken together with a second authority check under the
 * registry lock and dropped when the copy ends. An owner that releases the
 * object, or exits, during the copy therefore frees those frames only at that
 * drop, and the copy never reaches a frame the allocator handed out again. The
 * copy itself runs with no registry lock held, so the kernel side may be a
 * guest's linear memory, whose access can take a page fault. Copying between
 * two aliases of the same frames (the kernel side being a guest window of this
 * object) leaves the bytes in the overlap unspecified; only the caller's own
 * data is affected.
 *
 * @return {@code WASMOS_ERR_NONE}, also for a zero `len` (nothing is
 *     resolved). On failure, one of {@code NULL_ARG} (no `resolve_dst`),
 *     {@code INVALID_CONTEXT} (context 0), {@code NOT_FOUND} (no live TRANSFER
 *     object with that id), {@code NO_ACCESS} (neither the owner nor a
 *     borrower with the right), {@code INVALID_SIZE} / {@code RANGE} (the
 *     range, as {@code xfer_buffer_check_copy_range}), {@code NO_BACKING},
 *     {@code RANGE} (`resolve_dst` answered NULL), one of the codes above
 *     again for an authority that ended while the kernel side was resolved, or
 *     {@code FRAME_REFS} (a page cannot take a reference: its count is
 *     saturated, #939, or it is quarantined); nothing is copied and no
 *     reference is kept.
 */
int xfer_buffer_copy_out(uint32_t buffer_id, uint32_t context_id, int32_t offset, int32_t len,
                         xfer_buffer_copy_resolve_t resolve_dst, void* arg);

/**
 * Copy `len` bytes from the kernel side `resolve_src(arg, len)` names into
 * TRANSFER object `buffer_id` at `offset`: the body of the `xfer_buffer_write`
 * host call. As {@code xfer_buffer_copy_out} in the other direction; the right
 * checked is BUFFER_BORROW_WRITE, and the kernel side is only read.
 */
int xfer_buffer_copy_in(uint32_t buffer_id, uint32_t context_id, int32_t offset, int32_t len,
                        xfer_buffer_copy_resolve_t resolve_src, void* arg);

/**
 * Whether an accessor and an owner both currently resolve to the same
 * underlying buffer object (identity is preserved across borrow/reborrow).
 *
 * @return 1 when both resolve to the same object; 0 otherwise.
 */
int xfer_buffer_same_object(const xfer_buffer_t* buffer, uint32_t accessor_context_id,
                            uint32_t owner_context_id);

/**
 * Attach DMA state to one owned buffer object (owner-initiated). The owner has
 * implicit read/write rights, so any nonzero direction is permitted.
 *
 * @return {@code WASMOS_ERR_NONE} on success. On failure, one of:
 *
 * <ul>
 * <li>{@code WASMOS_ERR_XFER_BUFFER_NULL_ARG} - {@code owner} or {@code out_mapping} is
 *     NULL.</li>
 * <li>{@code WASMOS_ERR_XFER_BUFFER_NOT_FOUND} - the object does not exist (stale or
 *     destroyed owner binding).</li>
 * <li>{@code WASMOS_ERR_XFER_BUFFER_NOT_OWNER} - the binding does not match the
 *     object's current owner.</li>
 * <li>{@code WASMOS_ERR_XFER_BUFFER_RANGE} - {@code length} is zero or the
 *     {@code [offset, offset+length)} range falls outside the object.</li>
 * <li>{@code WASMOS_ERR_XFER_BUFFER_DIRECTION} - {@code direction_flags} is zero.</li>
 * <li>{@code WASMOS_ERR_XFER_BUFFER_DMA_ACTIVE} - the object already has an active
 *     owner-side DMA mapping.</li>
 * </ul>
 */
int xfer_buffer_dma_map_owned(const xfer_buffer_owner_t* owner, uint32_t offset, uint32_t length,
                              uint32_t direction_flags, xfer_buffer_dma_mapping_t* out_mapping);

/**
 * Attach DMA state to one active borrow (borrower-initiated). Direction
 * requirements are derived from the borrow's rights: {@code TO_DEVICE} requires
 * read, {@code FROM_DEVICE} requires write, bidirectional requires both.
 *
 * <p>The mapping takes one frame reference on every page of a TRANSFER object
 * that {@code [offset, offset+length)} touches, and holds it until the mapping
 * is unmapped ({@code xfer_buffer_dma_unmap}, {@code xfer_buffer_dma_unmap_borrow})
 * or released with its mapper's context ({@code xfer_buffer_dma_release_context}).
 * Revoking the borrow -- a release, an owner's or lender's context teardown --
 * ends the borrow's access but not the mapping: the device address stays backed
 * by allocated frames until then.
 *
 * @return {@code WASMOS_ERR_NONE} on success. On failure, one of:
 *
 * <ul>
 * <li>{@code WASMOS_ERR_XFER_BUFFER_NULL_ARG} - {@code borrow} or {@code out_mapping}
 *     is NULL.</li>
 * <li>{@code WASMOS_ERR_XFER_BUFFER_INACTIVE_BORROW} - the borrow handle is inactive,
 *     stale, or forged.</li>
 * <li>{@code WASMOS_ERR_XFER_BUFFER_NOT_FOUND} - the underlying object no longer
 *     exists.</li>
 * <li>{@code WASMOS_ERR_XFER_BUFFER_RANGE} - {@code length} is zero or the
 *     {@code [offset, offset+length)} range falls outside the object.</li>
 * <li>{@code WASMOS_ERR_XFER_BUFFER_DIRECTION} - {@code direction_flags} is zero or
 *     requests a direction the borrow's rights do not permit.</li>
 * <li>{@code WASMOS_ERR_XFER_BUFFER_DMA_ACTIVE} - this borrow already has an active DMA
 *     mapping.</li>
 * <li>{@code WASMOS_ERR_XFER_BUFFER_FRAME_REFS} - a frame in the range cannot take
 *     the mapping's reference (count saturated, or quarantined); no reference is
 *     kept and nothing is mapped.</li>
 * </ul>
 */
int xfer_buffer_dma_map_borrow(const xfer_buffer_borrow_t* borrow, uint32_t offset, uint32_t length,
                               uint32_t direction_flags, xfer_buffer_dma_mapping_t* out_mapping);

/**
 * Synchronize a subrange of an active DMA mapping. {@code offset} and
 * {@code length} are relative to the mapped range, not the whole object.
 *
 * @return {@code WASMOS_ERR_NONE} on success. On failure, one of:
 *
 * <ul>
 * <li>{@code WASMOS_ERR_XFER_BUFFER_NULL_ARG} - {@code mapping} is NULL.</li>
 * <li>{@code WASMOS_ERR_XFER_BUFFER_INACTIVE_MAPPING} - the mapping is not active (for
 *     example already unmapped).</li>
 * <li>{@code WASMOS_ERR_XFER_BUFFER_RANGE} - {@code length} is zero or the subrange
 *     falls outside the mapped range.</li>
 * </ul>
 */
int xfer_buffer_dma_sync(const xfer_buffer_dma_mapping_t* mapping, uint32_t offset,
                         uint32_t length);

/**
 * Remove DMA state from one active mapping. Never destroys the object and never
 * by itself drops the underlying borrow. On success the mapping is marked
 * inactive, so a second unmap of the same mapping is rejected. A borrow-side
 * mapping is found whether or not its borrow was revoked since; its frame
 * reference is dropped, which frees frames whose owner already let go.
 *
 * @return {@code WASMOS_ERR_NONE} on success. On failure, one of:
 *
 * <ul>
 * <li>{@code WASMOS_ERR_XFER_BUFFER_NULL_ARG} - {@code mapping} is NULL.</li>
 * <li>{@code WASMOS_ERR_XFER_BUFFER_INACTIVE_MAPPING} - the mapping is not active (for
 *     example already unmapped, also when the borrow has been mapped again since),
 *     or it was stranded by its mapper's teardown.</li>
 * </ul>
 */
int xfer_buffer_dma_unmap(xfer_buffer_dma_mapping_t* mapping);

/**
 * The mapper's unmap of the DMA mapping on {@code borrow_id}, authorized by
 * {@code context_id} being that borrow's borrower. Unlike
 * {@code xfer_buffer_get_borrowed}, it resolves a borrow that a release or a
 * lender's teardown revoked while the mapping was live: the mapping is the
 * mapper's to end (docs/architecture/12-dma-transfers.md). Drops the mapping's
 * frame reference.
 *
 * @return {@code WASMOS_ERR_NONE} on success. On failure, one of:
 *
 * <ul>
 * <li>{@code WASMOS_ERR_XFER_BUFFER_INVALID_CONTEXT} - {@code context_id} is zero.</li>
 * <li>{@code WASMOS_ERR_XFER_BUFFER_INACTIVE_BORROW} - no active borrow and no live
 *     mapping has that id.</li>
 * <li>{@code WASMOS_ERR_XFER_BUFFER_NO_ACCESS} - the caller is not that borrow's
 *     borrower.</li>
 * <li>{@code WASMOS_ERR_XFER_BUFFER_INACTIVE_MAPPING} - the borrow has no live mapping,
 *     or its mapping was stranded.</li>
 * </ul>
 */
int xfer_buffer_dma_unmap_borrow(uint32_t borrow_id, uint32_t context_id);

/**
 * Ends every borrow-side DMA mapping {@code context_id} holds as mapper and drops
 * their frame references. Only for a dying context whose device can no longer
 * master: the reap path calls it after {@code pci_quiesce_context} reported the
 * context's function quiesced, and before {@code xfer_buffer_drop_context}.
 */
void xfer_buffer_dma_release_context(uint32_t context_id);

/**
 * Frame references, in pages summed over mappings, that borrow-side DMA mappings
 * hold after their object's owner released it or exited, plus those of mappings
 * stranded by a mapper that died with no quiesced device. Rises when an owner
 * lets go under a live mapping or a mapping is stranded; falls at the unmap that
 * drops the reference. Stranded pages never fall.
 */
uint64_t xfer_buffer_dma_orphaned_pages(void);

/**
 * Tear down all xfer-buffer state rooted in one context: destroys owner
 * bindings owned by it, and cascade-revokes borrows it issued or holds
 * (including downstream reborrows). A borrow-side DMA mapping on a revoked
 * borrow outlives the revocation with its frame reference, so frames a device
 * may still write are never freed here. A mapping the context itself still
 * holds as mapper -- one {@code xfer_buffer_dma_release_context} did not end --
 * is stranded: no context can unmap it, and its frames stay allocated.
 */
void xfer_buffer_drop_context(uint32_t context_id);

/**
 * Backing of an object a CPU mapping covers, as reported by
 * {@code xfer_buffer_cpu_pin}.
 */
typedef struct {
    uint64_t phys_base;  /* physical base of the object's contiguous backing */
    uint32_t size_bytes; /* the object's size; the pin covers its whole pages */
    uint32_t rights;     /* BUFFER_BORROW_READ|WRITE the mapping may exercise */
    /* Ownership epoch the mapping was authorized in; an owner mapping passes it
     * back to xfer_buffer_cpu_authorized. A transfer away and back ends it. */
    uint32_t owner_epoch;
} xfer_buffer_cpu_window_t;

/**
 * Authorize a CPU mapping of a TRANSFER object for {@code context_id} and take
 * one frame reference on every page of its backing, in one step under the
 * registry lock, so the frames cannot be freed between the check and the
 * mapping. {@code borrow_id} 0 maps as the OWNER (the context must own the
 * object; rights are READ|WRITE); otherwise it names a borrow the context
 * holds as BORROWER on that object, and the borrow's rights are reported.
 *
 * <p>The caller drops the reference with {@code pfa_free_pages(phys_base,
 * pages)} once no page table names the frames any more. A mapping must also
 * be detached when it loses its authority: see
 * {@code xfer_buffer_set_revoke_hook}.
 *
 * @return {@code WASMOS_ERR_NONE} and {@code *out} filled. On failure, one of
 *     {@code NULL_ARG}, {@code NOT_FOUND} (no such object), {@code INVALID_KIND}
 *     (not TRANSFER), {@code NO_BACKING}, {@code NOT_OWNER} (owner mapping by a
 *     non-owner) or {@code INACTIVE_BORROW} (the borrow is not active, is not
 *     held by the context, or is over another object).
 */
int xfer_buffer_cpu_pin(uint32_t buffer_id, uint32_t borrow_id, uint32_t context_id,
                        xfer_buffer_cpu_window_t* out);

/**
 * Whether a CPU mapping taken by {@code xfer_buffer_cpu_pin} with the same
 * arguments is still authorized: 1 if the object is alive and owned by the
 * context in the ownership epoch the pin reported (owner mapping;
 * {@code owner_epoch} is ignored for a borrow mapping), or the borrow is still
 * active and held by it (borrow mapping); 0 otherwise. Ids are never reused and
 * epochs only grow, so 0 is permanent.
 */
int xfer_buffer_cpu_authorized(uint32_t buffer_id, uint32_t borrow_id, uint32_t owner_epoch,
                               uint32_t context_id);

/**
 * Called after a CPU mapping may have lost its authority: after a release
 * (its {@code buffer_id}), an ownership transfer ({@code buffer_id}), an
 * unborrow (the borrow's {@code buffer_id}) and a context teardown (0, which
 * stands for every object). It runs after the registry lock is dropped, from
 * the context that made the call, and must detach every CPU mapping of the
 * object for which {@code xfer_buffer_cpu_authorized} now answers 0 before it
 * returns. The frames stay valid until then because each mapping holds its
 * own reference.
 */
typedef void (*xfer_buffer_revoke_hook_t)(uint32_t buffer_id);

/**
 * Install the revoke hook. One hook; a later call replaces it, NULL removes it.
 * Set once during kernel bring-up, before any process maps a buffer.
 */
void xfer_buffer_set_revoke_hook(xfer_buffer_revoke_hook_t hook);

/**
 * Physical base address of a buffer object's backing, or 0 if the object does
 * not exist. Takes no frame reference: a release or an owner exit frees the
 * backing at once, so a caller reaches the frames afterwards only while
 * nothing can end the object (it owns it and no other thread of its context
 * releases it), or through a pin -- {@code xfer_buffer_cpu_pin}, a DMA
 * mapping, or the copies {@code xfer_buffer_copy_out} /
 * {@code xfer_buffer_copy_in}.
 */
uint64_t xfer_buffer_object_phys(const xfer_buffer_t* buffer);

/**
 * Resolve a bare {@code buffer_id} (as carried across the syscall/IPC boundary)
 * to its full descriptor, but only for a context that may actually touch it.
 *
 * <p>Userspace names buffers by their integer {@code buffer_id}. A syscall
 * handler passes the caller's {@code context_id} so this both recovers the
 * {@code kind}/{@code size_bytes} needed to bounds-check and enforces that the
 * caller is the object's owner or an active borrower. The specific right for an
 * operation is still checked with {@code xfer_buffer_can_access}.
 *
 * @return {@code WASMOS_ERR_NONE} on success. On failure, one of:
 *
 * <ul>
 * <li>{@code WASMOS_ERR_XFER_BUFFER_NULL_ARG} - {@code out} is NULL.</li>
 * <li>{@code WASMOS_ERR_XFER_BUFFER_INVALID_CONTEXT} - {@code context_id} is zero.</li>
 * <li>{@code WASMOS_ERR_XFER_BUFFER_NOT_FOUND} - no live object has that id and
 *     kind.</li>
 * <li>{@code WASMOS_ERR_XFER_BUFFER_NO_ACCESS} - the object exists but the context is
 *     neither its owner nor an active borrower.</li>
 * </ul>
 */
int xfer_buffer_describe(uint32_t buffer_id, uint32_t kind, uint32_t context_id,
                         xfer_buffer_t* out);

/**
 * Materialize the borrow binding a context holds, from its {@code borrow_id},
 * together with that borrow's active DMA mapping if any.
 *
 * <p>Symmetric to {@code xfer_buffer_get_owned}: userspace holds the
 * {@code borrow_id} (like a file descriptor) and passes it back, so a stateless
 * syscall handler recovers the {@code xfer_buffer_borrow_t} (to feed
 * {@code xfer_buffer_unborrow} / {@code xfer_buffer_dma_map_borrow}) and, via
 * {@code out_mapping}, the {@code xfer_buffer_dma_mapping_t} needed to feed
 * {@code xfer_buffer_dma_sync} / {@code xfer_buffer_dma_unmap}.
 *
 * <p>{@code out_mapping} may be NULL. When non-NULL it is filled with the
 * borrow's active mapping ({@code active == 1}) if DMA is attached, otherwise
 * it is cleared to {@code active == 0}.
 *
 * @return {@code WASMOS_ERR_NONE} on success. On failure, one of:
 *
 * <ul>
 * <li>{@code WASMOS_ERR_XFER_BUFFER_NULL_ARG} - {@code out_borrow} is NULL.</li>
 * <li>{@code WASMOS_ERR_XFER_BUFFER_INVALID_CONTEXT} - {@code context_id} is zero.</li>
 * <li>{@code WASMOS_ERR_XFER_BUFFER_INACTIVE_BORROW} - no active borrow has that id.</li>
 * <li>{@code WASMOS_ERR_XFER_BUFFER_NO_ACCESS} - the caller is not that borrow's
 *     borrower.</li>
 * <li>{@code WASMOS_ERR_XFER_BUFFER_NOT_FOUND} - the underlying object no longer
 *     exists.</li>
 * </ul>
 */
int xfer_buffer_get_borrowed(uint32_t borrow_id, uint32_t context_id,
                             xfer_buffer_borrow_t* out_borrow,
                             xfer_buffer_dma_mapping_t* out_mapping);

/**
 * Size of the object behind a borrow the context holds as BORROWER, keyed by
 * the borrow, mapped or not. A completion-channel service checks a ring's
 * object against the size the open descriptor states before it maps it
 * (docs/architecture/33-completion-ports.md, "Validation").
 *
 * @return {@code WASMOS_ERR_NONE} with {@code *out_size} set. On failure, one of:
 * <ul>
 * <li>{@code WASMOS_ERR_XFER_BUFFER_NULL_ARG} - {@code out_size} is NULL.</li>
 * <li>{@code WASMOS_ERR_XFER_BUFFER_INVALID_CONTEXT} - {@code context_id} is zero.</li>
 * <li>{@code WASMOS_ERR_XFER_BUFFER_INACTIVE_BORROW} - no active borrow has that id,
 *     the context is not its borrower, or its object is gone.</li>
 * </ul>
 */
int xfer_buffer_borrow_size(uint32_t borrow_id, uint32_t context_id, uint32_t* out_size);

/**
 * The owner-side borrow with {@code BUFFER_BORROW_OFFER}: lend owned TRANSFER
 * object {@code buffer_id} to the context that owns {@code grantee_endpoint} with
 * {@code flags} (READ | WRITE, the OFFER bit stripped or not), and post the
 * owed WASMOS_IPC_BORROW_OFFER notice to that endpoint: arg0 the buffer id,
 * arg1 the grantee's borrow id, arg2 {@code lender_context}, arg3 the rights.
 * The one function the borrow host call, the native hook and the ring-3 system
 * call reach for an OFFER borrow.
 *
 * <p>In order, with no lock held across steps: reserve the notice and the
 * lender's context watch (ipc_offer_reserve), borrow under the registry lock,
 * then post the notice. Nothing IPC runs under the registry lock, so there is
 * no xfer->IPC lock edge (docs/LOCK_HIERARCHY.md). A borrow that fails cancels
 * the reservation.
 *
 * @return {@code WASMOS_ERR_NONE} with {@code *out_borrow_id} set. On failure,
 *     nothing is created and one of:
 * <ul>
 * <li>{@code WASMOS_ERR_XFER_BUFFER_NULL_ARG} - {@code out_borrow_id} is NULL.</li>
 * <li>{@code WASMOS_ERR_XFER_BUFFER_INVALID_CONTEXT} - {@code lender_context} is zero.</li>
 * <li>{@code WASMOS_ERR_XFER_BUFFER_INVALID_FLAGS} - no right, or a bit other than
 *     READ, WRITE and OFFER.</li>
 * <li>{@code WASMOS_ERR_XFER_BUFFER_OFFER_TARGET} - the grantee is not a live
 *     MESSAGE endpoint: a notification endpoint, or one that is gone.</li>
 * <li>{@code WASMOS_FULL} - {@code IPC_OFFERS_OWED_MAX} of the lender's offers to
 *     that endpoint have not been received.</li>
 * <li>{@code WASMOS_NOMEM} - the notice or the watch cannot be allocated.</li>
 * <li>{@code WASMOS_NOENT} - the lender owns no endpoint (its end is under way),
 *     so the watch would never be delivered.</li>
 * <li>any code of {@code xfer_buffer_get_owned} or {@code xfer_buffer_borrow}.</li>
 * </ul>
 */
int xfer_buffer_borrow_offer(uint32_t lender_context, uint32_t grantee_endpoint, uint32_t buffer_id,
                             uint32_t flags, uint32_t* out_borrow_id);

#ifdef __cplusplus
}
#endif

#endif