#ifndef WASMOS_NATIVE_DRIVER_H
#define WASMOS_NATIVE_DRIVER_H

/*
 * Self-contained ABI header shared between the kernel loader and native drivers.
 * Only depends on <stdint.h> so it compiles in freestanding driver builds.
 *
 * Struct layouts must match framebuffer_info_t and ipc_message_t in the kernel.
 * native_driver.c enforces this with _Static_assert.
 */

#include <stdint.h>
#include "wasmos_spawn_info.h"

/* Mirror of the kernel's framebuffer_info_t, filled by api->framebuffer_info().
 * `framebuffer_base` is a PHYSICAL address, not something a driver may
 * dereference; `framebuffer_stride` is in PIXELS per scanline, not bytes, and
 * may exceed the width (padded scanlines). `framebuffer_gop_pixel_format` is the
 * UEFI GOP format enum the bootloader recorded. */
typedef struct {
    uint64_t framebuffer_base;
    uint64_t framebuffer_size;
    uint32_t framebuffer_width;
    uint32_t framebuffer_height;
    uint32_t framebuffer_stride;
    uint32_t framebuffer_gop_pixel_format;
} nd_framebuffer_info_t;

/* Mirror of the kernel's ipc_message_t — the whole IPC payload, four argument
 * words plus routing. `source` and `destination` are context ids, not pids.
 * The kernel fills `source` on delivery, so a value a sender writes there is not
 * what the receiver sees. Per-opcode meaning of arg0..arg3 comes from
 * abi/opcodes.yaml, and is only defined together with the endpoint the message
 * was sent to (see wasmos_driver_abi.h on range reuse). */
typedef struct {
    uint32_t type;
    uint32_t source;
    uint32_t destination;
    uint32_t request_id;
    uint32_t arg0;
    uint32_t arg1;
    uint32_t arg2;
    uint32_t arg3;
} nd_ipc_message_t;

/*
 * API function table passed to every native driver's initialize(). For an
 * image the ring-0 loader runs, the kernel builds it and every pointer resolves
 * to shared higher-half kernel code. For a ring-3 image (native_abi
 * WASMOS_NATIVE_SYSCALL_ABI_TAG) the libsys_native start file
 * (src/libsys/native/native_start.c) builds it in the image's own data and
 * every entry is a system call; the pointers it returns are user addresses.
 * The contracts below hold for both.
 */
