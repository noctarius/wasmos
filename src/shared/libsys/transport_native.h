/* transport_native.h - the native runtime's transport for the shared libsys
 * sources (src/shared/libsys, built with WASMOS_COROUTINES_RUNTIME_NATIVE;
 * docs/architecture/14-libsys-and-service-runtime.md, "Shared Sources").
 *
 * Internal to src/shared/libsys. It maps the transport surface listed in
 * transport_wasm.h onto the native event loop (wasmos/libsys_native.h, defined
 * by event_loop.c) and the driver API table the loop borrows (loop->api), and
 * the event loop itself onto that table's IPC entries (the section at the
 * end). The transport uses the table's transfer-buffer and sched_ticks
 * entries, and for the serving side (transport_serve_ready) its borrow,
 * lent-buffer mapping and ipc_send entries. An owned buffer's bytes are
 * reached through the mapping xfer_buffer_acquire returns, a lent buffer's
 * through xfer_buffer_map_borrowed (docs/architecture/12-dma-transfers.md,
 * "CPU windows"). Native ring 3 is freestanding and links no libc of its
 * own: a native module that compiles a shared libsys source also compiles the
 * libc sources defining the string and memory functions it calls
 * (src/libc/src/string.c and mem.c; libsys_sources.py). */
#ifndef WASMOS_SHARED_LIBSYS_TRANSPORT_NATIVE_H
#define WASMOS_SHARED_LIBSYS_TRANSPORT_NATIVE_H

#include "wasmos/libsys_native.h"

#include <stdbool.h>
#include <stdint.h>
#include <string.h>

typedef wasmos_sys_native_event_loop_t transport_loop_t;
typedef nd_ipc_message_t transport_msg_t;
typedef uint32_t transport_word_t;
typedef uint32_t transport_endpoint_t;
typedef uint32_t transport_request_t;
typedef uint32_t transport_buffer_t;
typedef wasmos_sys_native_intent_reject_fn transport_reject_fn;
typedef void (*transport_resolve_fn)(void* user, const transport_msg_t* msg);
typedef void (*transport_message_fn)(void* user, const transport_msg_t* msg);

/* An owned buffer: its id and the mapping xfer_buffer_acquire returned, valid
 * until the release. */
typedef struct {
    transport_buffer_t id;
    uint8_t* map;
} transport_xfer_t;

/* A lent buffer opened for access: the borrow it is mapped under, the mapping,
 * and the mapping's size (xfer_buffer_borrowed_size). */
typedef struct {
    uint32_t borrow;
    uint8_t* map;
    uint32_t size;
} transport_lent_t;

#define TRANSPORT_ENDPOINT_NONE ((transport_endpoint_t)WASMOS_SYS_NATIVE_ENDPOINT_NONE)

/* Whether `loop` can carry the transport's requests: it borrows a driver API
 * table with the transfer-buffer entries. sched_ticks is optional (see
 * transport_ticks). */
static inline bool transport_ready(const transport_loop_t* loop) {
    return loop && loop->api && loop->api->xfer_buffer_acquire && loop->api->xfer_buffer_release;
}

/* Whether `loop` can also lend its buffers, open buffers lent to it and send
 * replies (transport_xfer_lend_read, transport_lent_*, transport_reply): its
 * api table has every entry those call. */
static inline bool transport_serve_ready(const transport_loop_t* loop) {
    const wasmos_driver_api_t* api = loop ? loop->api : NULL;
    return api && api->xfer_buffer_borrow && api->ipc_send && api->sched_current_pid &&
           api->xfer_buffer_lent_borrow && api->xfer_buffer_map_borrowed &&
           api->xfer_buffer_unmap_borrowed && api->xfer_buffer_borrowed_size;
}

/* Whether `endpoint` names an endpoint: every id but
 * WASMOS_SYS_NATIVE_ENDPOINT_NONE (IPC_ENDPOINT_NONE). */
static inline bool transport_endpoint_valid(transport_endpoint_t endpoint) {
    return endpoint != WASMOS_SYS_NATIVE_ENDPOINT_NONE;
}

/* The scheduler tick counter (api->sched_ticks), WASMOS_SCHED_TICK_HZ per
 * second, wrapping at 2^32; 0 for a table without sched_ticks (#1137). */
