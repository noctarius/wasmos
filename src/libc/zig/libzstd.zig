//! libzstd.zig - Zstandard compression of libzstd.wlp (wasmos/libzstd.h)
//! for a Zig fixed-layout main module that names libzstd.wlp in its
//! manifest's [libraries] needed (docs/architecture/41-dynamic-libraries.md,
//! "Consumers in Other Languages"). The functions are `env` imports the link
//! set binds to the library; wasmos/libzstd.h documents each. Every i32
//! result is 0, `end` (wasmos_zstd_step only) or a negative packed code
//! (WASMOS_ERR_ZSTD_* in wasmos_status.zig).
//!
//! A buffer the C API lets be empty is an optional pointer, null only with a
//! zero length.

/// Compression levels: 1 is the fastest positive level, 22 the smallest
/// output; negative levels are faster still. `level_default` is zstd's 3.
pub const level_default: i32 = 0;
pub const level_min: i32 = -131072;
pub const level_max: i32 = 22;

/// What a stream step does with its input (WASMOS_ZSTD_RUN, _FLUSH, _FINISH).
pub const run: u32 = 0;
pub const flush: u32 = 1;
pub const finish: u32 = 2;

/// wasmos_zstd_step's answer once the frame has ended (WASMOS_ZSTD_END).
pub const end: i32 = 1;

/// The base-2 logarithms of the window sizes a decompressing stream accepts
/// (wasmos_zstd_set_window_max): 1 KiB to 1 GiB, 128 MiB by default.
pub const window_log_min: u32 = 10;
pub const window_log_default: u32 = 27;
pub const window_log_max: u32 = 30;

/// A compressing or decompressing stream.
pub const Stream = opaque {};

pub extern fn wasmos_zstd_bound(len: u32) callconv(.c) u32;
pub extern fn wasmos_zstd_compress(level: i32, src: ?[*]const u8, len: u32, dst: ?[*]u8, cap: u32, out_len: *u32) callconv(.c) i32;
pub extern fn wasmos_zstd_decompress(src: ?[*]const u8, len: u32, dst: ?[*]u8, cap: u32, out_len: *u32) callconv(.c) i32;
pub extern fn wasmos_zstd_content_size(src: ?[*]const u8, len: u32, out: *u64) callconv(.c) i32;
pub extern fn wasmos_zstd_frame_length(src: ?[*]const u8, len: u32, out: *u32) callconv(.c) i32;
pub extern fn wasmos_zstd_compress_new(level: i32, out: *?*Stream) callconv(.c) i32;
pub extern fn wasmos_zstd_decompress_new(out: *?*Stream) callconv(.c) i32;
pub extern fn wasmos_zstd_set_window_max(stream: *Stream, window_log: u32) callconv(.c) i32;
pub extern fn wasmos_zstd_free(stream: ?*Stream) callconv(.c) void;
pub extern fn wasmos_zstd_step(stream: *Stream, src: ?[*]const u8, len: u32, consumed: *u32, dst: ?[*]u8, cap: u32, produced: *u32, mode: u32) callconv(.c) i32;
