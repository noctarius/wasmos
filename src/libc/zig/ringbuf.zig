//! ringbuf.zig — Zig face of wasmos/ringbuf.h, the single-producer
//! single-consumer byte ring (header + power-of-two data region) that carries
//! socket and audio payload between processes. The ring itself is the C core,
//! compiled in by ringbuf_shim.c; this file only gives it a Zig type. The
//! header is the authority on layout, index ordering and full/empty rules.

extern fn ringbuf_zig_handle_bytes() u32;
extern fn ringbuf_zig_init(handle: *anyopaque, base: [*]u8, region_bytes: u32, capacity: u32) i32;
extern fn ringbuf_zig_attach(handle: *anyopaque, base: [*]u8, region_bytes: u32) i32;
extern fn ringbuf_zig_used(handle: *const anyopaque) u32;
extern fn ringbuf_zig_free(handle: *const anyopaque) u32;
extern fn ringbuf_zig_capacity(handle: *const anyopaque) u32;
extern fn ringbuf_zig_write(handle: *anyopaque, src: [*]const u8, len: u32) u32;
extern fn ringbuf_zig_read(handle: *anyopaque, dst: [*]u8, len: u32) u32;
extern fn ringbuf_zig_flags(handle: *const anyopaque) u32;
extern fn ringbuf_zig_space_waiter(handle: *anyopaque) i32;

/// Header flags (WASMOS_RINGBUF_FLAG_*): raised by either party, never
/// cleared.
pub const FLAG_PEER_CLOSED: u32 = 1 << 0;
pub const FLAG_RESET: u32 = 1 << 1;
pub const FLAG_OVERFLOW_DROPPED: u32 = 1 << 2;

/// Bytes of the region's fixed header; the data region follows it.
pub const HDR_BYTES: u32 = 64;

/// Region bytes a ring with `capacity` data bytes needs.
pub fn bytesFor(capacity: u32) u32 {
    return HDR_BYTES + capacity;
}

/// One party's private handle onto a shared ring region, holding that
/// party's shadow of its own index, so it lives as long as the party uses the
/// ring and is never copied while in use. Room for the C handle (seven 4-byte
/// words on wasm32), pinned at build time in ringbuf_shim.c and checked again
/// on first use.
pub const Ring = struct {
    storage: [8]u32 align(8) = @splat(0),
    live: bool = false,

    fn handle(self: *Ring) *anyopaque {
        return @ptrCast(&self.storage);
    }

    fn fits() bool {
        return ringbuf_zig_handle_bytes() <= @sizeOf([8]u32);
    }

    /// Format a fresh ring in [base, base + region_bytes) -- the owner's job,
    /// done once before the peer attaches. The data capacity must be a power of two
    /// that fits after the header (`data_bytes`).
    pub fn init(self: *Ring, base: [*]u8, region_bytes: u32, data_bytes: u32) bool {
        self.live = fits() and ringbuf_zig_init(self.handle(), base, region_bytes, data_bytes) == 0;
        return self.live;
    }

    /// Attach to a ring its owner formatted; validates the header.
    pub fn attach(self: *Ring, base: [*]u8, region_bytes: u32) bool {
        self.live = fits() and ringbuf_zig_attach(self.handle(), base, region_bytes) == 0;
        return self.live;
    }

    /// Bytes queued (a bound: the peer may move its own index meanwhile).
    pub fn used(self: *Ring) u32 {
        return if (self.live) ringbuf_zig_used(self.handle()) else 0;
    }

    /// Bytes of room (a bound, as for `used`).
    pub fn free(self: *Ring) u32 {
        return if (self.live) ringbuf_zig_free(self.handle()) else 0;
    }

    pub fn capacity(self: *Ring) u32 {
        return if (self.live) ringbuf_zig_capacity(self.handle()) else 0;
    }

    /// Producer: copy up to `src.len` bytes in; returns how many went in.
    pub fn write(self: *Ring, src: []const u8) u32 {
        if (!self.live) return 0;
        return ringbuf_zig_write(self.handle(), src.ptr, @intCast(src.len));
    }

    /// Consumer: copy up to `dst.len` bytes out; returns how many came out.
    pub fn read(self: *Ring, dst: []u8) u32 {
        if (!self.live) return 0;
        return ringbuf_zig_read(self.handle(), dst.ptr, @intCast(dst.len));
    }

    /// The header flags (FLAG_*), a snapshot the peer may already have added
    /// to.
    pub fn flags(self: *Ring) u32 {
        return if (self.live) ringbuf_zig_flags(self.handle()) else 0;
    }

    /// Consumer, after reading: whether the producer armed a wait for room
    /// since the last answer (wasmos_ringbuf_space_waiter). True answers the
    /// wait, and the caller wakes the producer through the ring's transport.
    pub fn spaceWaiter(self: *Ring) bool {
        return self.live and ringbuf_zig_space_waiter(self.handle()) != 0;
    }
};
