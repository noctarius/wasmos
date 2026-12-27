//! libz_zig - a Zig main module that compresses with libz.wlp through the
//! SDK's binding (wasmos/libz.h; docs/architecture/41-dynamic-libraries.md,
//! "Consumers in Other Languages"). It is a fixed-layout main module: the
//! libraries are placed in its library region.
//!
//! It prints "libz_zig: crc32 <v> adler32 <v> round <rc> <rc> <n> <same>
//! hello <rc> <n> corrupt <rc> truncated <rc> stream <rc> <n>": the CRC-32 of
//! "123456789" and the Adler-32 of "Wikipedia" (their published check values),
//! 448 bytes of "wasmos " compressed as gzip at level 9 and decompressed as
//! WASMOS_Z_AUTO (both 0, the length, and 1 when the bytes came back), CPython's
//! zlib.compress(b"hello") decompressed (0, 5), that stream with its Adler-32's
//! last byte flipped (DATA) and without its last byte (TRUNCATED), and
//! CPython's gzip.compress(b"hello", mtime=0) decompressed through a stream one
//! byte at a time (WASMOS_Z_END, 5).
const wasmos = @import("wasmos.zig");
const z = @import("libz.zig");

const zlib_hello = [13]u8{ 0x78, 0x9c, 0xcb, 0x48, 0xcd, 0xc9, 0xc9, 0x07, 0x00, 0x06, 0x2c, 0x02, 0x15 };
const gzip_hello = [25]u8{
    0x1f, 0x8b, 0x08, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0xff, 0xcb, 0x48, 0xcd, 0xc9, 0xc9,
    0x07, 0x00, 0x86, 0xa6, 0x10, 0x36, 0x05, 0x00, 0x00, 0x00,
};
const round_len = 448;

var data: [round_len]u8 = undefined;
var packed_buf: [640]u8 = undefined;
var back: [round_len]u8 = undefined;

pub fn main() u8 {
    const crc = z.wasmos_z_crc32(0, "123456789", 9);
    const adler = z.wasmos_z_adler32(1, "Wikipedia", 9);

    for (&data, 0..) |*b, i| b.* = "wasmos "[i % 7];
    var zlen: u32 = 0;
    var n: u32 = 0;
    const crc_rc = z.wasmos_z_compress(z.gzip, 9, &data, round_len, &packed_buf, packed_buf.len, &zlen);
    const drc = z.wasmos_z_decompress(z.auto, &packed_buf, zlen, &back, back.len, &n);
    var same: u32 = 1;
    for (back, data) |x, y| {
        if (x != y) same = 0;
    }

    var out: [16]u8 = @splat(0);
    var hn: u32 = 0;
    var ignored: u32 = 0;
    var bad = zlib_hello;
    bad[12] ^= 1;
    const hello_rc = z.wasmos_z_decompress(z.zlib, &zlib_hello, 13, &out, 16, &hn);
    const corrupt_rc = z.wasmos_z_decompress(z.zlib, &bad, 13, &out, 16, &ignored);
    const truncated_rc = z.wasmos_z_decompress(z.zlib, &zlib_hello, 12, &out, 16, &ignored);

    var stream: ?*z.Stream = null;
    var step_rc = z.wasmos_z_inflate_new(z.gzip, &stream);
    var fed: usize = 0;
    var made: usize = 0;
    var streamed: [16]u8 = @splat(0);
    while (step_rc == 0 and fed < gzip_hello.len) {
        var used: u32 = 0;
        var produced: u32 = 0;
        const flush = if (fed + 1 == gzip_hello.len) z.finish else z.run;
        step_rc = z.wasmos_z_step(stream.?, gzip_hello[fed..].ptr, 1, &used, streamed[made..].ptr, @intCast(streamed.len - made), &produced, flush);
        fed += used;
        made += produced;
    }
    z.wasmos_z_free(stream);

    _ = wasmos.stdlib.println("libz_zig: crc32 {d} adler32 {d} round {d} {d} {d} {d} hello {d} {d} corrupt {d} truncated {d} stream {d} {d}", .{
        crc, adler, crc_rc, drc, n, same, hello_rc, hn, corrupt_rc, truncated_rc, step_rc, made,
    }) catch {};
    return 0;
}
