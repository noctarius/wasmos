//! play — play a WAV or MIDI file or a test tone through the audio service.
//!
//!     play [--volume <percent>] <file.wav | file.mid>
//!     play [--volume <percent>] --tone <hz> [--ms <duration>]
//!
//! A Standard MIDI File (it starts "MThd") is read whole and handed to the midi
//! service, which plays it with the system's General MIDI SoundFont; play
//! waits for the song's end (MIDI_IPC_END), closes it and exits.
//!
//! A WAV file must be PCM (format tag 1), 8- or 16-bit, mono or stereo, at
//! 8000-48000 Hz; the audio service converts it. The tone is a sine at half
//! scale, S16LE stereo at 48 kHz, 1000 ms unless `--ms` says otherwise. It is
//! rendered on the service's space announcements (audio.Renderer). `--volume`
//! sets the stream's own volume, 0-100 % of the stream's level. Once every
//! byte is taken, play reports the stream's position: the frames the card has
//! played and the frames still in flight.
//!
//! The whole utility is one stackless task under the async app wrapper: each
//! request is sent, its future awaited, and the task resumes at the next
//! state. The stream is produced on AUDIO_IPC_SPACE, never by polling, and the
//! stream is closed only once the service has taken every byte (the ring dies
//! with this process; docs/architecture/39-audio.md, "Ring lifetime").
const std = @import("std");
const wasmos = @import("wasmos.zig");
const co = @import("coroutine.zig");
const audio = @import("audio.zig");
const midi = @import("midi.zig");
const op = @import("wasmos_opcodes.zig");

const RING_CAPACITY: u32 = 32768;
const READ_CHUNK: usize = 4096;
const TONE_RATE: u32 = 48000;
const TONE_AMPLITUDE: f64 = 16384.0;

const State = enum {
    begin,
    file_opened,
    header_read,
    stream_opened,
    volume_set,
    stream_started,
    produce,
    data_read,
    position_read,
    stream_closed,
    file_closed,
    midi_read,
    midi_found,
    midi_opened,
    midi_volume_set,
    midi_playing,
    midi_ended,
    midi_closed,
};

var g_state: State = .begin;
var g_wait: ?*co.Future = null;
var g_stream: audio.Stream = .{};
var g_renderer: audio.Renderer = .{};
/// The stream's own volume, Q16; unity unless `--volume` says otherwise.
var g_volume: u32 = 65536;
/// Frames written to the stream, in its own format.
var g_frames_written: u64 = 0;
var g_fs: co.FsOperation = .{};
var g_fd: i32 = -1;
var g_status: i32 = 0;

/// The source: a tone, or a file whose data chunk is read on demand.
var g_tone_hz: u32 = 0;
var g_tone_frames_left: u64 = 0;
var g_tone_phase: u32 = 0;
var g_data_left: u64 = 0;
var g_file_eof: bool = false;
var g_path: [128:0]u8 = [_:0]u8{0} ** 128;

var g_buf: [READ_CHUNK]u8 = undefined;
var g_pending: []const u8 = &.{};
/// Bytes of a partial frame kept at the front of g_buf for the next read.
var g_carry: usize = 0;

/// A MIDI file, read whole before it goes to the midi service.
var g_midi_file: std.ArrayListUnmanaged(u8) = .empty;
var g_midi_lookup: midi.Lookup = .{};
var g_song: midi.Song = .{};

var g_format: u32 = audio.FMT_S16LE;
var g_channels: u32 = 2;
var g_rate: u32 = TONE_RATE;

fn say(comptime fmt: []const u8, args: anytype) void {
    wasmos.stdlib.println(fmt, args) catch {};
}

fn usage() u8 {
    say("usage: play [--volume <percent>] <file.wav|file.mid> | play [--volume <percent>] --tone <hz> [--ms <duration>]", .{});
    return 2;
}

fn parseU32(s: []const u8) ?u32 {
    return std.fmt.parseInt(u32, s, 10) catch null;
}

fn le16(b: []const u8) u16 {
    return @as(u16, b[0]) | (@as(u16, b[1]) << 8);
}

fn le32(b: []const u8) u32 {
    return @as(u32, b[0]) | (@as(u32, b[1]) << 8) | (@as(u32, b[2]) << 16) | (@as(u32, b[3]) << 24);
}

