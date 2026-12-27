//! libbz2_zig - a Zig main module that compresses with libbz2.wlp through
//! the SDK's binding (wasmos/libbz2.h;
//! docs/architecture/41-dynamic-libraries.md, "Consumers in Other
//! Languages"). It is a fixed-layout main module: the libraries are placed in
//! its library region.
//!
//! It prints "libbz2_zig: hello <rc> <n> two <rc> <n> round <rc> <rc> <n>
//! <same> corrupt <rc> truncated <rc> stream <rc> <n> max <rc>": the bzip2
//! CLI's stream of "hello hello hello hello hello" decompressed (0, 29), two
//! copies of it back to back (0, 58), 448 bytes of "wasmos " compressed at
//! level 1 and decompressed (both 0, the length, and 1 when the bytes came
//! back), the stream with a byte of its CRC flipped (DATA) and without its
//! last byte (TRUNCATED), the stream decompressed by a small-memory stream
//! one byte at a time (WASMOS_BZ2_END, 29), and a stream capped at level-1
//! blocks refusing its level-9 header (TOO_LARGE).
const wasmos = @import("wasmos.zig");
const bz = @import("libbz2.zig");

const ref_hello = [46]u8{
    0x42, 0x5a, 0x68, 0x39, 0x31, 0x41, 0x59, 0x26, 0x53, 0x59, 0x89, 0xe4, 0xcb, 0x41, 0x00, 0x00,
    0x04, 0x91, 0x00, 0x40, 0x00, 0x02, 0x44, 0xa0, 0x00, 0x30, 0xcd, 0x00, 0x54, 0x86, 0x94, 0xe8,
    0xcd, 0x3a, 0x2a, 0x3c, 0x5d, 0xc9, 0x14, 0xe1, 0x42, 0x42, 0x27, 0x93, 0x2d, 0x04,
};
const round_len = 448;

var data: [round_len]u8 = undefined;
var packed_buf: [1100]u8 = undefined;
var back: [round_len]u8 = undefined;
var two: [92]u8 = undefined;

pub fn main() u8 {
    var out: [64]u8 = @splat(0);
    var hn: u32 = 0;
    const hello_rc = bz.wasmos_bz2_decompress(&ref_hello, ref_hello.len, &out, out.len, &hn);
    @memcpy(two[0..46], &ref_hello);
    @memcpy(two[46..92], &ref_hello);
    var tn: u32 = 0;
    const two_rc = bz.wasmos_bz2_decompress(&two, two.len, &out, out.len, &tn);

    for (&data, 0..) |*b, i| b.* = "wasmos "[i % 7];
    var zlen: u32 = 0;
    var n: u32 = 0;
    const crc = bz.wasmos_bz2_compress(bz.level_min, &data, round_len, &packed_buf, packed_buf.len, &zlen);
    const drc = bz.wasmos_bz2_decompress(&packed_buf, zlen, &back, back.len, &n);
    var same: u32 = 1;
    for (back, data) |x, y| {
        if (x != y) same = 0;
    }

    var ignored: u32 = 0;
    var bad = ref_hello;
    bad[44] ^= 1;
    const corrupt_rc = bz.wasmos_bz2_decompress(&bad, bad.len, &out, out.len, &ignored);
    const truncated_rc = bz.wasmos_bz2_decompress(&ref_hello, ref_hello.len - 1, &out, out.len, &ignored);

    var stream: ?*bz.Stream = null;
    var step_rc = bz.wasmos_bz2_decompress_new(bz.small, &stream);
    var fed: usize = 0;
    var made: usize = 0;
    var streamed: [64]u8 = @splat(0);
    while (step_rc == 0 and fed < ref_hello.len) {
        var used: u32 = 0;
        var produced: u32 = 0;
        const mode = if (fed + 1 == ref_hello.len) bz.finish else bz.run;
        step_rc = bz.wasmos_bz2_step(stream.?, ref_hello[fed..].ptr, 1, &used, streamed[made..].ptr, @intCast(streamed.len - made), &produced, mode);
        fed += used;
        made += produced;
    }
    bz.wasmos_bz2_free(stream);

    var capped: ?*bz.Stream = null;
    var max_rc = bz.wasmos_bz2_decompress_new(0, &capped);
    if (max_rc == 0) max_rc = bz.wasmos_bz2_set_block_max(capped.?, @intCast(bz.level_min));
    if (max_rc == 0) {
        var used: u32 = 0;
        var produced: u32 = 0;
        max_rc = bz.wasmos_bz2_step(capped.?, &ref_hello, ref_hello.len, &used, &out, out.len, &produced, bz.finish);
    }
    bz.wasmos_bz2_free(capped);

    _ = wasmos.stdlib.println("libbz2_zig: hello {d} {d} two {d} {d} round {d} {d} {d} {d} corrupt {d} truncated {d} stream {d} {d} max {d}", .{
        hello_rc, hn, two_rc, tn, crc, drc, n, same, corrupt_rc, truncated_rc, step_rc, made, max_rc,
    }) catch {};
    return 0;
}
