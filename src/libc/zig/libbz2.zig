//! libbz2.zig - bzip2 compression of libbz2.wlp (wasmos/libbz2.h) for a Zig
//! fixed-layout main module that names libbz2.wlp in its manifest's
//! [libraries] needed (docs/architecture/41-dynamic-libraries.md, "Consumers
//! in Other Languages"). The functions are `env` imports the link set binds
//! to the library; wasmos/libbz2.h documents each. Every i32 result is 0,
//! `end` (wasmos_bz2_step only) or a negative packed code
//! (WASMOS_ERR_BZIP2_* in wasmos_status.zig).
//!
//! A buffer the C API lets be empty is an optional pointer, null only with a
//! zero length.

/// Compression levels: the block size in units of 100 000 bytes; 9 is
/// bzip2's default. Also the bounds of wasmos_bz2_set_block_max.
pub const level_min: i32 = 1;
pub const level_default: i32 = 9;
pub const level_max: i32 = 9;

/// wasmos_bz2_decompress_new's flag for libbzip2's small-memory decoder
/// (WASMOS_BZ2_SMALL).
pub const small: u32 = 1;

/// What a stream step does with its input (WASMOS_BZ2_RUN, _FLUSH, _FINISH).
pub const run: u32 = 0;
pub const flush: u32 = 1;
pub const finish: u32 = 2;

/// wasmos_bz2_step's answer once the stream has ended (WASMOS_BZ2_END).
pub const end: i32 = 1;

/// A compressing or decompressing stream.
pub const Stream = opaque {};

pub extern fn wasmos_bz2_bound(len: u32) callconv(.c) u32;
pub extern fn wasmos_bz2_compress(level: i32, src: ?[*]const u8, len: u32, dst: ?[*]u8, cap: u32, out_len: *u32) callconv(.c) i32;
pub extern fn wasmos_bz2_decompress(src: ?[*]const u8, len: u32, dst: ?[*]u8, cap: u32, out_len: *u32) callconv(.c) i32;
pub extern fn wasmos_bz2_compress_new(level: i32, out: *?*Stream) callconv(.c) i32;
pub extern fn wasmos_bz2_decompress_new(flags: u32, out: *?*Stream) callconv(.c) i32;
pub extern fn wasmos_bz2_set_block_max(stream: *Stream, level: u32) callconv(.c) i32;
pub extern fn wasmos_bz2_free(stream: ?*Stream) callconv(.c) void;
pub extern fn wasmos_bz2_step(stream: *Stream, src: ?[*]const u8, len: u32, consumed: *u32, dst: ?[*]u8, cap: u32, produced: *u32, mode: u32) callconv(.c) i32;