/// Parse a RIFF/WAVE header held in `bytes`: the "fmt " chunk sets the format
/// and the "data" chunk's payload starts the pending data. False when the file
/// is not a playable PCM WAV or its header does not fit the first read.
fn parseWav(bytes: []const u8) bool {
    if (bytes.len < 12 or !std.mem.eql(u8, bytes[0..4], "RIFF") or !std.mem.eql(u8, bytes[8..12], "WAVE")) return false;
    var pos: usize = 12;
    var have_fmt = false;
    while (pos + 8 <= bytes.len) {
        const id = bytes[pos .. pos + 4];
        const size = le32(bytes[pos + 4 .. pos + 8]);
        const body = pos + 8;
        if (std.mem.eql(u8, id, "fmt ")) {
            if (size < 16 or body + 16 > bytes.len) return false;
            const tag = le16(bytes[body .. body + 2]);
            const bits = le16(bytes[body + 14 .. body + 16]);
            if (tag != 1) return false;
            g_channels = le16(bytes[body + 2 .. body + 4]);
            g_rate = le32(bytes[body + 4 .. body + 8]);
            g_format = switch (bits) {
                8 => audio.FMT_U8,
                16 => audio.FMT_S16LE,
                else => return false,
            };
            have_fmt = true;
        } else if (std.mem.eql(u8, id, "data")) {
            if (!have_fmt) return false;
            g_data_left = size;
            const end = @min(bytes.len, body + size);
            g_pending = bytes[body..end];
            g_data_left -= g_pending.len;
            return true;
        }
        pos = body + size + (size & 1);
    }
    return false;
}

/// One turn of a sine at half scale, built at compile time; the tone is an
/// integer phase accumulator indexing it, so a sample costs a table read.
const SINE_BITS = 10;
const SINE = blk: {
    @setEvalBranchQuota(20000);
    var t: [1 << SINE_BITS]i16 = undefined;
    for (&t, 0..) |*v, i| {
        const x = 2.0 * std.math.pi * @as(f64, @floatFromInt(i)) / @as(f64, @floatFromInt(t.len));
        v.* = @intFromFloat(@round(@sin(x) * TONE_AMPLITUDE));
    }
    break :blk t;
};

/// How much tone the ring holds ahead of the card: all of it (about 170 ms),
/// so a utility that is scheduled late under emulation still has frames queued.
const TONE_FILL_FRAMES: u32 = RING_CAPACITY / 4;

/// The tone's fill function: `want` frames, or what is left of the tone.
fn fillTone(user: ?*anyopaque, stream: *audio.Stream, want: u32) callconv(.c) void {
    _ = user;
    var frames: [256][2]i16 = undefined;
    // Phase per frame, a full turn being 2^32.
    const step: u32 = @intCast((@as(u64, g_tone_hz) << 32) / TONE_RATE);
    var left: u32 = want;
    while (g_tone_frames_left > 0 and left > 0) {
        var n: usize = @min(@as(u64, frames.len), g_tone_frames_left);
        if (n > left) n = left;
        for (frames[0..n]) |*f| {
            const v = SINE[g_tone_phase >> (32 - SINE_BITS)];
            f.* = .{ v, v };
            g_tone_phase +%= step;
        }
        const bytes: [*]const u8 = @ptrCast(&frames);
        const wrote = stream.write(bytes[0 .. n * 4]) / 4;
        g_frames_written += wrote;
        g_tone_frames_left -= wrote;
        left -= @intCast(wrote);
        if (wrote < n) return;
    }
}

fn sourceDone() bool {
    if (g_tone_hz != 0) return g_tone_frames_left == 0;
    return g_pending.len == 0 and (g_file_eof or g_data_left == 0);
}

/// Park on `f` and resume in `next`.
fn waitFor(f: ?*co.Future, next: State) i32 {
    g_wait = f orelse return fail("request could not be sent", -1);
    g_state = next;
    return co.TaskResult.yielded;
}

fn fail(what: []const u8, code: i32) i32 {
    say("play: {s} ({d})", .{ what, code });
    g_status = 1;
    g_stream.release();
    return co.TaskResult.complete;
}

