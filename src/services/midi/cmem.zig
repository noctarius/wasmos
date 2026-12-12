//! cmem.zig — the allocation midi_synth.c (TinySoundFont) is built against:
//! midi_malloc / midi_realloc / midi_free over the module's linear memory. Its
//! math is libc's (openlibm, linked with -lc).
//!
//! The allocator is Zig's wasm allocator, which takes memory only through
//! `memory.grow`: every page it hands out lies below the formal size, never in
//! the window arena the kernel maps transfer buffers into
//! (docs/architecture/06-memory-management.md, "Pinned VA Arena"). Memory is
//! allocated as 16-byte, 16-aligned units, so the alignment comes from the
//! type and not from an allocator option whose form differs between Zig
//! releases; each allocation's first unit holds its size, which keeps the
//! C-visible pointer 16-byte aligned.
const std = @import("std");

const allocator = std.heap.wasm_allocator;

const Unit = extern struct {
    bytes: [16]u8 align(16),
};
const HEADER: usize = @sizeOf(Unit);

fn unitsFor(size: usize) usize {
    return (size + HEADER + HEADER - 1) / HEADER;
}

/// The units of the allocation `ptr` (a pointer midi_malloc returned) and the
/// size it was asked for.
fn units(ptr: *anyopaque) struct { mem: []Unit, size: usize } {
    const base: [*]Unit = @ptrFromInt(@intFromPtr(ptr) - HEADER);
    const size = @as(*const usize, @ptrCast(base)).*;
    return .{ .mem = base[0..unitsFor(size)], .size = size };
}

pub export fn midi_malloc(size: usize) callconv(.c) ?*anyopaque {
    const mem = allocator.alloc(Unit, unitsFor(size)) catch return null;
    @as(*usize, @ptrCast(mem.ptr)).* = size;
    return @ptrCast(mem.ptr + 1);
}

pub export fn midi_free(ptr: ?*anyopaque) callconv(.c) void {
    allocator.free(units(ptr orelse return).mem);
}

pub export fn midi_realloc(ptr: ?*anyopaque, size: usize) callconv(.c) ?*anyopaque {
    const old = ptr orelse return midi_malloc(size);
    const fresh = midi_malloc(size) orelse return null;
    const old_size = units(old).size;
    const dst: [*]u8 = @ptrCast(fresh);
    const src: [*]const u8 = @ptrCast(old);
    @memcpy(dst[0..@min(old_size, size)], src[0..@min(old_size, size)]);
    midi_free(old);
    return fresh;
}
