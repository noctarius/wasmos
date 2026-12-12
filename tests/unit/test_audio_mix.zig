//! Host unit suite for the audio service's sample path (src/services/audio/
//! mix.zig): format widening, channel duplication, linear resampling, 32-bit
//! mixing and the saturating volume.
const std = @import("std");
const mix = @import("mix");

fn s16(v: i16) [2]u8 {
    const u: u16 = @bitCast(v);
    return .{ @truncate(u), @truncate(u >> 8) };
}

fn outSample(out: []const u8, i: usize) i16 {
    return @bitCast(@as(u16, out[2 * i]) | (@as(u16, out[2 * i + 1]) << 8));
}

test "frame sizes and the supported set" {
    try std.testing.expectEqual(@as(u32, 1), mix.frameBytes(mix.FMT_U8, 1));
    try std.testing.expectEqual(@as(u32, 4), mix.frameBytes(mix.FMT_S16LE, 2));
    try std.testing.expectEqual(@as(u32, 0), mix.frameBytes(mix.FMT_S16LE, 3));
    try std.testing.expectEqual(@as(u32, 0), mix.frameBytes(99, 2));
    try std.testing.expect(mix.supported(mix.FMT_U8, 1, 8000));
    try std.testing.expect(!mix.supported(mix.FMT_U8, 1, 7999));
    try std.testing.expect(!mix.supported(mix.FMT_S16LE, 2, 48001));
}

test "48 kHz stereo S16 passes through unchanged, one frame behind" {
    var conv = mix.Converter.init(mix.FMT_S16LE, 2, 48000);
    var in: [16]u8 = undefined;
    const vals = [_]i16{ 100, -100, 200, -200, 300, -300, 400, -400 };
    for (vals, 0..) |v, i| @memcpy(in[2 * i .. 2 * i + 2], &s16(v));
    var acc: [8]i32 = @splat(0);
    var consumed: usize = 0;
    const n = conv.mix(&in, &consumed, &acc, 4);
    // Four input frames give three output frames: the last waits for a fifth.
    try std.testing.expectEqual(@as(usize, 3), n);
    try std.testing.expectEqual(@as(usize, 16), consumed);
    try std.testing.expectEqualSlices(i32, &.{ 100, -100, 200, -200, 300, -300 }, acc[0..6]);
}

test "U8 mono widens and duplicates to both channels" {
    var conv = mix.Converter.init(mix.FMT_U8, 1, 48000);
    const in = [_]u8{ 128, 255, 0, 128 };
    var acc: [8]i32 = @splat(0);
    var consumed: usize = 0;
    const n = conv.mix(&in, &consumed, &acc, 4);
    try std.testing.expectEqual(@as(usize, 3), n);
    try std.testing.expectEqualSlices(i32, &.{ 0, 0, 127 << 8, 127 << 8, -128 << 8, -128 << 8 }, acc[0..6]);
}

test "24 kHz resamples to twice the frames, interpolating between inputs" {
    var conv = mix.Converter.init(mix.FMT_S16LE, 1, 24000);
    var in: [6]u8 = undefined;
    @memcpy(in[0..2], &s16(0));
    @memcpy(in[2..4], &s16(1000));
    @memcpy(in[4..6], &s16(2000));
    var acc: [16]i32 = @splat(0);
    var consumed: usize = 0;
    const n = conv.mix(&in, &consumed, &acc, 8);
    try std.testing.expectEqual(@as(usize, 4), n);
    try std.testing.expectEqualSlices(i32, &.{ 0, 0, 500, 500, 1000, 1000, 1500, 1500 }, acc[0..8]);
}