fn task(user: ?*anyopaque, out: *usize) callconv(.c) i32 {
    _ = user;
    out.* = 0;
    if (g_wait) |f| {
        switch (f.awaitValue()) {
            .pending => return co.TaskResult.yielded,
            .invalid => return fail("await refused", -1),
            .failed => |s| if (g_state != .produce) return fail("request failed", s),
            .ready => {},
        }
        g_wait = null;
    }
    while (true) switch (g_state) {
        .begin => {
            const service = audio.lookup(wasmos.startup.procEndpoint()) orelse return fail("no audio service", -1);
            const loop = co.asyncEventLoop() orelse return fail("no event loop", -1);
            if (g_renderer.register(loop) != 0) return fail("handler table full", -1);
            g_stream.service = service;
            if (g_tone_hz == 0) return waitFor(co.fsOpenStart(&g_fs, &g_path, 0), .file_opened);
            g_state = .stream_opened;
            return openStream(service);
        },
        .file_opened => {
            g_fd = co.fsFinish(&g_fs, null);
            if (g_fd < 0) return fail("cannot open file", g_fd);
            return waitFor(co.fsReadStart(&g_fs, g_fd, g_buf.len), .header_read);
        },
        .header_read => {
            const n = co.fsFinish(&g_fs, g_buf[0..]);
            if (n >= 4 and std.mem.eql(u8, g_buf[0..4], "MThd")) {
                g_midi_file.appendSlice(std.heap.wasm_allocator, g_buf[0..@intCast(n)]) catch return fail("out of memory", -1);
                return waitFor(co.fsReadStart(&g_fs, g_fd, g_buf.len), .midi_read);
            }
            if (n <= 0 or !parseWav(g_buf[0..@intCast(n)])) return fail("not a playable WAV or MIDI file", n);
            say("play: {d} Hz, {d} channel(s), {d}-bit", .{ g_rate, g_channels, if (g_format == audio.FMT_U8) @as(u32, 8) else 16 });
            return openStream(g_stream.service);
        },
        .stream_opened => {
            const rc = g_stream.result();
            if (rc != 0) return fail("the audio service refused the stream", rc);
            if (g_tone_hz != 0) {
                g_renderer.add(&g_stream, fillTone, null, TONE_FILL_FRAMES);
            } else {
                g_renderer.add(&g_stream, fillFile, null, RING_CAPACITY / g_stream.frame_bytes);
            }
            if (g_volume != 65536) return waitFor(g_stream.setVolumeStart(g_volume), .volume_set);
            g_state = .volume_set;
        },
        .volume_set => {
            if (g_volume != 65536) {
                const rc = g_stream.result();
                if (rc != 0) return fail("the audio service refused the volume", rc);
            }
            g_state = .produce;
            produce();
            return waitFor(g_stream.startStart(), .stream_started);
        },
        .stream_started => {
            const rc = g_stream.result();
            if (rc != 0) return fail("the audio service refused to start", rc);
            g_state = .produce;
        },
        .produce => {
            produce();
            if (sourceDone() and g_stream.queued() == 0) {
                return waitFor(g_stream.positionStart(), .position_read);
            }
            // Read on once what is left cannot make a whole frame. A read may
            // split a frame, so that partial frame moves to the front of the
            // buffer and the next read lands behind it.
            if (g_tone_hz == 0 and g_pending.len < g_stream.frame_bytes and !g_file_eof and g_data_left > 0) {
                g_carry = g_pending.len;
                std.mem.copyForwards(u8, g_buf[0..g_carry], g_pending);
                g_pending = &.{};
                const room = g_buf.len - g_carry;
                const want: usize = @intCast(@min(@as(u64, room), g_data_left));
                return waitFor(co.fsReadStart(&g_fs, g_fd, want), .data_read);
            }
            // Arm first, then look again: space the service made before the
            // arm has already been announced.
            const space = g_stream.spaceFuture();
            produce();
            if (sourceDone() and g_stream.queued() == 0) continue;
            return waitFor(space, .produce);
        },
        .data_read => {
            const n = co.fsFinish(&g_fs, g_buf[g_carry..]);
            if (n <= 0) {
                g_file_eof = true;
            } else {
                const got: usize = @intCast(n);
                g_pending = g_buf[0 .. g_carry + got];
                g_data_left -|= got;
            }
            g_carry = 0;
            g_state = .produce;
        },
        .position_read => {
            const rc = g_stream.result();
            if (rc != 0) return fail("the audio service refused the position", rc);
            say("play: wrote {d} frames, played {d}, in flight {d}", .{ g_frames_written, g_stream.played, g_stream.latency });
            return waitFor(g_stream.closeStart(), .stream_closed);
        },
        .stream_closed => {
            g_stream.release();
            if (g_fd >= 0) return waitFor(co.fsCloseStart(&g_fs, g_fd), .file_closed);
            return co.TaskResult.complete;
        },
        .file_closed => {
            _ = co.fsFinish(&g_fs, null);
            return co.TaskResult.complete;
        },
        .midi_read => {
            const n = co.fsFinish(&g_fs, g_buf[0..]);
            if (n > 0) {
                g_midi_file.appendSlice(std.heap.wasm_allocator, g_buf[0..@intCast(n)]) catch return fail("out of memory", -1);
                return waitFor(co.fsReadStart(&g_fs, g_fd, g_buf.len), .midi_read);
            }
            say("play: MIDI file, {d} bytes", .{g_midi_file.items.len});
            const loop = co.asyncEventLoop() orelse return fail("no event loop", -1);
            if (loop.register(op.MIDI_IPC_END, onMidiEnd, null) != 0) return fail("handler table full", -1);
            return waitFor(g_midi_lookup.start(wasmos.startup.procEndpoint(), co.asyncReplyEndpoint()), .midi_found);
        },
        .midi_found => {
            const service = g_midi_lookup.result() orelse return fail("no midi service", -1);
            return waitFor(g_song.openStart(service, co.asyncReplyEndpoint(), g_midi_file.items), .midi_opened);
        },
        .midi_opened => {
            const rc = g_song.result();
            if (rc != 0) return fail("the midi service refused the song", rc);
            if (g_volume != 65536) return waitFor(g_song.volumeStart(g_volume), .midi_volume_set);
            g_state = .midi_volume_set;
        },
        .midi_volume_set => {
            if (g_volume != 65536) {
                const rc = g_song.result();
                if (rc != 0) return fail("the midi service refused the volume", rc);
            }
            // Armed before PLAY: a short song may end before PLAY's answer is
            // read.
            _ = g_song.endFuture();
            return waitFor(g_song.playStart(), .midi_playing);
        },
        .midi_playing => {
            const rc = g_song.result();
            if (rc != 0) return fail("the midi service refused to play", rc);
            return waitFor(&g_song.end_future, .midi_ended);
        },
        .midi_ended => return waitFor(g_song.closeStart(), .midi_closed),
        .midi_closed => {
            const rc = g_song.result();
            if (rc != 0) return fail("the midi service refused to close the song", rc);
            return waitFor(co.fsCloseStart(&g_fs, g_fd), .file_closed);
        },
    };
}

