// libcbor.ts - the reader and writer of libcbor.wlp (wasmos/libcbor.h) for an
// AssemblyScript fixed-layout main module that names libcbor.wlp in its
// manifest's [libraries] needed (docs/architecture/41-dynamic-libraries.md,
// "Consumers in Other Languages"). wasmos-asc stages it only for such a module,
// which imports it as "./libcbor". Each function is an `env` import the link
// set binds to the library; wasmos/libcbor.h documents each. Pointers are
// linear-memory addresses; an out-parameter is the address of a value of the
// C type (u32, u64, i64, i32, or a usize handle). Every i32 result is 0 or a
// negative packed code (WASMOS_ERR_CBOR_* in wasmos_status.ts).

// The deepest arrays and maps nest (WASMOS_CBOR_MAX_DEPTH).
export const CBOR_MAX_DEPTH: u32 = 8;
// An array or map of indefinite length, for cborWriterBeginArray/Map.
export const CBOR_INDEFINITE: u32 = 0xffffffff;

// The type of a reader's current item (WASMOS_CBOR_*).
export const CBOR_END: i32 = 0;
export const CBOR_UINT: i32 = 1;
export const CBOR_NEGINT: i32 = 2;
export const CBOR_BYTES: i32 = 3;
export const CBOR_TEXT: i32 = 4;
export const CBOR_ARRAY: i32 = 5;
export const CBOR_MAP: i32 = 6;
export const CBOR_TAG: i32 = 7;
export const CBOR_BOOL: i32 = 8;
export const CBOR_NULL: i32 = 9;
export const CBOR_UNDEFINED: i32 = 10;
export const CBOR_SIMPLE: i32 = 11;
export const CBOR_FLOAT: i32 = 12;


@external("env", "wasmos_cbor_reader_new")
export declare function cborReaderNew(buf: usize, len: u32, out: usize): i32;


@external("env", "wasmos_cbor_reader_free")
export declare function cborReaderFree(reader: usize): void;


@external("env", "wasmos_cbor_reader_type")
export declare function cborReaderType(reader: usize): i32;


@external("env", "wasmos_cbor_reader_next")
export declare function cborReaderNext(reader: usize): i32;


@external("env", "wasmos_cbor_reader_enter")
export declare function cborReaderEnter(reader: usize): i32;


@external("env", "wasmos_cbor_reader_leave")
export declare function cborReaderLeave(reader: usize): i32;


@external("env", "wasmos_cbor_reader_find")
export declare function cborReaderFind(reader: usize, key: usize, len: u32): i32;


@external("env", "wasmos_cbor_reader_length")
export declare function cborReaderLength(reader: usize, out: usize): i32;


@external("env", "wasmos_cbor_reader_get_uint")
export declare function cborReaderGetUint(reader: usize, out: usize): i32;


@external("env", "wasmos_cbor_reader_get_int")
export declare function cborReaderGetInt(reader: usize, out: usize): i32;


@external("env", "wasmos_cbor_reader_get_bool")
export declare function cborReaderGetBool(reader: usize, out: usize): i32;


@external("env", "wasmos_cbor_reader_get_tag")
export declare function cborReaderGetTag(reader: usize, out: usize): i32;


@external("env", "wasmos_cbor_reader_get_text")
export declare function cborReaderGetText(reader: usize, out: usize, cap: u32, len: usize): i32;


@external("env", "wasmos_cbor_reader_get_bytes")
export declare function cborReaderGetBytes(reader: usize, out: usize, cap: u32, len: usize): i32;


@external("env", "wasmos_cbor_writer_new")
export declare function cborWriterNew(out: usize): i32;


@external("env", "wasmos_cbor_writer_free")
export declare function cborWriterFree(writer: usize): void;


@external("env", "wasmos_cbor_writer_data")
export declare function cborWriterData(writer: usize, data: usize, len: usize): i32;


@external("env", "wasmos_cbor_writer_put_uint")
export declare function cborWriterPutUint(writer: usize, value: u64): i32;


@external("env", "wasmos_cbor_writer_put_int")
export declare function cborWriterPutInt(writer: usize, value: i64): i32;


@external("env", "wasmos_cbor_writer_put_bool")
export declare function cborWriterPutBool(writer: usize, value: i32): i32;


@external("env", "wasmos_cbor_writer_put_null")
export declare function cborWriterPutNull(writer: usize): i32;


@external("env", "wasmos_cbor_writer_put_tag")
export declare function cborWriterPutTag(writer: usize, tag: u64): i32;


@external("env", "wasmos_cbor_writer_put_text")
export declare function cborWriterPutText(writer: usize, text: usize, len: u32): i32;


@external("env", "wasmos_cbor_writer_put_bytes")
export declare function cborWriterPutBytes(writer: usize, bytes: usize, len: u32): i32;


@external("env", "wasmos_cbor_writer_begin_array")
export declare function cborWriterBeginArray(writer: usize, count: u32): i32;


@external("env", "wasmos_cbor_writer_begin_map")
export declare function cborWriterBeginMap(writer: usize, count: u32): i32;


@external("env", "wasmos_cbor_writer_end")
export declare function cborWriterEnd(writer: usize): i32;
