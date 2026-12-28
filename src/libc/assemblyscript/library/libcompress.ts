// libcompress.ts - compression and zip archives of libcompress.wlp
// (wasmos/libcompress.h) for an AssemblyScript fixed-layout main module that
// names libcompress.wlp in its manifest's [libraries] needed
// (docs/architecture/41-dynamic-libraries.md, "Consumers in Other
// Languages"). wasmos-asc stages it only for such a module, and only when
// the SDK carries libcompress.wlp; the module imports it as "./libcompress".
// Each function is an `env` import the link set binds to the library;
// wasmos/libcompress.h documents each. Pointers are linear-memory addresses;
// `out` is the address of a usize handle, `outLen`, `consumed`, `produced`,
// `index` and the stat outputs the addresses of values of their C types (0
// for an output not wanted, where the C API allows NULL). Every i32 result
// is 0, COMPRESS_END (compressStep and compressZipEntryRead only), a method
// (compressDetect only) or a negative packed code (WASMOS_ERR_COMPRESS_* in
// wasmos_status.ts).

// A stream's method (WASMOS_COMPRESS_*); COMPRESS_AUTO decodes only.
export const COMPRESS_AUTO: u32 = 0;
export const COMPRESS_DEFLATE: u32 = 1;
export const COMPRESS_ZLIB: u32 = 2;
export const COMPRESS_GZIP: u32 = 3;
export const COMPRESS_ZSTD: u32 = 4;
export const COMPRESS_BZIP2: u32 = 5;
export const COMPRESS_XZ: u32 = 6;
export const COMPRESS_LZMA: u32 = 7;

// A stream's direction.
export const COMPRESS_ENCODE: u32 = 0;
export const COMPRESS_DECODE: u32 = 1;

// The method's own default level (WASMOS_COMPRESS_LEVEL_DEFAULT).
export const COMPRESS_LEVEL_DEFAULT: i32 = i32.MIN_VALUE;

// A decoder's memory limit in bytes (WASMOS_COMPRESS_LIMIT_*).
export const COMPRESS_LIMIT_DEFAULT: u32 = 128 << 20;
export const COMPRESS_LIMIT_MIN: u32 = 1 << 20;

// What a stream step does with its input.
export const COMPRESS_RUN: u32 = 0;
export const COMPRESS_FLUSH: u32 = 1;
export const COMPRESS_FINISH: u32 = 2;

// The answer once a stream or zip entry has ended (WASMOS_COMPRESS_END).
export const COMPRESS_END: i32 = 1;

// Zip compression methods (APPNOTE 4.4.5).
export const COMPRESS_ZIP_STORE: u32 = 0;
export const COMPRESS_ZIP_DEFLATE: u32 = 8;
export const COMPRESS_ZIP_BZIP2: u32 = 12;
export const COMPRESS_ZIP_LZMA: u32 = 14;
export const COMPRESS_ZIP_ZSTD: u32 = 93;
export const COMPRESS_ZIP_XZ: u32 = 95;

// compressZipStat's flags.
export const COMPRESS_ZIP_DIR: u32 = 1;
export const COMPRESS_ZIP_SYMLINK: u32 = 2;
export const COMPRESS_ZIP_ENCRYPTED: u32 = 4;


@external("env", "wasmos_compress_methods")
export declare function compressMethods(): u32;


@external("env", "wasmos_compress_detect")
export declare function compressDetect(buf: usize, len: u32): i32;


@external("env", "wasmos_compress_bound")
export declare function compressBound(method: u32, len: u32): u32;


@external("env", "wasmos_compress_compress")
export declare function compressCompress(
    method: u32,
    level: i32,
    src: usize,
    len: u32,
    dst: usize,
    cap: u32,
    outLen: usize,
): i32;


@external("env", "wasmos_compress_decompress")
export declare function compressDecompress(
    method: u32,
    src: usize,
    len: u32,
    dst: usize,
    cap: u32,
    outLen: usize,
): i32;


@external("env", "wasmos_compress_new")
export declare function compressNew(method: u32, direction: u32, level: i32, out: usize): i32;


@external("env", "wasmos_compress_set_limit")
export declare function compressSetLimit(stream: usize, limit: u32): i32;


@external("env", "wasmos_compress_method")
export declare function compressMethod(stream: usize, out: usize): i32;


@external("env", "wasmos_compress_free")
export declare function compressFree(stream: usize): void;


@external("env", "wasmos_compress_step")
export declare function compressStep(
    stream: usize,
    src: usize,
    len: u32,
    consumed: usize,
    dst: usize,
    cap: u32,
    produced: usize,
    mode: u32,
): i32;


@external("env", "wasmos_compress_zip_open")
export declare function compressZipOpen(data: usize, len: u32, out: usize): i32;


@external("env", "wasmos_compress_zip_open_path")
export declare function compressZipOpenPath(path: usize, pathLen: u32, out: usize): i32;


@external("env", "wasmos_compress_zip_create")
export declare function compressZipCreate(out: usize): i32;


@external("env", "wasmos_compress_zip_create_path")
export declare function compressZipCreatePath(path: usize, pathLen: u32, out: usize): i32;


@external("env", "wasmos_compress_zip_set_limit")
export declare function compressZipSetLimit(zip: usize, limit: u32): i32;


@external("env", "wasmos_compress_zip_free")
export declare function compressZipFree(zip: usize): void;


@external("env", "wasmos_compress_zip_count")
export declare function compressZipCount(zip: usize, out: usize): i32;


@external("env", "wasmos_compress_zip_find")
export declare function compressZipFind(zip: usize, name: usize, len: u32, index: usize): i32;


@external("env", "wasmos_compress_zip_name")
export declare function compressZipName(
    zip: usize,
    index: u32,
    out: usize,
    cap: u32,
    outLen: usize,
): i32;


@external("env", "wasmos_compress_zip_stat")
export declare function compressZipStat(
    zip: usize,
    index: u32,
    size: usize,
    compressedSize: usize,
    method: usize,
    crc32: usize,
    mtime: usize,
    flags: usize,
): i32;


@external("env", "wasmos_compress_zip_read")
export declare function compressZipRead(
    zip: usize,
    index: u32,
    dst: usize,
    cap: u32,
    outLen: usize,
): i32;


@external("env", "wasmos_compress_zip_entry_open")
export declare function compressZipEntryOpen(zip: usize, index: u32): i32;


@external("env", "wasmos_compress_zip_entry_read")
export declare function compressZipEntryRead(
    zip: usize,
    dst: usize,
    cap: u32,
    produced: usize,
): i32;


@external("env", "wasmos_compress_zip_entry_close")
export declare function compressZipEntryClose(zip: usize): void;


@external("env", "wasmos_compress_zip_extract")
export declare function compressZipExtract(zip: usize, index: u32, dir: usize, dirLen: u32): i32;


@external("env", "wasmos_compress_zip_add")
export declare function compressZipAdd(
    zip: usize,
    name: usize,
    nameLen: u32,
    data: usize,
    len: u32,
    method: u32,
    level: i32,
    mtime: i64,
): i32;


@external("env", "wasmos_compress_zip_finish")
export declare function compressZipFinish(zip: usize): i32;


@external("env", "wasmos_compress_zip_data")
export declare function compressZipData(zip: usize, data: usize, len: usize): i32;
