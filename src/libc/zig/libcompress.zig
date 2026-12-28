//! libcompress.zig - compression and zip archives of libcompress.wlp
//! (wasmos/libcompress.h) for a Zig fixed-layout main module that names
//! libcompress.wlp in its manifest's [libraries] needed
//! (docs/architecture/41-dynamic-libraries.md, "Consumers in Other
//! Languages"). The functions are `env` imports the link set binds to the
//! library; wasmos/libcompress.h documents each. Every i32 result is 0,
//! `end` (wasmos_compress_step and wasmos_compress_zip_entry_read only), a
//! method (wasmos_compress_detect only) or a negative packed code
//! (WASMOS_ERR_COMPRESS_* in wasmos_status.zig).
//!
//! A buffer the C API lets be empty is an optional pointer, null only with a
//! zero length.

/// A stream's method (WASMOS_COMPRESS_*); `auto` decodes only.
pub const auto: u32 = 0;
pub const deflate: u32 = 1;
pub const zlib: u32 = 2;
pub const gzip: u32 = 3;
pub const zstd: u32 = 4;
pub const bzip2: u32 = 5;
pub const xz: u32 = 6;
pub const lzma: u32 = 7;

/// A stream's direction.
pub const encode: u32 = 0;
pub const decode: u32 = 1;

/// The method's own default level (WASMOS_COMPRESS_LEVEL_DEFAULT).
pub const level_default: i32 = -2147483647 - 1;

/// A decoder's memory limit in bytes (WASMOS_COMPRESS_LIMIT_*).
pub const limit_default: u32 = 128 << 20;
pub const limit_min: u32 = 1 << 20;

/// What a stream step does with its input.
pub const run: u32 = 0;
pub const flush: u32 = 1;
pub const finish: u32 = 2;

/// The answer once a stream or zip entry has ended (WASMOS_COMPRESS_END).
pub const end: i32 = 1;

/// Zip compression methods (APPNOTE 4.4.5).
pub const zip_store: u32 = 0;
pub const zip_deflate: u32 = 8;
pub const zip_bzip2: u32 = 12;
pub const zip_lzma: u32 = 14;
pub const zip_zstd: u32 = 93;
pub const zip_xz: u32 = 95;

/// wasmos_compress_zip_stat's flags.
pub const zip_dir: u32 = 1;
pub const zip_symlink: u32 = 2;
pub const zip_encrypted: u32 = 4;

/// A compressing or decompressing stream.
pub const Stream = opaque {};
/// A zip archive, read or being written.
pub const Zip = opaque {};

pub extern fn wasmos_compress_methods() callconv(.c) u32;
pub extern fn wasmos_compress_detect(buf: ?[*]const u8, len: u32) callconv(.c) i32;
pub extern fn wasmos_compress_bound(method: u32, len: u32) callconv(.c) u32;
pub extern fn wasmos_compress_compress(method: u32, level: i32, src: ?[*]const u8, len: u32, dst: ?[*]u8, cap: u32, out_len: *u32) callconv(.c) i32;
pub extern fn wasmos_compress_decompress(method: u32, src: ?[*]const u8, len: u32, dst: ?[*]u8, cap: u32, out_len: *u32) callconv(.c) i32;
pub extern fn wasmos_compress_new(method: u32, direction: u32, level: i32, out: *?*Stream) callconv(.c) i32;
pub extern fn wasmos_compress_set_limit(stream: *Stream, limit: u32) callconv(.c) i32;
pub extern fn wasmos_compress_method(stream: *const Stream, out: *u32) callconv(.c) i32;
pub extern fn wasmos_compress_free(stream: ?*Stream) callconv(.c) void;
pub extern fn wasmos_compress_step(stream: *Stream, src: ?[*]const u8, len: u32, consumed: *u32, dst: ?[*]u8, cap: u32, produced: *u32, mode: u32) callconv(.c) i32;

pub extern fn wasmos_compress_zip_open(data: ?[*]const u8, len: u32, out: *?*Zip) callconv(.c) i32;
pub extern fn wasmos_compress_zip_open_path(path: [*]const u8, path_len: u32, out: *?*Zip) callconv(.c) i32;
pub extern fn wasmos_compress_zip_create(out: *?*Zip) callconv(.c) i32;
pub extern fn wasmos_compress_zip_create_path(path: [*]const u8, path_len: u32, out: *?*Zip) callconv(.c) i32;
pub extern fn wasmos_compress_zip_set_limit(zip: *Zip, limit: u32) callconv(.c) i32;
pub extern fn wasmos_compress_zip_free(zip: ?*Zip) callconv(.c) void;
pub extern fn wasmos_compress_zip_count(zip: *const Zip, out: *u32) callconv(.c) i32;
pub extern fn wasmos_compress_zip_find(zip: *const Zip, name: ?[*]const u8, len: u32, index: *u32) callconv(.c) i32;
pub extern fn wasmos_compress_zip_name(zip: *const Zip, index: u32, out: ?[*]u8, cap: u32, out_len: *u32) callconv(.c) i32;
pub extern fn wasmos_compress_zip_stat(zip: *const Zip, index: u32, size: ?*u64, compressed_size: ?*u64, method: ?*u32, crc32: ?*u32, mtime: ?*i64, flags: ?*u32) callconv(.c) i32;
pub extern fn wasmos_compress_zip_read(zip: *Zip, index: u32, dst: ?[*]u8, cap: u32, out_len: *u32) callconv(.c) i32;
pub extern fn wasmos_compress_zip_entry_open(zip: *Zip, index: u32) callconv(.c) i32;
pub extern fn wasmos_compress_zip_entry_read(zip: *Zip, dst: ?[*]u8, cap: u32, produced: *u32) callconv(.c) i32;
pub extern fn wasmos_compress_zip_entry_close(zip: *Zip) callconv(.c) void;
pub extern fn wasmos_compress_zip_extract(zip: *Zip, index: u32, dir: [*]const u8, dir_len: u32) callconv(.c) i32;
pub extern fn wasmos_compress_zip_add(zip: *Zip, name: [*]const u8, name_len: u32, data: ?[*]const u8, len: u32, method: u32, level: i32, mtime: i64) callconv(.c) i32;
pub extern fn wasmos_compress_zip_finish(zip: *Zip) callconv(.c) i32;
pub extern fn wasmos_compress_zip_data(zip: *const Zip, data: *?[*]const u8, len: *u32) callconv(.c) i32;