test "a conversion split across calls matches one call" {
    var whole = mix.Converter.init(mix.FMT_S16LE, 2, 44100);
    var split = mix.Converter.init(mix.FMT_S16LE, 2, 44100);
    var in: [400]u8 = undefined;
    for (0..100) |i| {
        const v: i16 = @intCast(@as(i32, @intCast(i * 37 % 2000)) - 1000);
        @memcpy(in[4 * i .. 4 * i + 2], &s16(v));
        @memcpy(in[4 * i + 2 .. 4 * i + 4], &s16(-v));
    }
    var a: [400]i32 = @splat(0);
    var b: [400]i32 = @splat(0);
    var used: usize = 0;
    const na = whole.mix(&in, &used, &a, 200);
    var pos: usize = 0;
    var nb: usize = 0;
    while (pos < in.len) {
        const end = @min(in.len, pos + 52);
        var c: usize = 0;
        nb += split.mix(in[pos..end], &c, b[2 * nb ..], 200 - nb);
        pos += c;
        if (c == 0) break;
    }
    try std.testing.expectEqual(na, nb);
    try std.testing.expectEqualSlices(i32, a[0 .. 2 * na], b[0 .. 2 * nb]);
}

test "mixing adds streams and the volume saturates" {
    const acc = [_]i32{ 30000, -30000, 20000, -20000 };
    var out: [8]u8 = undefined;
    var sum = [_]i32{ 0, 0, 0, 0 };
    for (0..4) |i| sum[i] = acc[i] * 2;
    mix.finish(&sum, &out, 2, mix.UNITY);
    try std.testing.expectEqual(@as(i16, 32767), outSample(&out, 0));
    try std.testing.expectEqual(@as(i16, -32768), outSample(&out, 1));
    try std.testing.expectEqual(@as(i16, 32767), outSample(&out, 2));
    mix.finish(&acc, &out, 2, mix.UNITY / 2);
    try std.testing.expectEqual(@as(i16, 15000), outSample(&out, 0));
    try std.testing.expectEqual(@as(i16, -10000), outSample(&out, 3));
}

test "flush plays out the frame the resampler held back" {
    // Regression: Copilot review on #457 -- the converter reads one frame
    // ahead, and a stream closed once its ring was empty lost that last
    // frame; a one-frame stream played nothing.
    var conv = mix.Converter.init(mix.FMT_S16LE, 1, 48000);
    var in: [8]u8 = undefined;
    for ([_]i16{ 100, 200, 300, 400 }, 0..) |v, i| @memcpy(in[2 * i .. 2 * i + 2], &s16(v));
    var acc: [16]i32 = @splat(0);
    var consumed: usize = 0;
    var n = conv.mix(&in, &consumed, &acc, 8);
    while (true) {
        const r = conv.flush(acc[2 * n ..], 8 - n);
        n += r.produced;
        if (r.done) break;
    }
    try std.testing.expectEqual(@as(usize, 4), n);
    try std.testing.expectEqualSlices(i32, &.{ 100, 100, 200, 200, 300, 300, 400, 400 }, acc[0..8]);

    var one = mix.Converter.init(mix.FMT_S16LE, 2, 48000);
    var frame: [4]u8 = undefined;
    @memcpy(frame[0..2], &s16(-7));
    @memcpy(frame[2..4], &s16(7));
    var acc1: [4]i32 = @splat(0);
    try std.testing.expectEqual(@as(usize, 0), one.mix(&frame, &consumed, &acc1, 2));
    const r1 = one.flush(&acc1, 2);
    try std.testing.expect(r1.done);
    try std.testing.expectEqual(@as(usize, 1), r1.produced);
    try std.testing.expectEqualSlices(i32, &.{ -7, 7 }, acc1[0..2]);
}

test "flush of a resampled stream ends on its last input frame" {
    var conv = mix.Converter.init(mix.FMT_S16LE, 1, 24000);
    var in: [6]u8 = undefined;
    for ([_]i16{ 0, 1000, 2000 }, 0..) |v, i| @memcpy(in[2 * i .. 2 * i + 2], &s16(v));
    var acc: [32]i32 = @splat(0);
    var consumed: usize = 0;
    var n = conv.mix(&in, &consumed, &acc, 16);
    const r = conv.flush(acc[2 * n ..], 16 - n);
    try std.testing.expect(r.done);
    n += r.produced;
    // 0, 500, 1000, 1500, then the last input held for its own duration:
    // three inputs at 24 kHz are six outputs at 48 kHz.
    try std.testing.expectEqual(@as(usize, 6), n);
    try std.testing.expectEqual(@as(i32, 2000), acc[2 * 4]);
    try std.testing.expectEqual(@as(i32, 2000), acc[2 * 5]);
}

