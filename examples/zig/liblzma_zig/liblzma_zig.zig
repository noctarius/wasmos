//! liblzma_zig - a Zig main module that compresses with liblzma.wlp through
//! the SDK's binding (wasmos/liblzma.h;
//! docs/architecture/41-dynamic-libraries.md, "Consumers in Other
//! Languages"). It is a fixed-layout main module: the libraries are placed in
//! its library region.
//!
//! It prints "liblzma_zig: hello <rc> <n> two <rc> <n> round <rc> <rc> <n>
//! <same> corrupt <rc> truncated <rc> stream <rc> <n> max <rc>": the xz
//! CLI's preset-0 stream of "hello hello hello hello hello" decompressed (0,
//! 29), two copies of it with four bytes of stream padding between them (0,
//! 58), 448 bytes of "wasmos " compressed at preset 0 and decompressed (both
//! 0, the length, and 1 when the bytes came back), the stream with a byte of
//! its CRC64 flipped (DATA) and without its last byte (TRUNCATED), the stream
//! decompressed by a stream one byte at a time (WASMOS_LZMA_END, 29), and a
//! stream limited to 64 KiB refusing the stream's 256 KiB dictionary
//! (TOO_LARGE).
const wasmos = @import("wasmos.zig");
const xz = @import("liblzma.zig");

const ref_hello = [72]u8{
    0xfd, 0x37, 0x7a, 0x58, 0x5a, 0x00, 0x00, 0x04, 0xe6, 0xd6, 0xb4, 0x46, 0x02, 0x00, 0x21, 0x01,
    0x0c, 0x00, 0x00, 0x00, 0x8f, 0x98, 0x41, 0x9c, 0xe0, 0x00, 0x1c, 0x00, 0x0c, 0x5d, 0x00, 0x34,
    0x19, 0x49, 0xdb, 0x85, 0x5c, 0x67, 0xf2, 0x19, 0x1b, 0x08, 0x00, 0x00, 0x64, 0x78, 0x33, 0x6b,
    0x7c, 0xde, 0x9b, 0x6d, 0x00, 0x01, 0x28, 0x1d, 0x58, 0x77, 0xdd, 0x1e, 0x1f, 0xb6, 0xf3, 0x7d,
    0x01, 0x00, 0x00, 0x00, 0x00, 0x04, 0x59, 0x5a,
};
const round_len = 448;

var data: [round_len]u8 = undefined;
var packed_buf: [1100]u8 = undefined;
var back: [round_len]u8 = undefined;
var two: [148]u8 = @splat(0);

pub fn main() u8 {
    const limit = xz.memlimit_default;
    var out: [64]u8 = @splat(0);
    var hn: u32 = 0;
    const hello_rc = xz.wasmos_lzma_decompress(&ref_hello, ref_hello.len, &out, out.len, limit, &hn);
    @memcpy(two[0..72], &ref_hello);
    @memcpy(two[76..148], &ref_hello);
    var tn: u32 = 0;
    const two_rc = xz.wasmos_lzma_decompress(&two, two.len, &out, out.len, limit, &tn);

    for (&data, 0..) |*b, i| b.* = "wasmos "[i % 7];
    var zlen: u32 = 0;
    var n: u32 = 0;
    const crc = xz.wasmos_lzma_compress(xz.preset_min, xz.check_crc32, &data, round_len, &packed_buf, packed_buf.len, &zlen);
    const drc = xz.wasmos_lzma_decompress(&packed_buf, zlen, &back, back.len, limit, &n);
    var same: u32 = 1;
    for (back, data) |x, y| {
        if (x != y) same = 0;
    }

    var ignored: u32 = 0;
    var bad = ref_hello;
    bad[44] ^= 1;
    const corrupt_rc = xz.wasmos_lzma_decompress(&bad, bad.len, &out, out.len, limit, &ignored);
    const truncated_rc = xz.wasmos_lzma_decompress(&ref_hello, ref_hello.len - 1, &out, out.len, limit, &ignored);

    var stream: ?*xz.Stream = null;
    var step_rc = xz.wasmos_lzma_decompress_new(&stream);
    var fed: usize = 0;
    var made: usize = 0;
    var streamed: [64]u8 = @splat(0);
    while (step_rc == 0 and fed < ref_hello.len) {
        var used: u32 = 0;
        var produced: u32 = 0;
        const mode = if (fed + 1 == ref_hello.len) xz.finish else xz.run;
        step_rc = xz.wasmos_lzma_step(stream.?, ref_hello[fed..].ptr, 1, &used, streamed[made..].ptr, @intCast(streamed.len - made), &produced, mode);
        fed += used;
        made += produced;
    }
    xz.wasmos_lzma_free(stream);

    var limited: ?*xz.Stream = null;
    var max_rc = xz.wasmos_lzma_decompress_new(&limited);
    if (max_rc == 0) max_rc = xz.wasmos_lzma_set_memlimit(limited.?, 65536);
    if (max_rc == 0) {
        var used: u32 = 0;
        var produced: u32 = 0;
        max_rc = xz.wasmos_lzma_step(limited.?, &ref_hello, ref_hello.len, &used, &out, out.len, &produced, xz.finish);
    }
    xz.wasmos_lzma_free(limited);

    _ = wasmos.stdlib.println("liblzma_zig: hello {d} {d} two {d} {d} round {d} {d} {d} {d} corrupt {d} truncated {d} stream {d} {d} max {d}", .{
        hello_rc, hn, two_rc, tn, crc, drc, n, same, corrupt_rc, truncated_rc, step_rc, made, max_rc,
    }) catch {};
    return 0;
}
