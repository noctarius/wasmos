// libz.ts - deflate, zlib and gzip compression of libz.wlp (wasmos/libz.h)
// for an AssemblyScript fixed-layout main module that names libz.wlp in its
// manifest's [libraries] needed (docs/architecture/41-dynamic-libraries.md,
// "Consumers in Other Languages"). wasmos-asc stages it only for such a
// module, and only when the SDK carries libz.wlp; the module imports it as
// "./libz". Each function is an `env` import the link set binds to the
// library; wasmos/libz.h documents each. Pointers are linear-memory
// addresses; `out` is the address of a usize handle, `outLen`, `consumed` and
// `produced` the addresses of u32 values. Every i32 result is 0, Z_END
// (zStep only) or a negative packed code (WASMOS_ERR_ZLIB_* in
// wasmos_status.ts).

// Containers around the deflate data (WASMOS_Z_*); Z_AUTO decompresses zlib
// or gzip.
export const Z_DEFLATE: u32 = 0;
export const Z_ZLIB: u32 = 1;
export const Z_GZIP: u32 = 2;
export const Z_AUTO: u32 = 3;

// Compression levels: 0 stores, 1 is the fastest, 9 the smallest.
export const Z_LEVEL_DEFAULT: i32 = -1;
export const Z_LEVEL_MAX: i32 = 9;

// What a stream step does with its input (WASMOS_Z_RUN, _FLUSH, _FINISH).
export const Z_RUN: u32 = 0;
export const Z_FLUSH: u32 = 1;
export const Z_FINISH: u32 = 2;

// zStep's answer once the stream has ended (WASMOS_Z_END).
export const Z_END: i32 = 1;


@external("env", "wasmos_z_bound")
export declare function zBound(format: u32, len: u32): u32;


@external("env", "wasmos_z_compress")
export declare function zCompress(
    format: u32,
    level: i32,
    src: usize,
    len: u32,
    dst: usize,
    cap: u32,
    outLen: usize,
): i32;


@external("env", "wasmos_z_decompress")
export declare function zDecompress(
    format: u32,
    src: usize,
    len: u32,
    dst: usize,
    cap: u32,
    outLen: usize,
): i32;


@external("env", "wasmos_z_crc32")
export declare function zCrc32(crc: u32, buf: usize, len: u32): u32;


@external("env", "wasmos_z_adler32")
export declare function zAdler32(adler: u32, buf: usize, len: u32): u32;


@external("env", "wasmos_z_deflate_new")
export declare function zDeflateNew(format: u32, level: i32, out: usize): i32;


@external("env", "wasmos_z_inflate_new")
export declare function zInflateNew(format: u32, out: usize): i32;


@external("env", "wasmos_z_free")
export declare function zFree(stream: usize): void;


@external("env", "wasmos_z_step")
export declare function zStep(
    stream: usize,
    src: usize,
    len: u32,
    consumed: usize,
    dst: usize,
    cap: u32,
    produced: usize,
    flush: u32,
): i32;
