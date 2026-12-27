/* transport_wasm.h - the WASM runtime's transport for the shared libsys
 * sources (src/shared/libsys, built with WASMOS_COROUTINES_RUNTIME_WASM;
 * docs/architecture/14-libsys-and-service-runtime.md, "Shared Sources").
 *
 * Internal to src/shared/libsys. It maps the transport surface a shared source
 * is written against onto the WASM event loop (static inline in
 * wasmos/libsys.h), the transfer-buffer host calls and wasmos_sched_ticks.
 * transport_native.h maps the same names onto the native runtime; a shared
 * source uses nothing of either runtime but these names and the records it
 * maps itself.
 *
 *   transport_loop_t      the event loop requests go out on
 *   transport_msg_t       a delivered message: type, request_id, source,
 *                         destination and arg0..arg3, as the runtime's
 *                         message record has them
 *   transport_word_t      the type of one message word (an arg)
 *   transport_endpoint_t  an endpoint id
 *   transport_request_t   an intent's request id; 0 is no request
 *   transport_buffer_t    a transfer-buffer id
 *   transport_reject_fn   an intent's reject callback
 *   transport_xfer_t      a transfer buffer this process owns, as its bytes
 *                         are reached: by id here
 *   transport_lent_t      a transfer buffer a peer lent this process, opened
 *                         for access: by id here
 *   TRANSPORT_ENDPOINT_NONE  an endpoint value naming no endpoint
 *
 * Transfer buffers follow docs/architecture/12-dma-transfers.md: the caller of
 * transport_xfer_stage or transport_xfer_acquire owns the buffer it gets and
 * releases it with transport_xfer_release; a buffer a peer lent stays the
 * peer's, and this process only reads and writes it within its borrow. */
#ifndef WASMOS_SHARED_LIBSYS_TRANSPORT_WASM_H
#define WASMOS_SHARED_LIBSYS_TRANSPORT_WASM_H

/* libsys.h first: it brings the in-tree <string.h>, which the host unit tests
 * must parse before any host header that turns its declarations into fortify
 * macros. */
#include "wasmos/libsys.h"

#include <stdbool.h>
#include <stdint.h>

typedef wasmos_sys_event_loop_t transport_loop_t;
typedef wasmos_ipc_message_t transport_msg_t;
typedef int32_t transport_word_t;
typedef int32_t transport_endpoint_t;
typedef int32_t transport_request_t;
typedef int32_t transport_buffer_t;
typedef wasmos_sys_intent_reject_fn transport_reject_fn;
typedef void (*transport_resolve_fn)(void* user, const transport_msg_t* msg);
typedef void (*transport_message_fn)(void* user, const transport_msg_t* msg);

typedef struct {
    transport_buffer_t id;
} transport_xfer_t;

typedef struct {
    transport_buffer_t id;
} transport_lent_t;

/* IPC_ENDPOINT_NONE read as int32. */
#define TRANSPORT_ENDPOINT_NONE ((transport_endpoint_t) - 1)

/* Whether `loop` can carry the transport's requests. A WASM loop needs nothing
 * beyond itself: its host calls are imports. */
static inline bool transport_ready(const transport_loop_t* loop) {
    return loop != NULL;
}

/* Whether `loop` can also lend its buffers, open buffers lent to it and send
 * replies (transport_xfer_lend_read, transport_lent_*, transport_reply). The
 * same as transport_ready here. */
static inline bool transport_serve_ready(const transport_loop_t* loop) {
    return loop != NULL;
}

/* Whether `endpoint` names an endpoint. WASM endpoint ids are non-negative;
 * a negative one (IPC_ENDPOINT_NONE read as int32) names none. */
static inline bool transport_endpoint_valid(transport_endpoint_t endpoint) {
    return endpoint >= 0;
}

/* The scheduler tick counter, WASMOS_SCHED_TICK_HZ per second, wrapping at
 * 2^32. */
static inline uint32_t transport_ticks(const transport_loop_t* loop) {
    (void)loop;
    return (uint32_t)wasmos_sched_ticks();
}

/* wasmos_sys_intent_send: sends the request from `source` to `destination`
 * and tracks its reply; the id is written to *out_request. Returns 0 or the
 * loop's status. */
