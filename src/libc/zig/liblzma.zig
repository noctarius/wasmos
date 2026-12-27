//! liblzma.zig - .xz compression of liblzma.wlp (wasmos/liblzma.h) for a Zig
//! fixed-layout main module that names liblzma.wlp in its manifest's
//! [libraries] needed (docs/architecture/41-dynamic-libraries.md, "Consumers
//! in Other Languages"). The functions are `env` imports the link set binds
//! to the library; wasmos/liblzma.h documents each. Every i32 result is 0,
//! `end` (wasmos_lzma_step only) or a negative packed code
//! (WASMOS_ERR_LZMA_* in wasmos_status.zig).
//!
//! A buffer the C API lets be empty is an optional pointer, null only with a
//! zero length.

/// Compression presets, as xz's -0..-9; `extreme`, or-ed into one, is xz -e.
pub const preset_min: u32 = 0;
pub const preset_default: u32 = 6;
pub const preset_max: u32 = 9;
pub const extreme: u32 = 0x80000000;

/// The integrity check a compressor stores per block (WASMOS_LZMA_CHECK_*).
pub const check_none: u32 = 0;
pub const check_crc32: u32 = 1;
pub const check_crc64: u32 = 4;
pub const check_sha256: u32 = 10;

/// A decoder's memory limit in bytes when the caller names none
/// (WASMOS_LZMA_MEMLIMIT_DEFAULT).
pub const memlimit_default: u32 = 128 << 20;

/// What a stream step does with its input (WASMOS_LZMA_RUN, _FLUSH, _FINISH).
pub const run: u32 = 0;
pub const flush: u32 = 1;
pub const finish: u32 = 2;

/// wasmos_lzma_step's answer once the stream has ended (WASMOS_LZMA_END).
pub const end: i32 = 1;

/// A compressing or decompressing stream.
pub const Stream = opaque {};

pub extern fn wasmos_lzma_bound(len: u32) callconv(.c) u32;
pub extern fn wasmos_lzma_compress(preset: u32, check: u32, src: ?[*]const u8, len: u32, dst: ?[*]u8, cap: u32, out_len: *u32) callconv(.c) i32;
pub extern fn wasmos_lzma_decompress(src: ?[*]const u8, len: u32, dst: ?[*]u8, cap: u32, memlimit: u32, out_len: *u32) callconv(.c) i32;
pub extern fn wasmos_lzma_compress_new(preset: u32, check: u32, out: *?*Stream) callconv(.c) i32;
pub extern fn wasmos_lzma_decompress_new(out: *?*Stream) callconv(.c) i32;
pub extern fn wasmos_lzma_set_memlimit(stream: *Stream, memlimit: u32) callconv(.c) i32;
pub extern fn wasmos_lzma_free(stream: ?*Stream) callconv(.c) void;
pub extern fn wasmos_lzma_step(stream: *Stream, src: ?[*]const u8, len: u32, consumed: *u32, dst: ?[*]u8, cap: u32, produced: *u32, mode: u32) callconv(.c) i32;