typedef struct wasmos_driver_api {
    /* Console. console_write sends `len` bytes, under a lock, to the caller's
     * controlling text slot or, for a process without one (every driver and
     * service), to the kernel log.  Returns 0 on success or WASMOS_INVAL for a
     * NULL pointer or len <= 0; the buffer is
     * borrowed for the duration of the call and need not be NUL-terminated.
     * Output is NOT binary-safe: it is re-emitted as a C string, so an embedded
     * NUL truncates the rest of that chunk.
     *
     * console_read is a NON-blocking drain of the serial input queue: it returns
     * the number of bytes stored (0 when nothing is queued, never more than
     * `len`), or -1 for a NULL pointer or len <= 0. The vt owns serial RX, so a
     * driver reading here competes with it for the same bytes. */
    int (*console_write)(const char* ptr, int len);
    int (*console_read)(char* ptr, int len);

    /* Framebuffer. Both return 0 on success, else a negative packed
     * abi/errors.yaml code: WASMOS_ERR_FRAMEBUFFER_NOT_PRESENT when the machine
     * booted without a usable GOP framebuffer, WASMOS_INVAL for a NULL `out` or
     * for x/y outside the reported width/height. framebuffer_pixel writes one
     * pixel through the kernel's own mapping and is a per-call round trip, so a
     * driver painting a region acquires a FRAMEBUFFER transfer buffer (see
     * xfer_buffer_acquire below) instead of looping on it. */
    int (*framebuffer_info)(nd_framebuffer_info_t* out);
    int (*framebuffer_pixel)(uint32_t x, uint32_t y, uint32_t color);

    /* I/O ports. The reads report the value through `out` and the outcome
     * through the return, because 0xFF and 0xFFFF are what an absent device
     * reads back: returning them for a refused read would make a denied
     * io.port capability indistinguishable from missing hardware. The writes
     * report their outcome for the same reason -- a refused write reported as a
     * silent no-op is indistinguishable from a completed one.
     *
     * All four return 0 on success, else a negative packed abi/errors.yaml code:
     * WASMOS_ERR_IO_NOT_AUTHORIZED when the calling process's policy does not
     * grant that port, WASMOS_ERR_KERNEL_NO_CALLER when there is no current
     * process, WASMOS_ERR_KERNEL_BAD_POINTER for a NULL `out`. `port` is an
     * ABSOLUTE port number: the region-relative offsets a driver's manifest
     * grants are resolved by the driver before it calls in here. */
    int (*io_in8)(uint16_t port, uint8_t* out);
    int (*io_in16)(uint16_t port, uint16_t* out);
    int (*io_out8)(uint16_t port, uint8_t val);
    int (*io_out16)(uint16_t port, uint16_t val);

    /* IPC. All three are non-blocking; park with ipc_wait / ipc_select_wait.
     *  - ipc_create_endpoint: a fresh message endpoint owned by the calling
     *    process, or IPC_ENDPOINT_NONE (0xFFFFFFFF) on failure. Compare against
     *    that sentinel, not against 0 -- endpoint 0 is a legitimate id.
     *  - ipc_send: enqueue a COPY of *message on `endpoint`. The message is
     *    borrowed for the call. Returns IPC_OK (0), or a negative IPC_ERR_*:
     *    IPC_ERR_FULL (-3) when the destination queue is full, which is ordinary
     *    backpressure a driver retries rather than a fatal error.
     *  - ipc_recv: dequeue one message into *out_message. Returns IPC_OK (0)
     *    with the message filled, IPC_EMPTY (1) when nothing is queued -- a
     *    POSITIVE non-error result, so testing `!= 0` treats an empty queue as a
     *    failure -- or a negative IPC_ERR_*. Only the endpoint's owner may
     *    receive from it. */
    uint32_t (*ipc_create_endpoint)(void);
    int (*ipc_send)(uint32_t sender_context_id, uint32_t endpoint, const nd_ipc_message_t* message);
    int (*ipc_recv)(uint32_t receiver_context_id, uint32_t endpoint, nd_ipc_message_t* out_message);

    /* Scheduler.
     *  - sched_yield: reschedule, leaving the caller runnable; it returns once
     *    picked again. This is NOT a way to wait for work -- a poll loop built
     *    on it pegs a core; block on ipc_wait / ipc_select_wait instead.
     *  - sched_ticks: monotonic timer ticks since boot (wraps at 2^32).
     *  - sched_current_pid / thread_current_tid: the running process/thread.
     *  - mutex_try_lock: acquire the futex-style mutex at `mutex_addr` (an
     *    address in the CALLING process's own address space) for the current
     *    thread. Returns 0 when acquired or already held recursively, 1 when
     *    another thread holds it (try, so it never blocks), -1 when there is no
     *    current process. mutex_unlock returns 0, or -1 in that same case. */
    void (*sched_yield)(void);
    uint32_t (*sched_ticks)(void);
    uint32_t (*sched_current_pid)(void);
    uint32_t (*thread_current_tid)(void);
    int (*mutex_try_lock)(uint64_t mutex_addr);
    int (*mutex_unlock)(uint64_t mutex_addr);

    /* Process. proc_exit records `code` as the exit status and yields as
     * EXITED -- it does NOT return, so nothing after a call to it runs.
     * proc_notify_ready tells the process manager this driver finished bring-up;
     * a spawner ready-gating on a driver/service stays blocked until it lands,
     * so it must be called exactly once, after the driver can serve requests. */
    /* TODO(#718): the table has no exit-with-reason entry, so a native driver
     * whose device is gone cannot end with PROC_EXIT_REASON_DEVICE_GONE
     * (docs/architecture/43-device-lifecycle.md); only its parent's kill can
     * record it. */
    void (*proc_exit)(int code);
    void (*proc_notify_ready)(void);

    /* Kernel log — the kernel's kmsg ring (kernel log only, LF line ends,
     * newest 64 KiB).  early_log_size() returns bytes retained.  early_log_copy()
     * copies len bytes starting at logical offset into dst.
     * Both are read-only; the ring is never flushed after handoff. */
    uint32_t (*early_log_size)(void);
    void (*early_log_copy)(uint8_t* dst, uint32_t offset, uint32_t len);

    /* Endpoint owner/context lookup for request attribution. Returns IPC_OK (0)
     * with *out_owner_context_id set, or a negative IPC_ERR_* (IPC_ERR_NOENT for
     * an endpoint that does not exist). A driver needs this to turn the
     * `grantee_endpoint` a client named into the context that must receive a
     * borrow, and to attribute an incoming request to a context. */
    int (*ipc_endpoint_owner)(uint32_t endpoint, uint32_t* out_owner_context_id);

    /* Publish framebuffer control endpoint for VT/control-plane clients. The
     * process manager records `endpoint` as the machine's framebuffer control
     * plane, so a later publisher displaces the earlier one. `context_id` is
     * ignored. Returns 0, or -1 when `endpoint` is IPC_ENDPOINT_NONE. */
    int (*console_register_fb)(uint32_t context_id, uint32_t endpoint);

    /* ABI contract for strict kernel/driver compatibility checks. A driver
     * verifies abi_magic == WASMOS_NATIVE_ABI_MAGIC and
     * abi_version == WASMOS_NATIVE_ABI_VERSION before touching any other field,
     * because a mismatched table means the function pointers below are at
     * different offsets than this header describes.
     *
     * The version constant is what makes the rest of this table changeable: any
     * edit that moves an existing field, changes a signature, or changes a
     * documented contract obliges a WASMOS_NATIVE_ABI_VERSION bump AND a rebuild
     * of every native driver, since drivers are separately linked ELF objects
     * that only see this struct through the pointer they are handed. Purely
     * APPENDING a hook at the end preserves the layout every older driver reads,
     * but still needs the bump so a new driver can refuse an old kernel that
     * would leave the new slot uninitialised. */
    uint32_t abi_magic;
    uint32_t abi_version;

    /* ABI extension hooks (append-only to preserve legacy layout). */

    /* Startup contract (v7). Fills *out with this process's wasmos_spawn_info_t
     * header and copies the argument list (each argument NUL-terminated) into
     * args_buf: the whole arguments args_cap holds, zero-filled after. The native equivalent of the
     * WASM wasmos_spawn_info_buffer() hostcall; the kernel copies directly (trusted code, no buffer
     * mapping). Returns 0 on success, negative if there is no spawn-info for this process. */
    int (*spawn_info)(wasmos_spawn_info_t* out, char* args_buf, uint32_t args_cap);

    /* Transfer-buffer object API (v8) — the native equivalent of the WASM
     * xfer_buffer_* hostcalls, under the owner-push capability model. Native
     * drivers access buffer bytes through a mapping (not read/write hostcalls),
     * so acquire returns a mapped pointer.
     *
     *  - xfer_buffer_acquire: own a new object of `kind` (ND_BUFFER_KIND_*) sized
     *    `size` bytes, map it read/write into the driver's address space, and
     *    return the mapped pointer (NULL on failure). *out_buffer_id receives the
     *    object's buffer_id for use on the IPC wire. The framebuffer is just an
     *    owned object of kind=FRAMEBUFFER (backed by the hardware framebuffer);
     *    it is acquired, never borrowed.
     *  - xfer_buffer_borrow: OWNER grants the context that owns `grantee_endpoint`
     *    `flags` (ND_BUFFER_BORROW_*) rights over `buffer_id`. Returns the
     *    grantee's borrow_id (>0) to ship on the wire, or a negative status.
     *  - xfer_buffer_unborrow: the grantor revokes a borrow it created (cascades
     *    downstream). Returns 0 on success.
     *  - xfer_buffer_release: the owner destroys `buffer_id`, unmapping it and
     *    cascade-revoking every borrow of it. Returns 0 on success. */
    void* (*xfer_buffer_acquire)(uint32_t kind, uint32_t size, uint32_t* out_buffer_id);
    /* Map a transfer buffer granted to this native service. `buffer_id` and
     * `borrow_id` must describe the same active grant; access permissions come
     * from that grant. Unmap it with xfer_buffer_unmap_borrowed when finished.
     * Returns the mapped pointer, or NULL when the pair does not name a live
     * grant to this context or this context already maps that borrow: a borrow
     * is mapped at most once at a time, since unmap_borrowed names the mapping
     * by borrow id (v19). The pointer stays mapped until unmap_borrowed. Its
     * CONTENTS are the buffer's only while the borrow lasts: when the grantor
     * unborrows, or the owner releases the object or exits, the kernel swaps
     * zeroed pages in under the mapping before the buffer's frames can be
     * reused, so the driver reads zeros from then on and never another
     * process's memory (docs/architecture/12, "CPU windows"). A driver still
     * unmaps it when finished; that is what frees those pages.
     *
     * A service may hold at most ND_BORROW_PER_OWNER_MAX (64) mappings at once,
     * so a driver that maps without unmapping starves itself. Each of
     * the four calls below returns 0 on success and -1 on failure, except
     * xfer_buffer_borrow, which returns the grantee's borrow_id (> 0) or a
     * negative packed WASMOS_ERR_XFER_BUFFER_* / WASMOS_NOENT code. */
    void* (*xfer_buffer_map_borrowed)(uint32_t kind, uint32_t buffer_id, uint32_t borrow_id);
    int (*xfer_buffer_unmap_borrowed)(uint32_t borrow_id);
    int (*xfer_buffer_borrow)(uint32_t grantee_endpoint, uint32_t buffer_id, uint32_t flags);
    int (*xfer_buffer_unborrow)(uint32_t borrow_id);
    int (*xfer_buffer_release)(uint32_t buffer_id);
    /* Block until `endpoint` has a queued message or timeout_ms elapses (0 =
     * forever), WITHOUT dequeuing. Lets a native service sleep at idle instead
     * of yield-spinning its poll loop; drain afterward with ipc_recv. This is
     * the kernel's ipc_endpoint_wait_for on a MESSAGE endpoint, not its
     * notification-counter ipc_wait: a notification endpoint is refused here,
     * and is waited on through a select set and read with
     * ipc_notification_take.
     *
     * Returns IPC_OK (0) on any wake -- a timeout and a real arrival are not
     * distinguished, and a racing waiter may have taken the message already, so
     * the caller must tolerate the following ipc_recv reporting IPC_EMPTY and
     * loop. A negative IPC_ERR_* means the endpoint is not a message endpoint
     * this context owns. Only the owner may wait on an endpoint. */
    int (*ipc_wait)(uint32_t receiver_context_id, uint32_t endpoint, uint32_t timeout_ms);
    /* Multi-endpoint blocking wait. ipc_select_listen registers a set watching
     * endpoints[0..count) (<= 8) owned by owner_context_id and returns its id.
     * ipc_select_wait blocks until any watched endpoint has a message/notify or
     * timeout_ms elapses (0 = forever), reporting the ready endpoint; drain it
     * afterward with ipc_recv. ipc_select_destroy releases the set. This is what
     * lets a native service listening on several endpoints sleep at idle instead
     * of yield-spinning.
     *
     * ipc_select_listen returns IPC_OK (0) with *out_select_id set, or a
     * negative IPC_ERR_* (IPC_ERR_INVALID for a NULL array, a NULL out pointer,
     * or count == 0); on failure the partially built set is destroyed, so there
     * is nothing to clean up. `endpoints` is borrowed for the call only.
     *
     * ipc_select_wait returns IPC_OK (0) with *out_ready_ep naming the endpoint
     * to drain, or IPC_EMPTY (1) -- a POSITIVE non-error result covering a
     * timeout, a spurious wake, and a set destroyed underneath the waiter, all
     * of which mean "loop and wait again". Negative values are IPC_ERR_*. It
     * reports ONE ready endpoint per call even when several are ready, so a
     * caller with multiple endpoints keeps calling until it gets IPC_EMPTY.
     *
     * ipc_select_destroy releases the set and wakes anything parked on it; the
     * select_id is invalid afterwards. It does not close the watched endpoints. */
    int (*ipc_select_listen)(uint32_t owner_context_id, const uint32_t* endpoints, uint32_t count,
                             uint32_t* out_select_id);
    int (*ipc_select_wait)(uint32_t select_id, uint32_t owner_context_id, uint32_t* out_ready_ep,
                           uint32_t timeout_ms);
    void (*ipc_select_destroy)(uint32_t select_id, uint32_t owner_context_id);
    /* Anonymous page mapping for a native service's heap. `vm_map` returns a
     * page-aligned, writable, zero-filled region of at least `size` bytes
     * (rounded up to whole pages) or NULL; `vm_unmap` returns a region from `vm_map` given the
     * same size. The pointers are the calling process's own (kernel
     * higher-half for a ring-0 image, user addresses for a ring-3 one); never
     * hand them across the IPC boundary. The native stdlib shim (a slab allocator) layers
     * malloc/free/calloc/realloc on top of these. */
    void* (*vm_map)(uint32_t size);
    void (*vm_unmap)(void* addr, uint32_t size);
    /* ipc_peer_await (kernel ipc.h): before waiting on `waiter` for an answer
     * from `awaited`, ask to hear of awaited's end there, so a server that dies
     * before it first answers still ends the wait. IPC_ERR_NOENT when `awaited`
     * has no live owner. */
    int (*ipc_peer_await)(uint32_t caller_context_id, uint32_t waiter, uint32_t awaited);
    /* Register windows (docs/architecture/10-capability-and-policy.md "Register
     * Windows"), the native counterpart of the io_region_in8..32 and
     * io_region_out8..32 host calls:
     * `region` indexes the windows of the driver's spawn profile and `offset` is
     * relative to the window, never an absolute port or physical address.
     * `width` is 1, 2 or 4 bytes and a memory-mapped access must be naturally
     * aligned; the access is one load or store of that width, uncached, in the
     * CPU's byte order (a big-endian device register is the driver's to swap).
     * io_region_read zero-extends into *out and leaves it untouched on failure.
     * Both return 0 or a negative WASMOS_ERR_IO_* code (no window, no such
     * region, out of window, misaligned, no port space), or
     * WASMOS_ERR_KERNEL_NO_CALLER / WASMOS_ERR_KERNEL_BAD_POINTER. */
    int (*io_region_read)(uint32_t region, uint32_t offset, uint32_t width, uint32_t* out);
    int (*io_region_write)(uint32_t region, uint32_t offset, uint32_t width, uint32_t value);
    /* Driver-owned DMA region (docs/architecture/12-dma-transfers.md
     * "Driver-Owned DMA Regions"): `pages` contiguous, zeroed, write-back pages
     * below 2 GiB that a device may DMA to and from, held until the driver
     * exits. Requires the dma.buffer capability, a range inside the spawn
     * profile's DMA windows and room in its page budget, which the call
     * charges. On success stores the driver's pointer to the region in *out_ptr
     * (kernel higher-half, like vm_map; never hand it across IPC) and the
     * device-visible physical base in *out_phys, and returns 0; else returns
     * a negative WASMOS_ERR_DMA_* code (INVALID, DENY, UNAVAILABLE, RANGE) and
     * touches neither. */
    int (*dma_region_alloc)(uint32_t pages, void** out_ptr, uint64_t* out_phys);
    /* Reports the geometry a framebuffer driver has just programmed its
     * adapter to (width x height pixels, `stride` PIXELS per scanline, same
     * physical range), so framebuffer_info and every consumer that reads it --
     * the compositor remaps from it -- follow a runtime mode change. Only the
     * registered framebuffer driver (console_register_fb) may call it. Returns 0,
     * WASMOS_ERR_KERNEL_NO_CALLER, WASMOS_ERR_KERNEL_NOT_AUTHORIZED for any other
     * caller, WASMOS_INVAL for a zero dimension or a stride below the width,
     * WASMOS_ERR_FRAMEBUFFER_NOT_PRESENT, or
     * WASMOS_ERR_FRAMEBUFFER_GEOMETRY_TOO_LARGE when it does not fit the
     * framebuffer the bootloader recorded. */
    int (*framebuffer_set_geometry)(uint32_t width, uint32_t height, uint32_t stride);
    /* The size in bytes of the transfer buffer behind this service's mapping
     * of `borrow_id` (xfer_buffer_map_borrowed) -- including one whose borrow
     * has since ended, which still reads zeros over that size -- or 0 once it
     * is unmapped or was never made. A server reads only as far as this: a buffer a client lent
     * may be smaller than the client claims, and a read past the mapping is a
     * ring-0 fault (docs/architecture/12-dma-transfers.md, "CPU windows"). */
    uint32_t (*xfer_buffer_borrowed_size)(uint32_t borrow_id);
    /* Whether the process that owns `endpoint` holds capability `cap`
     * (WASMOS_CAP_*, abi/constants.yaml) -- the native equivalent of the
     * ipc_endpoint_has_cap host call (v18). A server asks it about a request's
     * source endpoint, which the transport has verified the sender owns. The
     * answer is about the owner when asked. Returns 1 when it holds it, 0 when
     * it does not, WASMOS_INVAL for an unknown capability, or WASMOS_NOENT for
     * an endpoint with no live owner or one the kernel owns. */
    int (*ipc_endpoint_has_cap)(uint32_t endpoint, uint32_t cap);
    /* The id of this service's borrow on transfer buffer `buffer_id` when the
     * process owning `lender_endpoint` granted it with at least `flags`
     * (ND_BUFFER_BORROW_*) -- the native equivalent of the
     * xfer_buffer_lent_borrow host call (v19). A server asks it about a
     * request's source endpoint before acting on a buffer the request names,
     * so a client cannot have it act on a buffer another client lent
     * (docs/architecture/12-dma-transfers.md, "The object / owner / borrow
     * model"), and maps the buffer with the borrow id it answers. Returns the
     * borrow id (> 0), or the packed code xfer_buffer_check_lent answers
     * (WASMOS_ERR_XFER_BUFFER_*: NOT_FOUND, NO_ACCESS, NOT_LENDER,
     * INSUFFICIENT_RIGHTS, INVALID_FLAGS; INVALID_CONTEXT with no calling
     * process), or WASMOS_NOENT for an endpoint with no live owner. */
    int (*xfer_buffer_lent_borrow)(uint32_t buffer_id, uint32_t lender_endpoint, uint32_t flags);
    /* Notification endpoints and notify grants (v20): the native equivalents of
     * the ipc_notify, ipc_notification_create, ipc_notify_grant,
     * ipc_notify_revoke and ipc_notification_take host calls
     * (docs/architecture/09-process-and-ipc.md, "Notify Grants: Peer
     * Doorbells"). A doorbell is a notification endpoint its consumer owns,
     * watched by the consumer's select set, and raised by the processes it
     * grants; a raise coalesces and is never refused for room.
     *  - ipc_notify: raise `endpoint`, which the caller owns or holds a grant
     *    on. Returns IPC_OK (0), IPC_ERR_PERM without ownership or a grant,
     *    IPC_ERR_NOENT, or IPC_ERR_UNSUPPORTED for a message endpoint.
     *  - ipc_notification_create: a notification endpoint owned by the calling
     *    process, its id stored in *out_endpoint. Shares the endpoint quota.
     *    Returns IPC_OK (0), IPC_ERR_FULL at the quota, IPC_ERR_INVALID for a
     *    NULL out pointer, or WASMOS_ERR_KERNEL_NO_CALLER.
     *  - ipc_notify_grant: the owner of notification endpoint `endpoint` lets
     *    the process owning `grantee_endpoint` raise it, until revoked, until
     *    `endpoint` is released, or until that process ends. Idempotent.
     *    Returns IPC_OK, IPC_ERR_PERM, IPC_ERR_UNSUPPORTED, IPC_ERR_NOENT
     *    (unknown endpoint, or a grantee endpoint that is gone), or IPC_ERR_FULL
     *    at 1024 grants.
     *  - ipc_notify_revoke: ends the grant of the process with context
     *    `grantee_context` (a hangup's arg1). Returns IPC_OK, also when there
     *    was none, or IPC_ERR_PERM / IPC_ERR_NOENT / IPC_ERR_UNSUPPORTED.
     *  - ipc_notification_take: reads and clears the counter of a notification
     *    endpoint the caller owns, without blocking. Returns the count
     *    (saturated at INT32_MAX; 0 when it was not raised), or IPC_ERR_PERM /
     *    IPC_ERR_NOENT / IPC_ERR_UNSUPPORTED.
     * The context ids are the caller's own, as for ipc_send. */
    int (*ipc_notify)(uint32_t sender_context_id, uint32_t endpoint);
    int (*ipc_notification_create)(uint32_t* out_endpoint);
    int (*ipc_notify_grant)(uint32_t owner_context_id, uint32_t endpoint,
                            uint32_t grantee_endpoint);
    int (*ipc_notify_revoke)(uint32_t owner_context_id, uint32_t endpoint,
                             uint32_t grantee_context);
    int (*ipc_notification_take)(uint32_t owner_context_id, uint32_t endpoint);
    /* Completion-channel service checks (v21;
     * docs/architecture/33-completion-ports.md, "Validation" and "Result
     * targets"):
     *  - xfer_buffer_borrow_size: the size of the object behind the borrow
     *    `borrow_id` this service holds as borrower, mapped or not (unlike
     *    xfer_buffer_borrowed_size, keyed by mapping). Returns the size (> 0),
     *    WASMOS_ERR_XFER_BUFFER_INACTIVE_BORROW for a borrow that is not the
     *    caller's or has ended, or WASMOS_ERR_XFER_BUFFER_INVALID_CONTEXT.
     *  - xfer_buffer_lent_borrow_context: xfer_buffer_lent_borrow keyed by the
     *    lender's CONTEXT, the key a channel has, whose client's endpoints may
     *    be gone while its borrows still stand. Returns the borrow id (> 0) or
     *    the packed code xfer_buffer_check_lent answers.
     * xfer_buffer_borrow also accepts ND_BUFFER_BORROW_OFFER from v21. */
    int (*xfer_buffer_borrow_size)(uint32_t borrow_id);
    int (*xfer_buffer_lent_borrow_context)(uint32_t buffer_id, uint32_t lender_context,
                                           uint32_t flags);
} wasmos_driver_api_t;

