//! Zstandard compression of libzstd.wlp (wasmos/libzstd.h) for a Rust
//! fixed-layout main module that names libzstd.wlp in its manifest's
//! [libraries] needed (docs/architecture/41-dynamic-libraries.md, "Consumers
//! in Other Languages"). wasmos-rustc stages it beside the app, which
//! declares it as a sibling module (`mod libzstd;`). The functions are `env`
//! imports the link set binds to the library; wasmos/libzstd.h documents
//! each. Every i32 result is 0, `END` (wasmos_zstd_step only) or a negative
//! packed code (WASMOS_ERR_ZSTD_* in wasmos_status.rs).
#![allow(dead_code)]

/// Compression levels: 1 is the fastest positive level, 22 the smallest
/// output; negative levels are faster still. `LEVEL_DEFAULT` is zstd's 3.
pub const LEVEL_DEFAULT: i32 = 0;
pub const LEVEL_MIN: i32 = -131072;
pub const LEVEL_MAX: i32 = 22;

/// What a stream step does with its input (WASMOS_ZSTD_RUN, _FLUSH, _FINISH).
pub const RUN: u32 = 0;
pub const FLUSH: u32 = 1;
pub const FINISH: u32 = 2;

/// wasmos_zstd_step's answer once the frame has ended (WASMOS_ZSTD_END).
pub const END: i32 = 1;

/// The base-2 logarithms of the window sizes a decompressing stream accepts
/// (wasmos_zstd_set_window_max): 1 KiB to 1 GiB, 128 MiB by default.
pub const WINDOW_LOG_MIN: u32 = 10;
pub const WINDOW_LOG_DEFAULT: u32 = 27;
pub const WINDOW_LOG_MAX: u32 = 30;

/// A compressing or decompressing stream.
#[repr(C)]
pub struct Stream {
    _private: [u8; 0],
}

unsafe extern "C" {
    pub fn wasmos_zstd_bound(len: u32) -> u32;
    pub fn wasmos_zstd_compress(
        level: i32,
        src: *const u8,
        len: u32,
        dst: *mut u8,
        cap: u32,
        out_len: *mut u32,
    ) -> i32;
    pub fn wasmos_zstd_decompress(
        src: *const u8,
        len: u32,
        dst: *mut u8,
        cap: u32,
        out_len: *mut u32,
    ) -> i32;
    pub fn wasmos_zstd_content_size(src: *const u8, len: u32, out: *mut u64) -> i32;
    pub fn wasmos_zstd_frame_length(src: *const u8, len: u32, out: *mut u32) -> i32;
    pub fn wasmos_zstd_compress_new(level: i32, out: *mut *mut Stream) -> i32;
    pub fn wasmos_zstd_decompress_new(out: *mut *mut Stream) -> i32;
    pub fn wasmos_zstd_set_window_max(stream: *mut Stream, window_log: u32) -> i32;
    pub fn wasmos_zstd_free(stream: *mut Stream);
    pub fn wasmos_zstd_step(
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