static inline uint32_t transport_ticks(const transport_loop_t* loop) {
    return loop->api->sched_ticks ? loop->api->sched_ticks() : 0u;
}

static inline int32_t transport_intent_send(transport_loop_t* loop,
                                            transport_endpoint_t destination,
                                            transport_endpoint_t source, transport_word_t type,
                                            transport_word_t arg0, transport_word_t arg1,
                                            transport_word_t arg2, transport_word_t arg3,
                                            transport_resolve_fn on_resolve, void* user,
                                            transport_request_t* out_request) {
    return wasmos_sys_native_intent_send(
        loop, destination, source, type, arg0, arg1, arg2, arg3, on_resolve, user, out_request);
}

static inline void transport_intent_cancel(transport_loop_t* loop, transport_request_t request) {
    wasmos_sys_native_intent_cancel(loop, request);
}

static inline int32_t transport_intent_on_reject(transport_loop_t* loop,
                                                 transport_request_t request,
                                                 transport_reject_fn on_reject) {
    return wasmos_sys_native_intent_on_reject(loop, request, on_reject);
}

static inline int32_t transport_event_register(transport_loop_t* loop, transport_word_t type,
                                               transport_message_fn on_message, void* user) {
    return wasmos_sys_native_event_register(loop, type, on_message, user);
}

static inline void transport_pack_name16(const char* name, transport_word_t out[4]) {
    wasmos_sys_ipc_pack_name16_native((const uint8_t*)name, (uint32_t)strlen(name), out);
}

/* Acquires an ND_BUFFER_KIND_XFER buffer through its mapping and copies
 * `bytes` into it. The mapping lasts until the release. */
static inline int32_t transport_xfer_stage(transport_loop_t* loop, const void* bytes, uint32_t size,
                                           transport_buffer_t* out_buffer) {
    transport_buffer_t id = 0;
    void* map = loop->api->xfer_buffer_acquire(ND_BUFFER_KIND_XFER, size, &id);
    if (!map) {
        return WASMOS_NOMEM;
    }
    memcpy(map, bytes, size);
    *out_buffer = id;
    return 0;
}

static inline void transport_xfer_release(transport_loop_t* loop, transport_buffer_t buffer) {
    (void)loop->api->xfer_buffer_release(buffer);
}

/* Acquires an ND_BUFFER_KIND_XFER buffer of `size` bytes and its mapping into
 * *out. Its contents are unspecified. Returns 0, or WASMOS_NOMEM. */
static inline int32_t transport_xfer_acquire(transport_loop_t* loop, uint32_t size,
                                             transport_xfer_t* out) {
    transport_buffer_t id = 0;
    void* map = loop->api->xfer_buffer_acquire(ND_BUFFER_KIND_XFER, size, &id);
    if (!map) {
        return WASMOS_NOMEM;
    }
    out->id = id;
    out->map = (uint8_t*)map;
    return 0;
}

/* Copies `len` bytes at `offset` of an owned buffer to `dst` through its
 * mapping. The range is the caller's to keep within the size the buffer was
 * acquired with. Returns 0. */
static inline int32_t transport_xfer_read(const transport_xfer_t* xfer, uint32_t offset, void* dst,
                                          uint32_t len) {
    memcpy(dst, xfer->map + offset, len);
    return 0;
}

/* Copies `len` bytes from `src` to `offset` of an owned buffer, as
 * transport_xfer_read. Returns 0. */
static inline int32_t transport_xfer_write(const transport_xfer_t* xfer, uint32_t offset,
                                           const void* src, uint32_t len) {
    memcpy(xfer->map + offset, src, len);
    return 0;
}

/* Copies `len` bytes between two distinct owned buffers through their
 * mappings. Returns 0. */
static inline int32_t transport_xfer_copy(const transport_xfer_t* src, uint32_t src_offset,
                                          const transport_xfer_t* dst, uint32_t dst_offset,
                                          uint32_t len) {
    memcpy(dst->map + dst_offset, src->map + src_offset, len);
    return 0;
}

/* Lends the owned buffer `buffer` READ to the process owning `grantee`
 * (api->xfer_buffer_borrow). Returns 0, or the call's negative code;
 * WASMOS_ERR_XFER_BUFFER_INTERNAL for a borrow id of 0, which the call never
 * issues. */
