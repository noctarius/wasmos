// liblzma.ts - .xz compression of liblzma.wlp (wasmos/liblzma.h) for an
// AssemblyScript fixed-layout main module that names liblzma.wlp in its
// manifest's [libraries] needed (docs/architecture/41-dynamic-libraries.md,
// "Consumers in Other Languages"). wasmos-asc stages it only for such a
// module, and only when the SDK carries liblzma.wlp; the module imports it
// as "./liblzma". Each function is an `env` import the link set binds to the
// library; wasmos/liblzma.h documents each. Pointers are linear-memory
// addresses; `out` is the address of a usize handle, `outLen`, `consumed`
// and `produced` the addresses of u32 values. Every i32 result is 0,
// LZMA_END (lzmaStep only) or a negative packed code (WASMOS_ERR_LZMA_* in
// wasmos_status.ts).

// Compression presets, as xz's -0..-9; LZMA_EXTREME, or-ed into one, is
// xz -e.
export const LZMA_PRESET_MIN: u32 = 0;
export const LZMA_PRESET_DEFAULT: u32 = 6;
export const LZMA_PRESET_MAX: u32 = 9;
export const LZMA_EXTREME: u32 = 0x80000000;

// The integrity check a compressor stores per block (WASMOS_LZMA_CHECK_*).
export const LZMA_CHECK_NONE: u32 = 0;
export const LZMA_CHECK_CRC32: u32 = 1;
export const LZMA_CHECK_CRC64: u32 = 4;
export const LZMA_CHECK_SHA256: u32 = 10;

// A decoder's memory limit in bytes when the caller names none
// (WASMOS_LZMA_MEMLIMIT_DEFAULT).
export const LZMA_MEMLIMIT_DEFAULT: u32 = 128 << 20;

// What a stream step does with its input (WASMOS_LZMA_RUN, _FLUSH, _FINISH).
export const LZMA_RUN: u32 = 0;
export const LZMA_FLUSH: u32 = 1;
export const LZMA_FINISH: u32 = 2;

// lzmaStep's answer once the stream has ended (WASMOS_LZMA_END).
export const LZMA_END: i32 = 1;


@external("env", "wasmos_lzma_bound")
export declare function lzmaBound(len: u32): u32;


@external("env", "wasmos_lzma_compress")
export declare function lzmaCompress(
    preset: u32,
    check: u32,
    src: usize,
    len: u32,
    dst: usize,
    cap: u32,
    outLen: usize,
): i32;


@external("env", "wasmos_lzma_decompress")
export declare function lzmaDecompress(
    src: usize,
    len: u32,
    dst: usize,
    cap: u32,
    memlimit: u32,
    outLen: usize,
): i32;


@external("env", "wasmos_lzma_compress_new")
export declare function lzmaCompressNew(preset: u32, check: u32, out: usize): i32;


@external("env", "wasmos_lzma_decompress_new")
export declare function lzmaDecompressNew(out: usize): i32;


@external("env", "wasmos_lzma_set_memlimit")
export declare function lzmaSetMemlimit(stream: usize, memlimit: u32): i32;


@external("env", "wasmos_lzma_free")
export declare function lzmaFree(stream: usize): void;


@external("env", "wasmos_lzma_step")
export declare function lzmaStep(
    stream: usize,
    src: usize,
    len: u32,
    consumed: usize,
    dst: usize,
    cap: u32,
    produced: usize,
    mode: u32,
): i32;