static inline int32_t transport_intent_send(transport_loop_t* loop,
                                            transport_endpoint_t destination,
                                            transport_endpoint_t source, transport_word_t type,
                                            transport_word_t arg0, transport_word_t arg1,
                                            transport_word_t arg2, transport_word_t arg3,
                                            transport_resolve_fn on_resolve, void* user,
                                            transport_request_t* out_request) {
    return wasmos_sys_intent_send(
        loop, destination, source, type, arg0, arg1, arg2, arg3, on_resolve, user, out_request);
}

static inline void transport_intent_cancel(transport_loop_t* loop, transport_request_t request) {
    wasmos_sys_intent_cancel(loop, request);
}

static inline int32_t transport_intent_on_reject(transport_loop_t* loop,
                                                 transport_request_t request,
                                                 transport_reject_fn on_reject) {
    return wasmos_sys_intent_on_reject(loop, request, on_reject);
}

static inline int32_t transport_event_register(transport_loop_t* loop, transport_word_t type,
                                               transport_message_fn on_message, void* user) {
    return wasmos_sys_event_register(loop, type, on_message, user);
}

/* Packs the first 16 bytes of the NUL-terminated `name` into four message
 * words, as SVC_IPC_LOOKUP_REQ carries a name (wasmos_ipc_pack_name16). */
static inline void transport_pack_name16(const char* name, transport_word_t out[4]) {
    wasmos_ipc_pack_name16(name, out);
}

/* Acquires a transfer buffer of `size` bytes, owned by the caller, holding a
 * copy of `bytes`, and writes its id to *out_buffer. Returns 0, or WASMOS_NOMEM
 * when no buffer could be acquired or written; nothing is held then. */
static inline int32_t transport_xfer_stage(transport_loop_t* loop, const void* bytes, uint32_t size,
                                           transport_buffer_t* out_buffer) {
    (void)loop;
    const int32_t id = wasmos_xfer_stage(bytes, (int32_t)size);
    if (id < 0) {
        return WASMOS_NOMEM;
    }
    *out_buffer = id;
    return 0;
}

/* Releases a buffer transport_xfer_stage handed out, revoking every borrow of
 * it. */
static inline void transport_xfer_release(transport_loop_t* loop, transport_buffer_t buffer) {
    (void)loop;
    (void)wasmos_xfer_buffer_release(buffer);
}

/* Acquires a transfer buffer of `size` bytes, owned by the caller, into *out.
 * Its contents are unspecified. Returns 0, or WASMOS_NOMEM when none could be
 * had. */
static inline int32_t transport_xfer_acquire(transport_loop_t* loop, uint32_t size,
                                             transport_xfer_t* out) {
    (void)loop;
    const int32_t id = wasmos_xfer_buffer_acquire((int32_t)size);
    if (id < 0) {
        return WASMOS_NOMEM;
    }
    out->id = id;
    return 0;
}

/* Copies `len` bytes at `offset` of an owned buffer to `dst`
 * (wasmos_xfer_buffer_read). Returns 0, or the host call's negative code for a
 * range outside the buffer. */
static inline int32_t transport_xfer_read(const transport_xfer_t* xfer, uint32_t offset, void* dst,
                                          uint32_t len) {
    return wasmos_xfer_buffer_read(xfer->id, dst, (int32_t)len, (int32_t)offset);
}

/* Copies `len` bytes from `src` to `offset` of an owned buffer
 * (wasmos_xfer_buffer_write). Returns as transport_xfer_read. */
static inline int32_t transport_xfer_write(const transport_xfer_t* xfer, uint32_t offset,
                                           const void* src, uint32_t len) {
    return wasmos_xfer_buffer_write(xfer->id, src, (int32_t)len, (int32_t)offset);
}

/* Bytes copied between two buffers per read/write pair in transport_xfer_copy. */
#define TRANSPORT_XFER_COPY_CHUNK 256u

/* Copies `len` bytes from `src_offset` of `src` to `dst_offset` of `dst`, two
 * distinct owned buffers, through a stack chunk. Returns 0, or the first
 * failing read's or write's code; a prefix may have been copied then. */
