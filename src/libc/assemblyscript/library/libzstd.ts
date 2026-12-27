// libzstd.ts - Zstandard compression of libzstd.wlp (wasmos/libzstd.h) for
// an AssemblyScript fixed-layout main module that names libzstd.wlp in its
// manifest's [libraries] needed (docs/architecture/41-dynamic-libraries.md,
// "Consumers in Other Languages"). wasmos-asc stages it only for such a
// module, and only when the SDK carries libzstd.wlp; the module imports it
// as "./libzstd". Each function is an `env` import the link set binds to the
// library; wasmos/libzstd.h documents each. Pointers are linear-memory
// addresses; `out` is the address of a usize handle (a u64 for
// zstdContentSize), `outLen`, `consumed` and `produced` the addresses of u32
// values. Every i32 result is 0, ZSTD_END (zstdStep only) or a negative
// packed code (WASMOS_ERR_ZSTD_* in wasmos_status.ts).

// Compression levels: 1 is the fastest positive level, 22 the smallest
// output; negative levels are faster still. ZSTD_LEVEL_DEFAULT is zstd's 3.
export const ZSTD_LEVEL_DEFAULT: i32 = 0;
export const ZSTD_LEVEL_MIN: i32 = -131072;
export const ZSTD_LEVEL_MAX: i32 = 22;

// What a stream step does with its input (WASMOS_ZSTD_RUN, _FLUSH, _FINISH).
export const ZSTD_RUN: u32 = 0;
export const ZSTD_FLUSH: u32 = 1;
export const ZSTD_FINISH: u32 = 2;

// zstdStep's answer once the frame has ended (WASMOS_ZSTD_END).
export const ZSTD_END: i32 = 1;

// The base-2 logarithms of the window sizes a decompressing stream accepts
// (zstdSetWindowMax): 1 KiB to 1 GiB, 128 MiB by default.
export const ZSTD_WINDOW_LOG_MIN: u32 = 10;
export const ZSTD_WINDOW_LOG_DEFAULT: u32 = 27;
export const ZSTD_WINDOW_LOG_MAX: u32 = 30;


@external("env", "wasmos_zstd_bound")
export declare function zstdBound(len: u32): u32;


@external("env", "wasmos_zstd_compress")
export declare function zstdCompress(
    level: i32,
    src: usize,
    len: u32,
    dst: usize,
    cap: u32,
    outLen: usize,
): i32;


@external("env", "wasmos_zstd_decompress")
export declare function zstdDecompress(
    src: usize,
    len: u32,
    dst: usize,
    cap: u32,
    outLen: usize,
): i32;


@external("env", "wasmos_zstd_content_size")
export declare function zstdContentSize(src: usize, len: u32, out: usize): i32;


@external("env", "wasmos_zstd_frame_length")
export declare function zstdFrameLength(src: usize, len: u32, out: usize): i32;


@external("env", "wasmos_zstd_compress_new")
export declare function zstdCompressNew(level: i32, out: usize): i32;


@external("env", "wasmos_zstd_decompress_new")
export declare function zstdDecompressNew(out: usize): i32;


@external("env", "wasmos_zstd_set_window_max")
export declare function zstdSetWindowMax(stream: usize, windowLog: u32): i32;


@external("env", "wasmos_zstd_free")
export declare function zstdFree(stream: usize): void;


@external("env", "wasmos_zstd_step")
export declare function zstdStep(
    stream: usize,
    src: usize,
    len: u32,
    consumed: usize,
    dst: usize,
    cap: u32,
    produced: usize,
    mode: u32,
): i32;
