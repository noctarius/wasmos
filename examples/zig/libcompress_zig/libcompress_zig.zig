//! libcompress_zig - a Zig main module that compresses and writes and reads a
//! zip archive with libcompress.wlp through the SDK's binding
//! (wasmos/libcompress.h; docs/architecture/41-dynamic-libraries.md,
//! "Consumers in Other Languages"). It is a fixed-layout main module: the
//! libraries -- libcompress.wlp and the codec libraries it needs -- are placed
//! in its library region.
//!
//! It prints "libcompress_zig: methods <mask> gzip <rc> <rc> <n> <same>
//! detect <method> stream <rc> <n> zip <rc> <count> <rc> <n> <same> unknown
//! <rc>": the methods the build carries (wasmos_compress_methods, in
//! decimal), 448 bytes of "wasmos " gzip-compressed and decompressed (both 0,
//! the length, and 1 when the bytes came back), the method detected in the
//! gzip bytes (3), the gzip bytes decompressed by an AUTO stream one byte at
//! a time (WASMOS_COMPRESS_END, 448), a zip archive of the 448 bytes deflated
//! written and read back (0, 1 entry, 0, 448, 1), and the detection of
//! "hello" (UNKNOWN_FORMAT).
const wasmos = @import("wasmos.zig");
const lc = @import("libcompress.zig");

const round_len = 448;

var data: [round_len]u8 = undefined;
var packed_buf: [1100]u8 = undefined;
var back: [round_len]u8 = undefined;
var streamed: [round_len]u8 = undefined;
var zipped: [round_len]u8 = undefined;

fn same(a: []const u8, b: []const u8) u32 {
    for (a, b) |x, y| {
        if (x != y) return 0;
    }
    return 1;
}

pub fn main() u8 {
    const methods = lc.wasmos_compress_methods();
    for (&data, 0..) |*b, i| b.* = "wasmos "[i % 7];
    var zlen: u32 = 0;
    var n: u32 = 0;
    const crc = lc.wasmos_compress_compress(lc.gzip, lc.level_default, &data, round_len, &packed_buf, packed_buf.len, &zlen);
    const drc = lc.wasmos_compress_decompress(lc.gzip, &packed_buf, zlen, &back, back.len, &n);
    const detected = lc.wasmos_compress_detect(&packed_buf, zlen);

    var stream: ?*lc.Stream = null;
    var step_rc = lc.wasmos_compress_new(lc.auto, lc.decode, 0, &stream);
    var fed: u32 = 0;
    var made: u32 = 0;
    while (step_rc == 0 and fed < zlen) {
        var used: u32 = 0;
        var produced: u32 = 0;
        const mode = if (fed + 1 == zlen) lc.finish else lc.run;
        step_rc = lc.wasmos_compress_step(stream.?, packed_buf[fed..].ptr, 1, &used, streamed[made..].ptr, round_len - made, &produced, mode);
        fed += used;
        made += produced;
    }
    lc.wasmos_compress_free(stream);

    var writer: ?*lc.Zip = null;
    var reader: ?*lc.Zip = null;
    var count: u32 = 0;
    var zn: u32 = 0;
    var read_rc: i32 = -1;
    var zip_rc = lc.wasmos_compress_zip_create(&writer);
    if (zip_rc == 0) zip_rc = lc.wasmos_compress_zip_add(writer.?, "a.txt", 5, &data, round_len, lc.zip_deflate, lc.level_default, 0);
    if (zip_rc == 0) zip_rc = lc.wasmos_compress_zip_finish(writer.?);
    var bytes: ?[*]const u8 = null;
    var len: u32 = 0;
    if (zip_rc == 0) zip_rc = lc.wasmos_compress_zip_data(writer.?, &bytes, &len);
    if (zip_rc == 0) zip_rc = lc.wasmos_compress_zip_open(bytes, len, &reader);
    if (zip_rc == 0) zip_rc = lc.wasmos_compress_zip_count(reader.?, &count);
    if (zip_rc == 0) read_rc = lc.wasmos_compress_zip_read(reader.?, 0, &zipped, round_len, &zn);
    lc.wasmos_compress_zip_free(reader);
    lc.wasmos_compress_zip_free(writer);
    const unknown = lc.wasmos_compress_detect("hello", 5);

    _ = wasmos.stdlib.println("libcompress_zig: methods {d} gzip {d} {d} {d} {d} detect {d} stream {d} {d} zip {d} {d} {d} {d} {d} unknown {d}", .{
        methods, crc, drc, n, same(&back, &data), detected, step_rc, made, zip_rc, count, read_rc, zn, same(&zipped, &data), unknown,
    }) catch {};
    return 0;
}
