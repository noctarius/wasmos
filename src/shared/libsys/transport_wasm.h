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
 *
 * Transfer buffers follow docs/architecture/12-dma-transfers.md: the caller of
 * transport_xfer_stage owns the buffer it gets and releases it with
 * transport_xfer_release. */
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

/* Whether `loop` can carry the transport's requests. A WASM loop needs nothing
 * beyond itself: its host calls are imports. */
static inline bool transport_ready(const transport_loop_t* loop) {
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

#endif /* WASMOS_SHARED_LIBSYS_TRANSPORT_WASM_H */
