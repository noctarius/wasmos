//! mix.zig — the audio service's sample path: conversion of a client stream to
//! the canonical format (S16LE, stereo, 48 kHz), linear resampling, mixing in
//! 32 bits, the per-stream and master volumes, and the accounting that turns
//! mixed frames into a played position (docs/architecture/39-audio.md,
//! "Canonical Format", "Position and Latency"). Pure functions over caller memory, so the host unit
//! suite runs exactly the code the service runs.

pub const FMT_U8: u32 = 1;
pub const FMT_S16LE: u32 = 2;

pub const OUT_RATE: u32 = 48000;
pub const MIN_RATE: u32 = 8000;
pub const MAX_RATE: u32 = 48000;

/// Q16 unity for the per-stream and master volumes.
pub const UNITY: u32 = 65536;

/// Bytes of one input frame, or 0 for a format or channel count the service
/// does not take.
pub fn frameBytes(format: u32, channels: u32) u32 {
    if (channels != 1 and channels != 2) return 0;
    return switch (format) {
        FMT_U8 => channels,
        FMT_S16LE => 2 * channels,
        else => 0,
    };
}

pub fn supported(format: u32, channels: u32, rate: u32) bool {
    return frameBytes(format, channels) != 0 and rate >= MIN_RATE and rate <= MAX_RATE;
}

/// One client stream's conversion state. The resampler holds two input frames
/// (`prev`, `cur`) and the output position between them in Q16 (`frac`); it
/// reads one frame ahead of what it has played, so a stream's last input frame
/// is heard only once a further frame follows it.
pub const Flush = struct { produced: usize, done: bool };

pub const Converter = struct {
    format: u32 = FMT_S16LE,
    channels: u32 = 2,
    /// Input frames per output frame, Q16.
    step: u32 = UNITY,
    frac: u32 = 0,
    prev: [2]i32 = .{ 0, 0 },
    cur: [2]i32 = .{ 0, 0 },
    /// Input frames held: 0, 1 (prev) or 2 (prev and cur).
    have: u8 = 0,
    /// `flush` has moved the last input frame into `prev`.
    tail: bool = false,
    /// The stream's own volume, Q16, applied to every frame it adds.
    gain: u32 = UNITY,

    pub fn init(format: u32, channels: u32, rate: u32) Converter {
        return .{
            .format = format,
            .channels = channels,
            .step = @intCast((@as(u64, rate) << 16) / OUT_RATE),
        };
    }

    /// An interpolated sample at the stream's own volume.
    fn scaled(self: *const Converter, v: i64) i32 {
        if (self.gain == UNITY) return @intCast(v);
        return @intCast((v * self.gain) >> 16);
    }

    fn decode(self: *const Converter, in: []const u8) [2]i32 {
        var s: [2]i32 = undefined;
        var c: usize = 0;
        while (c < self.channels) : (c += 1) {
            s[c] = switch (self.format) {
                FMT_U8 => (@as(i32, in[c]) - 128) << 8,
                else => @as(i32, @as(i16, @bitCast(@as(u16, in[2 * c]) | (@as(u16, in[2 * c + 1]) << 8)))),
            };
        }
        if (self.channels == 1) s[1] = s[0];
        return s;
    }

    /// Convert input bytes `in` (whole frames) into up to `out_frames`
    /// canonical frames, ADDED into `acc` (interleaved left/right, 32 bits).
    /// Stops when `acc` is full or the input runs out; returns the output
    /// frames produced and sets `consumed` to the input bytes taken. Input it
    /// did not take stays the caller's to offer again.
    pub fn mix(self: *Converter, in: []const u8, consumed: *usize, acc: []i32, out_frames: usize) usize {
        const fb = frameBytes(self.format, self.channels);
        var pos: usize = 0;
        var o: usize = 0;
        outer: while (o < out_frames) {
            while (self.have < 2 or self.frac >= UNITY) {
                if (pos + fb > in.len) break :outer;
                const f = self.decode(in[pos .. pos + fb]);
                pos += fb;
                if (self.have == 0) {
                    self.prev = f;
                    self.have = 1;
                } else if (self.have == 1) {
                    self.cur = f;
                    self.have = 2;
                } else {
                    self.prev = self.cur;
                    self.cur = f;
                    self.frac -= UNITY;
                }
            }
            const t: i64 = self.frac;
            var c: usize = 0;
            while (c < 2) : (c += 1) {
                const a: i64 = self.prev[c];
                const b: i64 = self.cur[c];
                acc[2 * o + c] += self.scaled(a + @divFloor((b - a) * t, UNITY));
            }
            self.frac += self.step;
            o += 1;
        }
        consumed.* = pos;
        return o;
    }

    /// End of stream: emit what the converter holds, ADDED into `acc` like
    /// `mix`, up to `out_frames`. The last input frame plays for its own duration
    /// at the stream's rate, so a stream's output totals its input frames times
    /// 48000 / rate. Returns the frames produced and whether the converter is
    /// empty; call again with fresh room until it is.
    pub fn flush(self: *Converter, acc: []i32, out_frames: usize) Flush {
        if (self.have == 0) return .{ .produced = 0, .done = true };
        if (self.have == 1) {
            self.cur = self.prev;
            self.have = 2;
            self.tail = true;
            self.frac = 0;
        }
        var o: usize = 0;
        while (o < out_frames) {
            if (self.frac >= UNITY) {
                if (self.tail) {
                    self.* = .{ .format = self.format, .channels = self.channels, .step = self.step, .gain = self.gain };
                    return .{ .produced = o, .done = true };
                }
                self.prev = self.cur;
                self.frac -= UNITY;
                self.tail = true;
            }
            const t: i64 = self.frac;
            var c: usize = 0;
            while (c < 2) : (c += 1) {
                const a: i64 = self.prev[c];
                const b: i64 = self.cur[c];
                acc[2 * o + c] += self.scaled(a + @divFloor((b - a) * t, UNITY));
            }
            self.frac += self.step;
            o += 1;
        }
        return .{ .produced = o, .done = false };
    }
};

