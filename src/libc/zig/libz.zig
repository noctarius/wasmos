//! libz.zig - deflate, zlib and gzip compression of libz.wlp
//! (wasmos/libz.h) for a Zig fixed-layout main module that names libz.wlp in
//! its manifest's [libraries] needed (docs/architecture/41-dynamic-libraries.md,
//! "Consumers in Other Languages"). The functions are `env` imports the link
//! set binds to the library; wasmos/libz.h documents each. Every i32 result is
//! 0, `end` (wasmos_z_step only) or a negative packed code (WASMOS_ERR_ZLIB_*
//! in wasmos_status.zig).
//!
//! A buffer the C API lets be empty is an optional pointer, null only with a
//! zero length.

/// Containers around the deflate data (WASMOS_Z_*); `auto` decompresses
/// zlib or gzip.
pub const deflate: u32 = 0;
pub const zlib: u32 = 1;
pub const gzip: u32 = 2;
pub const auto: u32 = 3;

/// Compression levels: 0 stores, 1 is the fastest, 9 the smallest.
pub const level_default: i32 = -1;
pub const level_max: i32 = 9;

/// What a stream step does with its input (WASMOS_Z_RUN, _FLUSH, _FINISH).
pub const run: u32 = 0;
pub const flush: u32 = 1;
pub const finish: u32 = 2;

/// wasmos_z_step's answer once the stream has ended (WASMOS_Z_END).
pub const end: i32 = 1;

/// A compressing or decompressing stream.
pub const Stream = opaque {};

pub extern fn wasmos_z_bound(format: u32, len: u32) callconv(.c) u32;
pub extern fn wasmos_z_compress(format: u32, level: i32, src: ?[*]const u8, len: u32, dst: ?[*]u8, cap: u32, out_len: *u32) callconv(.c) i32;
pub extern fn wasmos_z_decompress(format: u32, src: ?[*]const u8, len: u32, dst: ?[*]u8, cap: u32, out_len: *u32) callconv(.c) i32;
pub extern fn wasmos_z_crc32(crc: u32, buf: ?[*]const u8, len: u32) callconv(.c) u32;
pub extern fn wasmos_z_adler32(adler: u32, buf: ?[*]const u8, len: u32) callconv(.c) u32;
pub extern fn wasmos_z_deflate_new(format: u32, level: i32, out: *?*Stream) callconv(.c) i32;
pub extern fn wasmos_z_inflate_new(format: u32, out: *?*Stream) callconv(.c) i32;
pub extern fn wasmos_z_free(stream: ?*Stream) callconv(.c) void;
pub extern fn wasmos_z_step(stream: *Stream, src: ?[*]const u8, len: u32, consumed: *u32, dst: ?[*]u8, cap: u32, produced: *u32, flush_mode: u32) callconv(.c) i32;