static inline int32_t transport_xfer_lend_read(transport_loop_t* loop, transport_endpoint_t grantee,
                                               transport_buffer_t buffer) {
    const int32_t rc = loop->api->xfer_buffer_borrow(grantee, buffer, ND_BUFFER_BORROW_READ);
    if (rc > 0) {
        return 0;
    }
    return rc < 0 ? rc : WASMOS_ERR_XFER_BUFFER_INTERNAL;
}

/* Opens the buffer `buffer` for access when the process owning `lender` lent
 * it to this one with READ, and WRITE too when `writable`: the borrow
 * api->xfer_buffer_lent_borrow answers for exactly that lend, mapped with
 * api->xfer_buffer_map_borrowed. A buffer this process owns, or one another
 * process lent it, is not mapped. Requires transport_serve_ready(loop).
 * Returns 0, with the mapping held until transport_lent_close; or
 * lent_borrow's negative code, WASMOS_ERR_XFER_BUFFER_INTERNAL for a borrow id
 * of 0, or WASMOS_ERR_XFER_BUFFER_NOT_MAPPED when the map failed, with nothing
 * held. */
static inline int32_t transport_lent_open(transport_loop_t* loop, transport_buffer_t buffer,
                                          transport_endpoint_t lender, bool writable,
                                          transport_lent_t* out) {
    wasmos_driver_api_t* api = loop->api;
    const uint32_t rights = ND_BUFFER_BORROW_READ | (writable ? ND_BUFFER_BORROW_WRITE : 0u);
    const int32_t borrow = api->xfer_buffer_lent_borrow(buffer, lender, rights);
    void* map;
    if (borrow <= 0) {
        return borrow < 0 ? borrow : WASMOS_ERR_XFER_BUFFER_INTERNAL;
    }
    map = api->xfer_buffer_map_borrowed(ND_BUFFER_KIND_XFER, buffer, (uint32_t)borrow);
    if (!map) {
        return WASMOS_ERR_XFER_BUFFER_NOT_MAPPED;
    }
    out->borrow = (uint32_t)borrow;
    out->map = (uint8_t*)map;
    out->size = api->xfer_buffer_borrowed_size((uint32_t)borrow);
    return 0;
}

/* The size of an opened buffer's mapping. A buffer a peer lent may be smaller
 * than the peer claims, and an access past the mapping faults. */
static inline uint32_t transport_lent_size(const transport_lent_t* lent) {
    return lent->size;
}

/* Copies `len` bytes at `offset` of an opened buffer to `dst`. Returns 0, or
 * WASMOS_ERR_XFER_BUFFER_RANGE for a range past the mapping, which is not
 * read. */
static inline int32_t transport_lent_read(const transport_lent_t* lent, uint32_t offset, void* dst,
                                          uint32_t len) {
    if (offset > lent->size || len > lent->size - offset) {
        return WASMOS_ERR_XFER_BUFFER_RANGE;
    }
    memcpy(dst, lent->map + offset, len);
    return 0;
}

/* Copies `len` bytes from `src` to `offset` of a buffer opened `writable`.
 * Returns as transport_lent_read. */
static inline int32_t transport_lent_write(const transport_lent_t* lent, uint32_t offset,
                                           const void* src, uint32_t len) {
    if (offset > lent->size || len > lent->size - offset) {
        return WASMOS_ERR_XFER_BUFFER_RANGE;
    }
    memcpy(lent->map + offset, src, len);
    return 0;
}

/* Unmaps an opened buffer (api->xfer_buffer_unmap_borrowed). The borrow
 * stays, its lender's to end. */
static inline void transport_lent_close(transport_loop_t* loop, transport_lent_t* lent) {
    (void)loop->api->xfer_buffer_unmap_borrowed(lent->borrow);
    lent->map = NULL;
    lent->size = 0;
}

/* Sends `type` with `request_id`, `arg0` and `arg1` (arg2 and arg3 zero) to
 * `destination` from the loop's receiver endpoint, as the reply to a request
 * the loop delivered (api->ipc_send as this process). Returns 0, or the send's
 * status. */
