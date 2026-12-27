//! libzstd_zig - a Zig main module that compresses with libzstd.wlp through
//! the SDK's binding (wasmos/libzstd.h;
//! docs/architecture/41-dynamic-libraries.md, "Consumers in Other
//! Languages"). It is a fixed-layout main module: the libraries are placed in
//! its library region.
//!
//! It prints "libzstd_zig: size <n> hello <rc> <n> round <rc> <rc> <n> <same>
//! corrupt <rc> truncated <rc> stream <rc> <n>": the content size CPython's
//! compression.zstd recorded for "hello hello hello hello hello" (29), the
//! zstd CLI's streamed frame of it decompressed (0, 29), 448 bytes of
//! "wasmos " compressed at level 19 and decompressed (both 0, the length, and 1
//! when the bytes came back), the CLI frame with its checksum's last byte
//! flipped (DATA) and without its last byte (TRUNCATED), and CPython's frame
//! decompressed through a stream one byte at a time (WASMOS_ZSTD_END, 29),
//! its window capped at 1 KiB, which that frame fits.
const wasmos = @import("wasmos.zig");
const z = @import("libzstd.zig");

const ref_sized = [21]u8{ 0x28, 0xb5, 0x2f, 0xfd, 0x20, 0x1d, 0x65, 0x00, 0x00, 0x30, 0x68, 0x65, 0x6c, 0x6c, 0x6f, 0x20, 0x01, 0x00, 0xa9, 0x4b, 0x11 };
const ref_streamed = [25]u8{
    0x28, 0xb5, 0x2f, 0xfd, 0x04, 0x58, 0x65, 0x00, 0x00, 0x30, 0x68, 0x65, 0x6c,
    0x6c, 0x6f, 0x20, 0x01, 0x00, 0xa9, 0x4b, 0x11, 0x87, 0x4e, 0x20, 0x0a,
};
const round_len = 448;

var data: [round_len]u8 = undefined;
var packed_buf: [640]u8 = undefined;
var back: [round_len]u8 = undefined;

pub fn main() u8 {
    var size: u64 = 0;
    _ = z.wasmos_zstd_content_size(&ref_sized, ref_sized.len, &size);

    var out: [64]u8 = @splat(0);
    var hn: u32 = 0;
    const hello_rc = z.wasmos_zstd_decompress(&ref_streamed, ref_streamed.len, &out, out.len, &hn);

    for (&data, 0..) |*b, i| b.* = "wasmos "[i % 7];
    var zlen: u32 = 0;
    var n: u32 = 0;
    const crc = z.wasmos_zstd_compress(19, &data, round_len, &packed_buf, packed_buf.len, &zlen);
    const drc = z.wasmos_zstd_decompress(&packed_buf, zlen, &back, back.len, &n);
    var same: u32 = 1;
    for (back, data) |x, y| {
        if (x != y) same = 0;
    }

    var ignored: u32 = 0;
    var bad = ref_streamed;
    bad[24] ^= 1;
    const corrupt_rc = z.wasmos_zstd_decompress(&bad, bad.len, &out, out.len, &ignored);
    const truncated_rc = z.wasmos_zstd_decompress(&ref_streamed, ref_streamed.len - 1, &out, out.len, &ignored);

    var stream: ?*z.Stream = null;
    var step_rc = z.wasmos_zstd_decompress_new(&stream);
    if (step_rc == 0) step_rc = z.wasmos_zstd_set_window_max(stream.?, z.window_log_min);
    var fed: usize = 0;
    var made: usize = 0;
    var streamed: [64]u8 = @splat(0);
    while (step_rc == 0 and fed < ref_sized.len) {
        var used: u32 = 0;
        var produced: u32 = 0;
        const mode = if (fed + 1 == ref_sized.len) z.finish else z.run;
        step_rc = z.wasmos_zstd_step(stream.?, ref_sized[fed..].ptr, 1, &used, streamed[made..].ptr, @intCast(streamed.len - made), &produced, mode);
        fed += used;
        made += produced;
    }
    z.wasmos_zstd_free(stream);

    _ = wasmos.stdlib.println("libzstd_zig: size {d} hello {d} {d} round {d} {d} {d} {d} corrupt {d} truncated {d} stream {d} {d}", .{
        size, hello_rc, hn, crc, drc, n, same, corrupt_rc, truncated_rc, step_rc, made,
    }) catch {};
    return 0;
}
