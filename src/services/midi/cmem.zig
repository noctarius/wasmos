//! cmem.zig — the allocation and math midi_synth.c (TinySoundFont) is built
//! against: midi_malloc / midi_realloc / midi_free over the module's linear
//! memory, and the handful of libm functions tsf.h names.
//!
//! The allocator is Zig's wasm allocator, which takes memory only through
//! `memory.grow`: every page it hands out lies below the formal size, never in
//! the window arena the kernel maps transfer buffers into
//! (docs/architecture/06-memory-management.md, "Pinned VA Arena"). Each block
//! carries its size in a 16-byte header, which keeps the C-visible pointer
//! 16-byte aligned.
const std = @import("std");

const allocator = std.heap.wasm_allocator;
const HEADER: usize = 16;

fn block(ptr: *anyopaque) []align(16) u8 {
    const base: [*]align(16) u8 = @ptrFromInt(@intFromPtr(ptr) - HEADER);
    const size = @as(*const usize, @ptrCast(base)).*;
    return base[0 .. size + HEADER];
}

pub export fn midi_malloc(size: usize) callconv(.c) ?*anyopaque {
    const mem = allocator.alignedAlloc(u8, .@"16", size + HEADER) catch return null;
    @as(*usize, @ptrCast(mem.ptr)).* = size;
    return @ptrCast(mem.ptr + HEADER);
}

pub export fn midi_free(ptr: ?*anyopaque) callconv(.c) void {
    allocator.free(block(ptr orelse return));
}

pub export fn midi_realloc(ptr: ?*anyopaque, size: usize) callconv(.c) ?*anyopaque {
    const old = ptr orelse return midi_malloc(size);
    const fresh = midi_malloc(size) orelse return null;
    const old_size = block(old).len - HEADER;
    const dst: [*]u8 = @ptrCast(fresh);
    const src: [*]const u8 = @ptrCast(old);
    @memcpy(dst[0..@min(old_size, size)], src[0..@min(old_size, size)]);
    midi_free(old);
    return fresh;
}

pub export fn midi_pow(x: f64, y: f64) callconv(.c) f64 {
    return std.math.pow(f64, x, y);
}

pub export fn midi_powf(x: f32, y: f32) callconv(.c) f32 {
    return std.math.pow(f32, x, y);
}

pub export fn midi_expf(x: f32) callconv(.c) f32 {
    return @exp(x);
}

pub export fn midi_log(x: f64) callconv(.c) f64 {
    return @log(x);
}

pub export fn midi_tan(x: f64) callconv(.c) f64 {
    return @tan(x);
}

pub export fn midi_log10(x: f64) callconv(.c) f64 {
    return @log10(x);
}

pub export fn midi_sqrtf(x: f32) callconv(.c) f32 {
    return @sqrt(x);
}