static inline int32_t transport_reply(transport_loop_t* loop, transport_endpoint_t destination,
                                      transport_word_t type, transport_request_t request_id,
                                      transport_word_t arg0, transport_word_t arg1) {
    wasmos_driver_api_t* api = loop->api;
    nd_ipc_message_t reply;
    reply.type = type;
    reply.source = loop->receiver_endpoint;
    reply.destination = destination;
    reply.request_id = request_id;
    reply.arg0 = arg0;
    reply.arg1 = arg1;
    reply.arg2 = 0;
    reply.arg3 = 0;
    return api->ipc_send(api->sched_current_pid(), destination, &reply);
}

/* ---- the event loop (event_loop.c) ---------------------------------------
 *
 * The loop's own records and capacities, and the api entries it takes
 * messages, doorbells and sends through. Every send and receive runs as the
 * context api->sched_current_pid names. */

typedef wasmos_sys_native_timer_t transport_timer_t;
typedef wasmos_sys_native_hangup_hook_t transport_hangup_hook_t;
typedef wasmos_sys_native_park_hook_t transport_park_hook_t;
typedef wasmos_sys_native_doorbell_t transport_doorbell_t;
typedef wasmos_sys_native_loop_fn transport_loop_fn;

#define TRANSPORT_LOOP_INTENT_MAX WASMOS_SYS_NATIVE_INTENT_MAX
#define TRANSPORT_LOOP_HANDLER_MAX WASMOS_SYS_NATIVE_HANDLER_MAX
#define TRANSPORT_LOOP_EXTRA_ENDPOINTS WASMOS_SYS_NATIVE_LOOP_EXTRA_ENDPOINTS
#define TRANSPORT_LOOP_DOORBELLS WASMOS_SYS_NATIVE_LOOP_DOORBELLS

/* Whether `loop` can send (intents, health answers): its api has ipc_send and
 * sched_current_pid. */
static inline bool transport_loop_can_send(const transport_loop_t* loop) {
    return loop && loop->api && loop->api->ipc_send && loop->api->sched_current_pid;
}

/* Whether `loop` can receive from its endpoints: its api has ipc_recv and
 * sched_current_pid. */
static inline bool transport_loop_can_receive(const transport_loop_t* loop) {
    return loop && loop->api && loop->api->ipc_recv && loop->api->sched_current_pid;
}

/* Whether `loop` can read the scheduler clock its timers run on
 * (api->sched_ticks). */
static inline bool transport_loop_has_clock(const transport_loop_t* loop) {
    return loop && loop->api && loop->api->sched_ticks;
}

/* The context the loop's sends and receives run as (api->sched_current_pid).
 * Requires transport_loop_can_send or transport_loop_can_receive. */
static inline uint32_t transport_loop_context(const transport_loop_t* loop) {
    return loop->api->sched_current_pid();
}

/* Sends `msg` to msg->destination as `context` (api->ipc_send). Returns 0, the
 * send's status, or WASMOS_ERR_LIBSYS_BAD_ARGS for an api without ipc_send. */
static inline int32_t transport_loop_send(transport_loop_t* loop, uint32_t context,
                                          const transport_msg_t* msg) {
    if (!loop->api->ipc_send) {
        return WASMOS_ERR_LIBSYS_BAD_ARGS;
    }
    return loop->api->ipc_send(context, msg->destination, msg);
}

/* Receives the next message queued on `endpoint` into *out without waiting
 * (api->ipc_recv: 0 delivered, 1 empty, anything else a failure). Whether one
 * was received: an empty endpoint and a failed receive both answer false. */
static inline bool transport_loop_try_recv(transport_loop_t* loop, uint32_t context,
                                           transport_endpoint_t endpoint, transport_msg_t* out) {
    return loop->api->ipc_recv(context, endpoint, out) == 0;
}

/* Takes the notification endpoint `endpoint` (api->ipc_notification_take):
 * whether it was raised. A failed take, or an api without the entry, answers
 * false. */
static inline bool transport_loop_doorbell_take(transport_loop_t* loop, uint32_t context,
                                                transport_endpoint_t endpoint) {
    return loop->api->ipc_notification_take &&
           loop->api->ipc_notification_take(context, endpoint) > 0;
}

#endif /* WASMOS_SHARED_LIBSYS_TRANSPORT_NATIVE_H */