/* `kind` argument to the xfer_buffer_* calls, naming what backs the object.
 * XFER is ordinary anonymous pages; FRAMEBUFFER is backed by the hardware
 * scanout, so exactly one may exist and acquiring it takes over the display.
 * Borrow and unborrow are transfer-kind only. */
#define ND_BUFFER_KIND_XFER 1u
#define ND_BUFFER_KIND_FRAMEBUFFER 2u
/* `flags` argument to xfer_buffer_borrow: the rights the grantee gets over the
 * object, from the OWNER's side. At least one bit must be set, and no other bit
 * is accepted; a grantee mapping the object gets exactly these permissions. */
#define ND_BUFFER_BORROW_READ 0x1u
#define ND_BUFFER_BORROW_WRITE 0x2u
/* Not a right: with it the grantee endpoint also receives the owed
 * WASMOS_IPC_BORROW_OFFER notice, the open of a completion channel
 * (docs/architecture/33-completion-ports.md, "Opening a channel"). */
#define ND_BUFFER_BORROW_OFFER 0x4u

/* Compatibility stamp in the api table's abi_magic/abi_version fields. A driver
 * checks both before using any function pointer; see those fields for what a
 * version bump obliges. */
#define WASMOS_NATIVE_ABI_MAGIC 0x574E4150u /* 'WNAP' */
#define WASMOS_NATIVE_ABI_VERSION 21u

/* Entry point that every native driver must provide via ELF e_entry.
 *
 * `api` points at a kernel-owned table that stays valid for as long as this call
 * has not returned -- which is the driver's whole life, since a driver's main
 * loop does not return. The driver must not free it or retain the pointer past a
 * return.
 *
 * `api` is the only argument. A driver reads every startup value -- process
 * manager endpoint, tty, module count and index, argv -- from api->spawn_info()
 * instead. ABI 14 dropped the three trailing int parameters, which the loader
 * had always passed as zero.
 *
 * Returning at all is the failure path (the loader logs it and propagates the
 * value; -2 is additionally reported as an ABI mismatch). A driver that fails
 * bring-up returns a packed abi/errors.yaml code -- WASMOS_ERR_DRIVER_* -- never
 * a bare -1, and one that means to terminate normally calls api->proc_exit,
 * which does not return. */
typedef int (*native_driver_entry_fn_t)(wasmos_driver_api_t* api);

#endif