fn onMidiEnd(user: ?*anyopaque, msg: *const co.IpcMessage) callconv(.c) void {
    _ = user;
    g_song.onEnd(msg);
}

fn openStream(service: i32) i32 {
    if (!g_stream.prepare(service, co.asyncReplyEndpoint(), g_format, g_channels, g_rate, RING_CAPACITY)) {
        return fail("cannot set up the stream ring", -1);
    }
    return waitFor(g_stream.openStart(), .stream_opened);
}

/// The file's fill function: up to `want` frames of what has been read.
fn fillFile(user: ?*anyopaque, stream: *audio.Stream, want: u32) callconv(.c) void {
    _ = user;
    const limit: usize = @as(usize, want) * stream.frame_bytes;
    const n = stream.write(g_pending[0..@min(g_pending.len, limit)]);
    g_frames_written += n / stream.frame_bytes;
    g_pending = g_pending[n..];
}

/// Move whatever the source has into the ring.
fn produce() void {
    g_stream.render();
    // A trailing partial frame can never be played.
    if (g_tone_hz == 0 and g_pending.len < g_stream.frame_bytes and (g_file_eof or g_data_left == 0)) g_pending = &.{};
}

pub fn main() u8 {
    const args = wasmos.cliArgs();
    var i: usize = 0;
    if (args.len > 0 and (std.mem.endsWith(u8, args[0], "play") or std.mem.endsWith(u8, args[0], ".wap"))) i = 1;
    var ms: u32 = 1000;
    var file: ?[]const u8 = null;
    while (i < args.len) : (i += 1) {
        if (std.mem.eql(u8, args[i], "--tone") and i + 1 < args.len) {
            i += 1;
            g_tone_hz = parseU32(args[i]) orelse return usage();
        } else if (std.mem.eql(u8, args[i], "--volume") and i + 1 < args.len) {
            i += 1;
            const percent = parseU32(args[i]) orelse return usage();
            if (percent > 100) return usage();
            g_volume = percent * 65536 / 100;
        } else if (std.mem.eql(u8, args[i], "--ms") and i + 1 < args.len) {
            i += 1;
            ms = parseU32(args[i]) orelse return usage();
        } else if (args[i].len > 0 and args[i][0] != '-' and file == null) {
            file = args[i];
        } else {
            return usage();
        }
    }
    if (g_tone_hz == 0) {
        const path = file orelse return usage();
        if (path.len >= g_path.len) return usage();
        @memcpy(g_path[0..path.len], path);
        g_path[path.len] = 0;
    } else {
        if (g_tone_hz < 20 or g_tone_hz > 20000) return usage();
        g_tone_frames_left = @as(u64, ms) * TONE_RATE / 1000;
    }
    const rc = co.runAsyncTask(task);
    if (rc < 0) g_status = 1;
    if (g_status == 0) say("play: done", .{});
    return if (g_status == 0) 0 else 1;
}
