//! bzip2 compression of libbz2.wlp (wasmos/libbz2.h) for a Rust fixed-layout
//! main module that names libbz2.wlp in its manifest's [libraries] needed
//! (docs/architecture/41-dynamic-libraries.md, "Consumers in Other
//! Languages"). wasmos-rustc stages it beside the app, which declares it as a
//! sibling module (`mod libbz2;`). The functions are `env` imports the link
//! set binds to the library; wasmos/libbz2.h documents each. Every i32
//! result is 0, `END` (wasmos_bz2_step only) or a negative packed code
//! (WASMOS_ERR_BZIP2_* in wasmos_status.rs).
#![allow(dead_code)]

/// Compression levels: the block size in units of 100 000 bytes; 9 is
/// bzip2's default. Also the bounds of wasmos_bz2_set_block_max.
pub const LEVEL_MIN: i32 = 1;
pub const LEVEL_DEFAULT: i32 = 9;
pub const LEVEL_MAX: i32 = 9;

/// wasmos_bz2_decompress_new's flag for libbzip2's small-memory decoder
/// (WASMOS_BZ2_SMALL).
pub const SMALL: u32 = 1;

/// What a stream step does with its input (WASMOS_BZ2_RUN, _FLUSH, _FINISH).
pub const RUN: u32 = 0;
pub const FLUSH: u32 = 1;
pub const FINISH: u32 = 2;

/// wasmos_bz2_step's answer once the stream has ended (WASMOS_BZ2_END).
pub const END: i32 = 1;

/// A compressing or decompressing stream.
#[repr(C)]
pub struct Stream {
    _private: [u8; 0],
}

unsafe extern "C" {
    pub fn wasmos_bz2_bound(len: u32) -> u32;
    pub fn wasmos_bz2_compress(
        level: i32,
        src: *const u8,
        len: u32,
        dst: *mut u8,
        cap: u32,
        out_len: *mut u32,
    ) -> i32;
    pub fn wasmos_bz2_decompress(
        src: *const u8,
        len: u32,
        dst: *mut u8,
        cap: u32,
        out_len: *mut u32,
    ) -> i32;
    pub fn wasmos_bz2_compress_new(level: i32, out: *mut *mut Stream) -> i32;
    pub fn wasmos_bz2_decompress_new(flags: u32, out: *mut *mut Stream) -> i32;
    pub fn wasmos_bz2_set_block_max(stream: *mut Stream, level: u32) -> i32;
    pub fn wasmos_bz2_free(stream: *mut Stream);
    pub fn wasmos_bz2_step(
        stream: *mut Stream,
        src: *const u8,
        len: u32,
        consumed: *mut u32,
        dst: *mut u8,
        cap: u32,
        produced: *mut u32,
        mode: u32,
    ) -> i32;
}
