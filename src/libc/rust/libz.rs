//! Deflate, zlib and gzip compression of libz.wlp (wasmos/libz.h) for a Rust
//! fixed-layout main module that names libz.wlp in its manifest's [libraries]
//! needed (docs/architecture/41-dynamic-libraries.md, "Consumers in Other
//! Languages"). wasmos-rustc stages it beside the app, which declares it as a
//! sibling module (`mod libz;`). The functions are `env` imports the link set
//! binds to the library; wasmos/libz.h documents each. Every i32 result is 0,
//! `END` (wasmos_z_step only) or a negative packed code (WASMOS_ERR_ZLIB_* in
//! wasmos_status.rs).
#![allow(dead_code)]

/// Containers around the deflate data (WASMOS_Z_*); `AUTO` decompresses zlib
/// or gzip.
pub const DEFLATE: u32 = 0;
pub const ZLIB: u32 = 1;
pub const GZIP: u32 = 2;
pub const AUTO: u32 = 3;

/// Compression levels: 0 stores, 1 is the fastest, 9 the smallest.
pub const LEVEL_DEFAULT: i32 = -1;
pub const LEVEL_MAX: i32 = 9;

/// What a stream step does with its input (WASMOS_Z_RUN, _FLUSH, _FINISH).
pub const RUN: u32 = 0;
pub const FLUSH: u32 = 1;
pub const FINISH: u32 = 2;

/// wasmos_z_step's answer once the stream has ended (WASMOS_Z_END).
pub const END: i32 = 1;

/// A compressing or decompressing stream.
#[repr(C)]
pub struct Stream {
    _private: [u8; 0],
}

unsafe extern "C" {
    pub fn wasmos_z_bound(format: u32, len: u32) -> u32;
    pub fn wasmos_z_compress(
        format: u32,
        level: i32,
        src: *const u8,
        len: u32,
        dst: *mut u8,
        cap: u32,
        out_len: *mut u32,
    ) -> i32;
    pub fn wasmos_z_decompress(
        format: u32,
        src: *const u8,
        len: u32,
        dst: *mut u8,
        cap: u32,
        out_len: *mut u32,
    ) -> i32;
    pub fn wasmos_z_crc32(crc: u32, buf: *const u8, len: u32) -> u32;
    pub fn wasmos_z_adler32(adler: u32, buf: *const u8, len: u32) -> u32;
    pub fn wasmos_z_deflate_new(format: u32, level: i32, out: *mut *mut Stream) -> i32;
    pub fn wasmos_z_inflate_new(format: u32, out: *mut *mut Stream) -> i32;
    pub fn wasmos_z_free(stream: *mut Stream);
    pub fn wasmos_z_step(
        stream: *mut Stream,
        src: *const u8,
        len: u32,
        consumed: *mut u32,
        dst: *mut u8,
        cap: u32,
        produced: *mut u32,
        flush: u32,
    ) -> i32;
}