static inline int32_t transport_xfer_copy(const transport_xfer_t* src, uint32_t src_offset,
                                          const transport_xfer_t* dst, uint32_t dst_offset,
                                          uint32_t len) {
    uint8_t chunk[TRANSPORT_XFER_COPY_CHUNK];
    while (len > 0u) {
        const uint32_t n = len < TRANSPORT_XFER_COPY_CHUNK ? len : TRANSPORT_XFER_COPY_CHUNK;
        int32_t rc = transport_xfer_read(src, src_offset, chunk, n);
        if (rc == 0) {
            rc = transport_xfer_write(dst, dst_offset, chunk, n);
        }
        if (rc != 0) {
            return rc;
        }
        src_offset += n;
        dst_offset += n;
        len -= n;
    }
    return 0;
}

/* Lends the owned buffer `buffer` READ to the process owning `grantee`
 * (wasmos_xfer_buffer_borrow). The grant ends with the buffer's release.
 * Returns 0, or the host call's negative code. */
static inline int32_t transport_xfer_lend_read(transport_loop_t* loop, transport_endpoint_t grantee,
                                               transport_buffer_t buffer) {
    (void)loop;
    const int32_t rc = wasmos_xfer_buffer_borrow(grantee, buffer, WASMOS_BUFFER_GRANT_READ);
    return rc < 0 ? rc : 0;
}

/* Opens the buffer `buffer` for access when the process owning `lender` lent
 * it to this one with READ, and WRITE too when `writable`
 * (wasmos_ipc_endpoint_owner, then wasmos_xfer_buffer_lent_by). A buffer this
 * process owns, or one another process lent it, is not opened: buffer ids are
 * not secret, so a request reaches only its own sender's buffer. Returns 0;
 * WASMOS_NOENT for a `lender` with no owning process, or lent_by's negative
 * code. Nothing is held then, and nothing needs closing either way. */
static inline int32_t transport_lent_open(transport_loop_t* loop, transport_buffer_t buffer,
                                          transport_endpoint_t lender, bool writable,
                                          transport_lent_t* out) {
    (void)loop;
    const int32_t context = wasmos_ipc_endpoint_owner(lender);
    const int32_t rights = WASMOS_BUFFER_GRANT_READ | (writable ? WASMOS_BUFFER_GRANT_WRITE : 0);
    int32_t rc;
    if (context <= 0) {
        return WASMOS_NOENT;
    }
    rc = wasmos_xfer_buffer_lent_by(buffer, context, rights);
    if (rc != 0) {
        return rc;
    }
    out->id = buffer;
    return 0;
}

/* The most bytes past offset 0 an opened buffer is accessed at: the transfer
 * capacity (wasmos_xfer_buffer_size), which bounds every read and write of any
 * transfer buffer. The host calls refuse a range past the buffer's own end. */
static inline uint32_t transport_lent_size(const transport_lent_t* lent) {
    const int32_t size = wasmos_xfer_buffer_size();
    (void)lent;
    return size > 0 ? (uint32_t)size : 0u;
}

/* Copies `len` bytes at `offset` of an opened buffer to `dst`. Returns 0, or
 * the host call's negative code, which includes a missing READ right. */
static inline int32_t transport_lent_read(const transport_lent_t* lent, uint32_t offset, void* dst,
                                          uint32_t len) {
    return wasmos_xfer_buffer_read(lent->id, dst, (int32_t)len, (int32_t)offset);
}

/* Copies `len` bytes from `src` to `offset` of a buffer opened `writable`.
 * Returns as transport_lent_read. */
static inline int32_t transport_lent_write(const transport_lent_t* lent, uint32_t offset,
                                           const void* src, uint32_t len) {
    return wasmos_xfer_buffer_write(lent->id, src, (int32_t)len, (int32_t)offset);
}

/* Ends access to an opened buffer. Nothing is held for one here. */
static inline void transport_lent_close(transport_loop_t* loop, transport_lent_t* lent) {
    (void)loop;
    (void)lent;
}

/* Sends `type` with `request_id`, `arg0` and `arg1` (arg2 and arg3 zero) to
 * `destination` from the loop's receiver endpoint, as the reply to a request
 * the loop delivered (wasmos_ipc_send). Returns 0, or the send's status. */
static inline int32_t transport_reply(transport_loop_t* loop, transport_endpoint_t destination,
                                      transport_word_t type, transport_request_t request_id,
                                      transport_word_t arg0, transport_word_t arg1) {
    return wasmos_ipc_send(
        destination, loop->receiver_endpoint, type, request_id, arg0, arg1, 0, 0);
}

#endif /* WASMOS_SHARED_LIBSYS_TRANSPORT_WASM_H */
