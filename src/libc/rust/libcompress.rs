//! Compression and zip archives of libcompress.wlp (wasmos/libcompress.h) for
//! a Rust fixed-layout main module that names libcompress.wlp in its
//! manifest's [libraries] needed (docs/architecture/41-dynamic-libraries.md,
//! "Consumers in Other Languages"). wasmos-rustc stages it beside the app,
//! which declares it as a sibling module (`mod libcompress;`). The functions
//! are `env` imports the link set binds to the library;
//! wasmos/libcompress.h documents each. Every i32 result is 0, `END`
//! (wasmos_compress_step and wasmos_compress_zip_entry_read only), a method
//! (wasmos_compress_detect only) or a negative packed code
//! (WASMOS_ERR_COMPRESS_* in wasmos_status.rs).
#![allow(dead_code)]

/// A stream's method (WASMOS_COMPRESS_*); `AUTO` decodes only.
pub const AUTO: u32 = 0;
pub const DEFLATE: u32 = 1;
pub const ZLIB: u32 = 2;
pub const GZIP: u32 = 3;
pub const ZSTD: u32 = 4;
pub const BZIP2: u32 = 5;
pub const XZ: u32 = 6;
pub const LZMA: u32 = 7;

/// A stream's direction.
pub const ENCODE: u32 = 0;
pub const DECODE: u32 = 1;

/// The method's own default level (WASMOS_COMPRESS_LEVEL_DEFAULT).
pub const LEVEL_DEFAULT: i32 = i32::MIN;

/// A decoder's memory limit in bytes (WASMOS_COMPRESS_LIMIT_*).
pub const LIMIT_DEFAULT: u32 = 128 << 20;
pub const LIMIT_MIN: u32 = 1 << 20;

/// What a stream step does with its input.
pub const RUN: u32 = 0;
pub const FLUSH: u32 = 1;
pub const FINISH: u32 = 2;

/// The answer once a stream or zip entry has ended (WASMOS_COMPRESS_END).
pub const END: i32 = 1;

/// Zip compression methods (APPNOTE 4.4.5).
pub const ZIP_STORE: u32 = 0;
pub const ZIP_DEFLATE: u32 = 8;
pub const ZIP_BZIP2: u32 = 12;
pub const ZIP_LZMA: u32 = 14;
pub const ZIP_ZSTD: u32 = 93;
pub const ZIP_XZ: u32 = 95;

/// wasmos_compress_zip_stat's flags.
pub const ZIP_DIR: u32 = 1;
pub const ZIP_SYMLINK: u32 = 2;
pub const ZIP_ENCRYPTED: u32 = 4;

/// A compressing or decompressing stream.
#[repr(C)]
pub struct Stream {
    _private: [u8; 0],
}

/// A zip archive, read or being written.
#[repr(C)]
pub struct Zip {
    _private: [u8; 0],
}

unsafe extern "C" {
    pub fn wasmos_compress_methods() -> u32;
    pub fn wasmos_compress_detect(buf: *const u8, len: u32) -> i32;
    pub fn wasmos_compress_bound(method: u32, len: u32) -> u32;
    pub fn wasmos_compress_compress(
        method: u32,
        level: i32,
        src: *const u8,
        len: u32,
        dst: *mut u8,
        cap: u32,
        out_len: *mut u32,
    ) -> i32;
    pub fn wasmos_compress_decompress(
        method: u32,
        src: *const u8,
        len: u32,
        dst: *mut u8,
        cap: u32,
        out_len: *mut u32,
    ) -> i32;
    pub fn wasmos_compress_new(
        method: u32,
        direction: u32,
        level: i32,
        out: *mut *mut Stream,
    ) -> i32;
    pub fn wasmos_compress_set_limit(stream: *mut Stream, limit: u32) -> i32;
    pub fn wasmos_compress_method(stream: *const Stream, out: *mut u32) -> i32;
    pub fn wasmos_compress_free(stream: *mut Stream);
    pub fn wasmos_compress_step(
        stream: *mut Stream,
        src: *const u8,
        len: u32,
        consumed: *mut u32,
        dst: *mut u8,
        cap: u32,
        produced: *mut u32,
        mode: u32,
    ) -> i32;

    pub fn wasmos_compress_zip_open(data: *const u8, len: u32, out: *mut *mut Zip) -> i32;
    pub fn wasmos_compress_zip_open_path(path: *const u8, path_len: u32, out: *mut *mut Zip)
        -> i32;
    pub fn wasmos_compress_zip_create(out: *mut *mut Zip) -> i32;
    pub fn wasmos_compress_zip_create_path(
        path: *const u8,
        path_len: u32,
        out: *mut *mut Zip,
    ) -> i32;
    pub fn wasmos_compress_zip_set_limit(zip: *mut Zip, limit: u32) -> i32;
    pub fn wasmos_compress_zip_free(zip: *mut Zip);
    pub fn wasmos_compress_zip_count(zip: *const Zip, out: *mut u32) -> i32;
    pub fn wasmos_compress_zip_find(
        zip: *const Zip,
        name: *const u8,
        len: u32,
        index: *mut u32,
    ) -> i32;
    pub fn wasmos_compress_zip_name(
        zip: *const Zip,
        index: u32,
        out: *mut u8,
        cap: u32,
        out_len: *mut u32,
    ) -> i32;
    pub fn wasmos_compress_zip_stat(
        zip: *const Zip,
        index: u32,
        size: *mut u64,
        compressed_size: *mut u64,
        method: *mut u32,
        crc32: *mut u32,
        mtime: *mut i64,
        flags: *mut u32,
    ) -> i32;
    pub fn wasmos_compress_zip_read(
        zip: *mut Zip,
        index: u32,
        dst: *mut u8,
        cap: u32,
        out_len: *mut u32,
    ) -> i32;
    pub fn wasmos_compress_zip_entry_open(zip: *mut Zip, index: u32) -> i32;
    pub fn wasmos_compress_zip_entry_read(
        zip: *mut Zip,
        dst: *mut u8,
        cap: u32,
        produced: *mut u32,
    ) -> i32;
    pub fn wasmos_compress_zip_entry_close(zip: *mut Zip);
    pub fn wasmos_compress_zip_extract(
        zip: *mut Zip,
        index: u32,
        dir: *const u8,
        dir_len: u32,
    ) -> i32;
    pub fn wasmos_compress_zip_add(
        zip: *mut Zip,
        name: *const u8,
        name_len: u32,
        data: *const u8,
        len: u32,
        method: u32,
        level: i32,
        mtime: i64,
    ) -> i32;
    pub fn wasmos_compress_zip_finish(zip: *mut Zip) -> i32;
    pub fn wasmos_compress_zip_data(zip: *const Zip, data: *mut *const u8, len: *mut u32) -> i32;
}
