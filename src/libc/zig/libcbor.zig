//! libcbor.zig - the reader and writer of libcbor.wlp (wasmos/libcbor.h) for a
//! Zig fixed-layout main module that names libcbor.wlp in its manifest's
//! [libraries] needed (docs/architecture/41-dynamic-libraries.md, "Consumers in
//! Other Languages"). The functions are `env` imports the link set binds to the
//! library; wasmos/libcbor.h documents each. Every i32 result is 0 or a negative
//! packed code (WASMOS_ERR_CBOR_* in wasmos_status.zig).

/// A reader over one top-level item of a caller-owned buffer.
pub const Reader = opaque {};
/// A writer appending to a buffer it owns.
pub const Writer = opaque {};

/// The deepest arrays and maps nest (WASMOS_CBOR_MAX_DEPTH).
pub const max_depth: u32 = 8;
/// An array or map of indefinite length, for writerBeginArray/Map.
pub const indefinite: u32 = 0xFFFF_FFFF;

/// The type of a reader's current item (WASMOS_CBOR_*).
pub const Type = enum(i32) {
    end = 0,
    uint = 1,
    negint = 2,
    bytes = 3,
    text = 4,
    array = 5,
    map = 6,
    tag = 7,
    boolean = 8,
    null = 9,
    undefined = 10,
    simple = 11,
    float = 12,
    _,
};

pub extern fn wasmos_cbor_reader_new(buf: [*]const u8, len: u32, out: *?*Reader) callconv(.c) i32;
pub extern fn wasmos_cbor_reader_free(reader: ?*Reader) callconv(.c) void;
pub extern fn wasmos_cbor_reader_type(reader: *const Reader) callconv(.c) Type;
pub extern fn wasmos_cbor_reader_next(reader: *Reader) callconv(.c) i32;
pub extern fn wasmos_cbor_reader_enter(reader: *Reader) callconv(.c) i32;
pub extern fn wasmos_cbor_reader_leave(reader: *Reader) callconv(.c) i32;
pub extern fn wasmos_cbor_reader_find(reader: *Reader, key: [*]const u8, len: u32) callconv(.c) i32;
pub extern fn wasmos_cbor_reader_length(reader: *const Reader, out: *u32) callconv(.c) i32;
pub extern fn wasmos_cbor_reader_get_uint(reader: *const Reader, out: *u64) callconv(.c) i32;
pub extern fn wasmos_cbor_reader_get_int(reader: *const Reader, out: *i64) callconv(.c) i32;
pub extern fn wasmos_cbor_reader_get_bool(reader: *const Reader, out: *i32) callconv(.c) i32;
pub extern fn wasmos_cbor_reader_get_tag(reader: *const Reader, out: *u64) callconv(.c) i32;
pub extern fn wasmos_cbor_reader_get_text(reader: *const Reader, out: [*]u8, cap: u32, len: *u32) callconv(.c) i32;
pub extern fn wasmos_cbor_reader_get_bytes(reader: *const Reader, out: [*]u8, cap: u32, len: *u32) callconv(.c) i32;

pub extern fn wasmos_cbor_writer_new(out: *?*Writer) callconv(.c) i32;
pub extern fn wasmos_cbor_writer_free(writer: ?*Writer) callconv(.c) void;
pub extern fn wasmos_cbor_writer_data(writer: *const Writer, data: *?[*]const u8, len: *u32) callconv(.c) i32;
pub extern fn wasmos_cbor_writer_put_uint(writer: *Writer, value: u64) callconv(.c) i32;
pub extern fn wasmos_cbor_writer_put_int(writer: *Writer, value: i64) callconv(.c) i32;
pub extern fn wasmos_cbor_writer_put_bool(writer: *Writer, value: i32) callconv(.c) i32;
pub extern fn wasmos_cbor_writer_put_null(writer: *Writer) callconv(.c) i32;
pub extern fn wasmos_cbor_writer_put_tag(writer: *Writer, tag: u64) callconv(.c) i32;
pub extern fn wasmos_cbor_writer_put_text(writer: *Writer, text: [*]const u8, len: u32) callconv(.c) i32;
pub extern fn wasmos_cbor_writer_put_bytes(writer: *Writer, bytes: [*]const u8, len: u32) callconv(.c) i32;
pub extern fn wasmos_cbor_writer_begin_array(writer: *Writer, count: u32) callconv(.c) i32;
pub extern fn wasmos_cbor_writer_begin_map(writer: *Writer, count: u32) callconv(.c) i32;
pub extern fn wasmos_cbor_writer_end(writer: *Writer) callconv(.c) i32;

/// The bytes a writer holds so far, valid until its next call.
pub fn writerBytes(writer: *const Writer) []const u8 {
    var data: ?[*]const u8 = null;
    var len: u32 = 0;
    if (wasmos_cbor_writer_data(writer, &data, &len) != 0 or data == null) return &.{};
    return data.?[0..len];
}
