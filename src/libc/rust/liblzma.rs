//! .xz compression of liblzma.wlp (wasmos/liblzma.h) for a Rust fixed-layout
//! main module that names liblzma.wlp in its manifest's [libraries] needed
//! (docs/architecture/41-dynamic-libraries.md, "Consumers in Other
//! Languages"). wasmos-rustc stages it beside the app, which declares it as a
//! sibling module (`mod liblzma;`). The functions are `env` imports the link
//! set binds to the library; wasmos/liblzma.h documents each. Every i32
//! result is 0, `END` (wasmos_lzma_step only) or a negative packed code
//! (WASMOS_ERR_LZMA_* in wasmos_status.rs).
#![allow(dead_code)]

/// Compression presets, as xz's -0..-9; `EXTREME`, or-ed into one, is xz -e.
pub const PRESET_MIN: u32 = 0;
pub const PRESET_DEFAULT: u32 = 6;
pub const PRESET_MAX: u32 = 9;
pub const EXTREME: u32 = 0x8000_0000;

/// The integrity check a compressor stores per block (WASMOS_LZMA_CHECK_*).
pub const CHECK_NONE: u32 = 0;
pub const CHECK_CRC32: u32 = 1;
pub const CHECK_CRC64: u32 = 4;
pub const CHECK_SHA256: u32 = 10;

/// A decoder's memory limit in bytes when the caller names none
/// (WASMOS_LZMA_MEMLIMIT_DEFAULT).
pub const MEMLIMIT_DEFAULT: u32 = 128 << 20;

/// What a stream step does with its input (WASMOS_LZMA_RUN, _FLUSH, _FINISH).
pub const RUN: u32 = 0;
pub const FLUSH: u32 = 1;
pub const FINISH: u32 = 2;

/// wasmos_lzma_step's answer once the stream has ended (WASMOS_LZMA_END).
pub const END: i32 = 1;

/// A compressing or decompressing stream.
#[repr(C)]
pub struct Stream {
    _private: [u8; 0],
}

unsafe extern "C" {
    pub fn wasmos_lzma_bound(len: u32) -> u32;
    pub fn wasmos_lzma_compress(
        preset: u32,
        check: u32,
        src: *const u8,
        len: u32,
        dst: *mut u8,
        cap: u32,
        out_len: *mut u32,
    ) -> i32;
    pub fn wasmos_lzma_decompress(
        src: *const u8,
        len: u32,
        dst: *mut u8,
        cap: u32,
        memlimit: u32,
        out_len: *mut u32,
    ) -> i32;
    pub fn wasmos_lzma_compress_new(preset: u32, check: u32, out: *mut *mut Stream) -> i32;
    pub fn wasmos_lzma_decompress_new(out: *mut *mut Stream) -> i32;
    pub fn wasmos_lzma_set_memlimit(stream: *mut Stream, memlimit: u32) -> i32;
    pub fn wasmos_lzma_free(stream: *mut Stream);
    pub fn wasmos_lzma_step(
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
