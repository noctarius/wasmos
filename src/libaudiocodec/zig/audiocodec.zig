//! audiocodec.zig — Zig side of libaudiocodec (src/libaudiocodec/audiocodec.h):
//! the embedder functions the C decoders are built against, and a thin
//! binding over the C interface. A module lists this file and
//! src/libaudiocodec/audiocodec.c among its sources.
//!
//! Allocation is Zig's wasm allocator, which takes memory only through
//! `memory.grow`, so decoder state never lands in the window arena the kernel
//! maps transfer buffers into (docs/architecture/06-memory-management.md,
//! "Pinned VA Arena"). Memory is handed out in 16-byte, 16-aligned units; an
//! allocation's first unit holds its size, so the C-visible pointer stays
//! 16-byte aligned.
//!
//! The math functions carry the `audiocodec_` prefix on purpose: Zig lowers
//! `@sin`, `@exp` and the like on wasm32 to calls to the C symbols `sin`,
//! `exp`, ... from compiler_rt, so exporting those names from here would make
//! each one call itself.
const std = @import("std");

const allocator = std.heap.wasm_allocator;

const Unit = extern struct {
    bytes: [16]u8 align(16),
};
const HEADER: usize = @sizeOf(Unit);

/// Units for `size` bytes plus the header, or null when that overflows.
fn unitsFor(size: usize) ?usize {
    const total = std.math.add(usize, size, HEADER + HEADER - 1) catch return null;
    return total / HEADER;
}

/// The units of the allocation `ptr` (a pointer audiocodec_malloc returned)
/// and the size it was asked for.
fn units(ptr: *anyopaque) struct { mem: []Unit, size: usize } {
    const base: [*]Unit = @ptrFromInt(@intFromPtr(ptr) - HEADER);
    const size = @as(*const usize, @ptrCast(base)).*;
    return .{ .mem = base[0..unitsFor(size).?], .size = size };
}

pub export fn audiocodec_malloc(size: usize) callconv(.c) ?*anyopaque {
    const mem = allocator.alloc(Unit, unitsFor(size) orelse return null) catch return null;
    @as(*usize, @ptrCast(mem.ptr)).* = size;
    return @ptrCast(mem.ptr + 1);
}

pub export fn audiocodec_free(ptr: ?*anyopaque) callconv(.c) void {
    allocator.free(units(ptr orelse return).mem);
}

pub export fn audiocodec_realloc(ptr: ?*anyopaque, size: usize) callconv(.c) ?*anyopaque {
    const old = ptr orelse return audiocodec_malloc(size);
    const fresh = audiocodec_malloc(size) orelse return null;
    const n = @min(units(old).size, size);
    const dst: [*]u8 = @ptrCast(fresh);
    const src: [*]const u8 = @ptrCast(old);
    @memcpy(dst[0..n], src[0..n]);
    audiocodec_free(old);
    return fresh;
}

pub export fn audiocodec_sin(x: f64) callconv(.c) f64 {
    return @sin(x);
}

pub export fn audiocodec_cos(x: f64) callconv(.c) f64 {
    return @cos(x);
}

pub export fn audiocodec_exp(x: f64) callconv(.c) f64 {
    return @exp(x);
}

pub export fn audiocodec_log(x: f64) callconv(.c) f64 {
    return @log(x);
}

pub export fn audiocodec_pow(x: f64, y: f64) callconv(.c) f64 {
    return std.math.pow(f64, x, y);
}

pub export fn audiocodec_floor(x: f64) callconv(.c) f64 {
    return @floor(x);
}

pub export fn audiocodec_ldexp(x: f64, e: c_int) callconv(.c) f64 {
    return std.math.ldexp(x, @intCast(e));
}

pub const NONE: c_int = 0;
pub const VORBIS: c_int = 1;
pub const MP3: c_int = 2;
pub const FLAC: c_int = 3;
pub const PROBE_BYTES: usize = 4;

pub const Codec = opaque {};

extern fn audiocodec_probe(data: [*]const u8, len: usize) callconv(.c) c_int;
extern fn audiocodec_open(data: [*]const u8, len: usize, out: *?*Codec) callconv(.c) i32;
extern fn audiocodec_kind(codec: *const Codec) callconv(.c) c_int;
extern fn audiocodec_rate(codec: *const Codec) callconv(.c) u32;
extern fn audiocodec_channels(codec: *const Codec) callconv(.c) u32;
extern fn audiocodec_read(codec: *Codec, out: [*]i16, frames: usize) callconv(.c) usize;
extern fn audiocodec_close(codec: ?*Codec) callconv(.c) void;
extern fn audiocodec_length(codec: *Codec) callconv(.c) u64;
extern fn audiocodec_seek(codec: *Codec, frame: u64) callconv(.c) i32;

/// The format `data` starts with (VORBIS, MP3, FLAC), or NONE.
pub fn probe(data: []const u8) c_int {
    return audiocodec_probe(data.ptr, data.len);
}

/// Open a decoder on `data`, which must outlive it. The decoder, or the
/// packed WASMOS_ERR_AUDIO_CODEC_* code.
pub fn open(data: []const u8) union(enum) { ok: *Codec, err: i32 } {
    var codec: ?*Codec = null;
    const rc = audiocodec_open(data.ptr, data.len, &codec);
    if (rc != 0) return .{ .err = rc };
    return .{ .ok = codec.? };
}

pub fn kind(codec: *const Codec) c_int {
    return audiocodec_kind(codec);
}

pub fn rate(codec: *const Codec) u32 {
    return audiocodec_rate(codec);
}

pub fn channels(codec: *const Codec) u32 {
    return audiocodec_channels(codec);
}

/// Decode up to `out.len / channels` frames into `out`; the frames written,
/// 0 at the end of the stream.
pub fn read(codec: *Codec, out: []i16) usize {
    const ch = audiocodec_channels(codec);
    return audiocodec_read(codec, out.ptr, out.len / ch);
}

/// The stream's length in frames, 0 when it cannot be known.
pub fn length(codec: *Codec) u64 {
    return audiocodec_length(codec);
}

/// Continue decoding at `frame`; 0, or a packed WASMOS_ERR_AUDIO_CODEC_* code.
pub fn seek(codec: *Codec, frame: u64) i32 {
    return audiocodec_seek(codec, frame);
}

pub fn close(codec: ?*Codec) void {
    audiocodec_close(codec);
}
