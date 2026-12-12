//! Host tests for src/libc/zig/wav.zig, the WAV header `play` and the media
//! player read.
const std = @import("std");
const wav = @import("wav");

/// A WAV with one "fmt " chunk (PCM, `channels`, `rate`, `bits`) and then
/// `chunks` raw, into `buf`.
fn build(buf: []u8, channels: u16, rate: u32, bits: u16, chunks: []const u8) []const u8 {
    var n: usize = 0;
    const put = struct {
        fn f(b: []u8, at: *usize, bytes: []const u8) void {
            @memcpy(b[at.* .. at.* + bytes.len], bytes);
            at.* += bytes.len;
        }
    }.f;
    put(buf, &n, "RIFF\x00\x00\x00\x00WAVEfmt \x10\x00\x00\x00\x01\x00");
    put(buf, &n, &std.mem.toBytes(std.mem.nativeToLittle(u16, channels)));
    put(buf, &n, &std.mem.toBytes(std.mem.nativeToLittle(u32, rate)));
    put(buf, &n, &std.mem.toBytes(std.mem.nativeToLittle(u32, rate * channels * bits / 8)));
    put(buf, &n, &std.mem.toBytes(std.mem.nativeToLittle(u16, channels * bits / 8)));
    put(buf, &n, &std.mem.toBytes(std.mem.nativeToLittle(u16, bits)));
    put(buf, &n, chunks);
    return buf[0..n];
}

test "a PCM WAV gives its format and its data" {
    var buf: [128]u8 = undefined;
    const w = wav.parse(build(&buf, 2, 44100, 16, "LIST\x02\x00\x00\x00abdata\x04\x00\x00\x00\x01\x02\x03\x04")).?;
    try std.testing.expectEqual(wav.Format.s16le, w.format);
    try std.testing.expectEqual(@as(u32, 2), w.channels);
    try std.testing.expectEqual(@as(u32, 44100), w.rate);
    try std.testing.expectEqualSlices(u8, "\x01\x02\x03\x04", w.data);
}

test "a data chunk longer than the file gives what the file holds" {
    var buf: [128]u8 = undefined;
    const w = wav.parse(build(&buf, 1, 8000, 8, "data\x10\x00\x00\x00\x80\x81")).?;
    try std.testing.expectEqualSlices(u8, "\x80\x81", w.data);
    try std.testing.expectEqual(@as(u32, 16), w.data_size);
}

// Regression: review of #541 -- chunk sizes are the file's, and body + size
// was computed in usize (32 bits on wasm32): a size near 4 GiB wrapped, so a
// skipped chunk sent the walk back to where it was (the player hung) and a
// data chunk's end fell before its start (a slice past the file).
test "a chunk size that would wrap the walk ends it" {
    var buf: [128]u8 = undefined;
    try std.testing.expect(wav.parse(build(&buf, 2, 44100, 16, "junk\xf8\xff\xff\xffdata\x04\x00\x00\x00\x01\x02\x03\x04")) == null);
}

test "a data chunk claiming nearly 4 GiB gives only what the file holds" {
    var buf: [128]u8 = undefined;
    const w = wav.parse(build(&buf, 2, 44100, 16, "data\xff\xff\xff\xff\x01\x02")).?;
    try std.testing.expectEqualSlices(u8, "\x01\x02", w.data);
}

test "not a WAV, or a WAV that is not PCM, is refused" {
    var buf: [128]u8 = undefined;
    try std.testing.expect(wav.parse("OggS0000000000000000") == null);
    var bad = build(&buf, 2, 44100, 24, "data\x00\x00\x00\x00");
    try std.testing.expect(wav.parse(bad) == null);
    bad = build(&buf, 0, 44100, 16, "data\x00\x00\x00\x00");
    try std.testing.expect(wav.parse(bad) == null);
}
