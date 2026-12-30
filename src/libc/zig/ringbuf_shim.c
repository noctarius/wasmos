/* ringbuf_shim.c
 * Freestanding WASM C shim exposing wasmos/ringbuf.h to Zig.
 *
 * The ring core is static-inline C with acquire/release atomics; this file
 * compiles it into the module and re-exports it as plain functions, the same
 * arrangement vring_shim.c uses for the virtqueue core. There is ONE ring
 * implementation in the tree, so a Zig party and a C party of the same ring
 * cannot drift apart in how they read its indices.
 *
 * Handles live in memory the caller provides (ringbuf_zig_handle_bytes() bytes,
 * pointer-aligned), so the number of rings a module drives is the caller's to
 * bound, not this file's. */

#include <stdint.h>

#include "wasmos/ringbuf.h"

/* ringbuf.zig reserves `Ring.storage: [8]u32` for the handle. The shim is
 * built for wasm32 guests only, where the handle is seven 4-byte words. */
#if defined(__wasm32__)
_Static_assert(sizeof(wasmos_ringbuf_t) <= 32u,
               "wasmos_ringbuf_t outgrew ringbuf.zig's Ring.storage ([8]u32)");
#endif

uint32_t ringbuf_zig_handle_bytes(void) {
    return (uint32_t)sizeof(wasmos_ringbuf_t);
}

int32_t ringbuf_zig_init(void* handle, void* base, uint32_t region_bytes, uint32_t capacity) {
    return wasmos_ringbuf_init((wasmos_ringbuf_t*)handle, base, region_bytes, capacity);
}

int32_t ringbuf_zig_attach(void* handle, void* base, uint32_t region_bytes) {
    return wasmos_ringbuf_attach((wasmos_ringbuf_t*)handle, base, region_bytes);
}

uint32_t ringbuf_zig_used(const void* handle) {
    return wasmos_ringbuf_used((const wasmos_ringbuf_t*)handle);
}

uint32_t ringbuf_zig_free(const void* handle) {
    return wasmos_ringbuf_free((const wasmos_ringbuf_t*)handle);
}

uint32_t ringbuf_zig_capacity(const void* handle) {
    return ((const wasmos_ringbuf_t*)handle)->capacity;
}

uint32_t ringbuf_zig_write(void* handle, const void* src, uint32_t len) {
    return wasmos_ringbuf_write((wasmos_ringbuf_t*)handle, src, len);
}

uint32_t ringbuf_zig_read(void* handle, void* dst, uint32_t len) {
    return wasmos_ringbuf_read((wasmos_ringbuf_t*)handle, dst, len);
}

uint32_t ringbuf_zig_flags(const void* handle) {
    return wasmos_ringbuf_flags((const wasmos_ringbuf_t*)handle);
}

int32_t ringbuf_zig_space_waiter(void* handle) {
    return wasmos_ringbuf_space_waiter((wasmos_ringbuf_t*)handle);
}