/// Scale the mix by `volume` (Q16) and saturate it to S16LE into `out`
/// (4 bytes a frame).
pub fn finish(acc: []const i32, out: []u8, frames: usize, volume: u32) void {
    var i: usize = 0;
    while (i < frames * 2) : (i += 1) {
        var v: i64 = (@as(i64, acc[i]) * volume) >> 16;
        if (v > 32767) v = 32767;
        if (v < -32768) v = -32768;
        const u: u16 = @bitCast(@as(i16, @intCast(v)));
        out[2 * i] = @truncate(u);
        out[2 * i + 1] = @truncate(u >> 8);
    }
}

/// Output frames (48 kHz) expressed in a stream's own frames: the input the
/// converter consumes for them at `step` (Converter.step).
pub fn streamFrames(out_frames: u64, step: u32) u64 {
    return (out_frames * step) >> 16;
}

/// How much of one stream the card has played.
///
/// Positions are device frames: the count of output frames written to the
/// device stream since the service started. A mix pass writes `n` device
/// frames from device position `start`, and a stream contributes the first
/// `k <= n` of them (it adds from the pass's start until its ring runs dry).
/// The stream's frames form contiguous runs; the last run and the end of the
/// one before it are kept. Frames in the last run are played as the card
/// passes them, and every frame before it once the card passes the previous
/// run's end. That is exact while at most one gap lies ahead of the card;
/// with more, older frames are counted as the card reaches the previous run's
/// end. The count never moves back.
pub const Position = struct {
    /// Output frames of the stream mixed into the device stream.
    mixed: u64 = 0,
    /// The device position just after the stream's last mixed frame.
    end: u64 = 0,
    /// The last contiguous run: its first device frame, and the stream's
    /// frames mixed before it.
    run_start: u64 = 0,
    run_base: u64 = 0,
    /// The device position just after the run before the last one.
    prev_end: u64 = 0,
    /// The highest count reported.
    reported: u64 = 0,

    /// A pass starting at device position `start` took `frames` of the stream.
    pub fn record(self: *Position, start: u64, frames: u64) void {
        if (frames == 0) return;
        if (self.mixed == 0 or start != self.end) {
            self.prev_end = self.end;
            self.run_start = start;
            self.run_base = self.mixed;
        }
        self.mixed += frames;
        self.end = start + frames;
    }

    /// Output frames of the stream played once the card has played up to
    /// device position `device_played`.
    pub fn played(self: *Position, device_played: u64) u64 {
        const now: u64 = if (device_played >= self.end)
            self.mixed
        else if (device_played >= self.run_start)
            self.run_base + (device_played - self.run_start)
        else if (device_played >= self.prev_end)
            self.run_base
        else
            self.run_base -| (self.prev_end - device_played);
        if (now > self.reported) self.reported = now;
        return self.reported;
    }
};
