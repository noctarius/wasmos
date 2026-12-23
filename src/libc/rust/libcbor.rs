//! The reader and writer of libcbor.wlp (wasmos/libcbor.h) for a Rust
//! fixed-layout main module that names libcbor.wlp in its manifest's
//! [libraries] needed (docs/architecture/41-dynamic-libraries.md, "Consumers in
//! Other Languages"). The functions are `env` imports the link set binds to the
//! library; wasmos/libcbor.h documents each. Every i32 result is 0 or a
//! negative packed code (WASMOS_ERR_CBOR_* in wasmos_status.rs).

/// A reader over one top-level item of a caller-owned buffer.
#[repr(C)]
pub struct Reader {
    _private: [u8; 0],
}

/// A writer appending to a buffer it owns.
#[repr(C)]
pub struct Writer {
    _private: [u8; 0],
}

/// The deepest arrays and maps nest (WASMOS_CBOR_MAX_DEPTH).
pub const MAX_DEPTH: u32 = 8;
/// An array or map of indefinite length, for writer_begin_array/map.
pub const INDEFINITE: u32 = 0xFFFF_FFFF;

/// The type of a reader's current item (WASMOS_CBOR_*).
pub mod item {
    pub const END: i32 = 0;
    pub const UINT: i32 = 1;
    pub const NEGINT: i32 = 2;
    pub const BYTES: i32 = 3;
    pub const TEXT: i32 = 4;
    pub const ARRAY: i32 = 5;
    pub const MAP: i32 = 6;
    pub const TAG: i32 = 7;
    pub const BOOL: i32 = 8;
    pub const NULL: i32 = 9;
    pub const UNDEFINED: i32 = 10;
    pub const SIMPLE: i32 = 11;
    pub const FLOAT: i32 = 12;
}

unsafe extern "C" {
    pub fn wasmos_cbor_reader_new(buf: *const u8, len: u32, out: *mut *mut Reader) -> i32;
    pub fn wasmos_cbor_reader_free(reader: *mut Reader);
    pub fn wasmos_cbor_reader_type(reader: *const Reader) -> i32;
    pub fn wasmos_cbor_reader_next(reader: *mut Reader) -> i32;
    pub fn wasmos_cbor_reader_enter(reader: *mut Reader) -> i32;
    pub fn wasmos_cbor_reader_leave(reader: *mut Reader) -> i32;
    pub fn wasmos_cbor_reader_find(reader: *mut Reader, key: *const u8, len: u32) -> i32;
    pub fn wasmos_cbor_reader_length(reader: *const Reader, out: *mut u32) -> i32;
    pub fn wasmos_cbor_reader_get_uint(reader: *const Reader, out: *mut u64) -> i32;
    pub fn wasmos_cbor_reader_get_int(reader: *const Reader, out: *mut i64) -> i32;
    pub fn wasmos_cbor_reader_get_bool(reader: *const Reader, out: *mut i32) -> i32;
    pub fn wasmos_cbor_reader_get_tag(reader: *const Reader, out: *mut u64) -> i32;
    pub fn wasmos_cbor_reader_get_text(
        reader: *const Reader,
        out: *mut u8,
        cap: u32,
        len: *mut u32,
    ) -> i32;
    pub fn wasmos_cbor_reader_get_bytes(
        reader: *const Reader,
        out: *mut u8,
        cap: u32,
        len: *mut u32,
    ) -> i32;

    pub fn wasmos_cbor_writer_new(out: *mut *mut Writer) -> i32;
    pub fn wasmos_cbor_writer_free(writer: *mut Writer);
    pub fn wasmos_cbor_writer_data(
        writer: *const Writer,
        data: *mut *const u8,
        len: *mut u32,
    ) -> i32;
    pub fn wasmos_cbor_writer_put_uint(writer: *mut Writer, value: u64) -> i32;
    pub fn wasmos_cbor_writer_put_int(writer: *mut Writer, value: i64) -> i32;
    pub fn wasmos_cbor_writer_put_bool(writer: *mut Writer, value: i32) -> i32;
    pub fn wasmos_cbor_writer_put_null(writer: *mut Writer) -> i32;
    pub fn wasmos_cbor_writer_put_tag(writer: *mut Writer, tag: u64) -> i32;
    pub fn wasmos_cbor_writer_put_text(writer: *mut Writer, text: *const u8, len: u32) -> i32;
    pub fn wasmos_cbor_writer_put_bytes(writer: *mut Writer, bytes: *const u8, len: u32) -> i32;
    pub fn wasmos_cbor_writer_begin_array(writer: *mut Writer, count: u32) -> i32;
    pub fn wasmos_cbor_writer_begin_map(writer: *mut Writer, count: u32) -> i32;
    pub fn wasmos_cbor_writer_end(writer: *mut Writer) -> i32;
}