test "a stream's own volume scales what it adds, the held frame included" {
    var conv = mix.Converter.init(mix.FMT_S16LE, 1, 48000);
    conv.gain = mix.UNITY / 4;
    var in: [6]u8 = undefined;
    for ([_]i16{ 4000, -8000, 12000 }, 0..) |v, i| @memcpy(in[2 * i .. 2 * i + 2], &s16(v));
    var acc: [16]i32 = @splat(1);
    var consumed: usize = 0;
    var n = conv.mix(&in, &consumed, &acc, 3);
    try std.testing.expectEqual(@as(usize, 2), n);
    while (true) {
        const r = conv.flush(acc[2 * n ..], 8 - n);
        n += r.produced;
        if (r.done) break;
    }
    try std.testing.expectEqual(@as(usize, 3), n);
    // Added on top of what the accumulator held: another stream's samples.
    try std.testing.expectEqualSlices(i32, &.{ 1001, 1001, -1999, -1999, 3001, 3001 }, acc[0..6]);
    // Silence at volume 0; flush keeps the stream's volume.
    conv.gain = 0;
    var z: [4]i32 = @splat(0);
    _ = conv.mix(&in, &consumed, &z, 2);
    try std.testing.expectEqualSlices(i32, &.{ 0, 0, 0, 0 }, z[0..4]);
}

test "position counts what the card played, not what was mixed" {
    var pos = mix.Position{};
    // Two passes of 480 device frames, the stream in all of both.
    pos.record(0, 480);
    pos.record(480, 480);
    try std.testing.expectEqual(@as(u64, 0), pos.played(0));
    try std.testing.expectEqual(@as(u64, 480), pos.played(480));
    // The stream runs dry 100 frames into the third pass; the card plays on.
    pos.record(960, 100);
    try std.testing.expectEqual(@as(u64, 1000), pos.played(1000));
    try std.testing.expectEqual(@as(u64, 1060), pos.played(1060));
    // Past its last frame, every frame mixed has been played.
    try std.testing.expectEqual(@as(u64, 1060), pos.played(5000));
    // A pass it gave nothing to does not move it.
    pos.record(5000, 0);
    try std.testing.expectEqual(@as(u64, 1060), pos.played(5000));
}

test "a stream that joins late starts at zero" {
    var pos = mix.Position{};
    pos.record(96000, 240);
    try std.testing.expectEqual(@as(u64, 0), pos.played(95000));
    try std.testing.expectEqual(@as(u64, 120), pos.played(96120));
    try std.testing.expectEqual(@as(u64, 240), pos.played(96240));
}

test "output frames convert to the stream's own frames" {
    const c = mix.Converter.init(mix.FMT_S16LE, 2, 24000);
    try std.testing.expectEqual(@as(u64, 24000), mix.streamFrames(48000, c.step));
    const d = mix.Converter.init(mix.FMT_S16LE, 2, 48000);
    try std.testing.expectEqual(@as(u64, 480), mix.streamFrames(480, d.step));
}

test "position never moves back when a stream resumes after running dry" {
    // Regression: Copilot review on #477 -- the stream's end jumped across
    // the gap, so the card advancing read as the stream rewinding: 240
    // played, then 0.
    var pos = mix.Position{};
    pos.record(0, 480);
    try std.testing.expectEqual(@as(u64, 240), pos.played(240));
    // Dry for one pass, then back for 240 frames.
    pos.record(960, 240);
    try std.testing.expectEqual(@as(u64, 480), pos.played(480));
    // Inside the gap the card plays nothing of the stream.
    try std.testing.expectEqual(@as(u64, 480), pos.played(900));
    // Into the resumed run, and past it.
    try std.testing.expectEqual(@as(u64, 580), pos.played(1060));
    try std.testing.expectEqual(@as(u64, 720), pos.played(1200));
    try std.testing.expectEqual(@as(u64, 720), pos.played(4000));
}
