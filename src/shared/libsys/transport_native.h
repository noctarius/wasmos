/* transport_native.h - the native runtime's transport for the shared libsys
 * sources (src/shared/libsys, built with WASMOS_COROUTINES_RUNTIME_NATIVE;
 * docs/architecture/14-libsys-and-service-runtime.md, "Shared Sources").
 *
 * Internal to src/shared/libsys. It maps the transport surface listed in
 * transport_wasm.h onto the native event loop (wasmos/libsys_native.h) and the
 * driver API table the loop borrows (loop->api): its transfer-buffer and
 * sched_ticks entries. Native ring 3 is freestanding and links no libc of its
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

/* Whether `loop` can carry the transport's requests: it borrows a driver API
 * table with the transfer-buffer entries. sched_ticks is optional (see
 * transport_ticks). */
static inline bool transport_ready(const transport_loop_t* loop) {
    return loop && loop->api && loop->api->xfer_buffer_acquire && loop->api->xfer_buffer_release;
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

#endif /* WASMOS_SHARED_LIBSYS_TRANSPORT_NATIVE_H */
