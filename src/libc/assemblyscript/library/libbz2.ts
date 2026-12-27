// libbz2.ts - bzip2 compression of libbz2.wlp (wasmos/libbz2.h) for an
// AssemblyScript fixed-layout main module that names libbz2.wlp in its
// manifest's [libraries] needed (docs/architecture/41-dynamic-libraries.md,
// "Consumers in Other Languages"). wasmos-asc stages it only for such a
// module, and only when the SDK carries libbz2.wlp; the module imports it as
// "./libbz2". Each function is an `env` import the link set binds to the
// library; wasmos/libbz2.h documents each. Pointers are linear-memory
// addresses; `out` is the address of a usize handle, `outLen`, `consumed`
// and `produced` the addresses of u32 values. Every i32 result is 0, BZ2_END
// (bz2Step only) or a negative packed code (WASMOS_ERR_BZIP2_* in
// wasmos_status.ts).

// Compression levels: the block size in units of 100 000 bytes; 9 is
// bzip2's default. Also the bounds of bz2SetBlockMax.
export const BZ2_LEVEL_MIN: i32 = 1;
export const BZ2_LEVEL_DEFAULT: i32 = 9;
export const BZ2_LEVEL_MAX: i32 = 9;

// bz2DecompressNew's flag for libbzip2's small-memory decoder
// (WASMOS_BZ2_SMALL).
export const BZ2_SMALL: u32 = 1;

// What a stream step does with its input (WASMOS_BZ2_RUN, _FLUSH, _FINISH).
export const BZ2_RUN: u32 = 0;
export const BZ2_FLUSH: u32 = 1;
export const BZ2_FINISH: u32 = 2;

// bz2Step's answer once the stream has ended (WASMOS_BZ2_END).
export const BZ2_END: i32 = 1;


@external("env", "wasmos_bz2_bound")
export declare function bz2Bound(len: u32): u32;


@external("env", "wasmos_bz2_compress")
export declare function bz2Compress(
    level: i32,
    src: usize,
    len: u32,
    dst: usize,
    cap: u32,
    outLen: usize,
): i32;


@external("env", "wasmos_bz2_decompress")
export declare function bz2Decompress(
    src: usize,
    len: u32,
    dst: usize,
    cap: u32,
    outLen: usize,
): i32;


@external("env", "wasmos_bz2_compress_new")
export declare function bz2CompressNew(level: i32, out: usize): i32;


@external("env", "wasmos_bz2_decompress_new")
export declare function bz2DecompressNew(flags: u32, out: usize): i32;


@external("env", "wasmos_bz2_set_block_max")
export declare function bz2SetBlockMax(stream: usize, level: u32): i32;


@external("env", "wasmos_bz2_free")
export declare function bz2Free(stream: usize): void;


@external("env", "wasmos_bz2_step")
export declare function bz2Step(
    stream: usize,
    src: usize,
    len: u32,
    consumed: usize,
    dst: usize,
    cap: u32,
    produced: usize,
    mode: u32,
): i32;
