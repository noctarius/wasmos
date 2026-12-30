//! player — the media player: a playlist of sound files, played through the
//! audio service (docs/architecture/39-audio.md, "Music").
//!
//!     player [file ...]
//!
//! A libui window in explorer's style: a display (the track, its format, the
//! time, a level visualizer), a seek slider, transport buttons (previous,
//! play/pause, stop, next) with a volume slider, and the playlist with Add
//! and Remove. Files come from the command line (explorer starts the player
//! on a sound file this way), from Add, which asks the system file chooser
//! (FILECHOOSER_IPC_OPEN_REQ, a dialog shown over this window), and play in
//! order; the first one given plays at once.
//!
//! What a file is comes from its first bytes, as in `play`: RIFF/WAVE is PCM
//! played as it is; Ogg Vorbis, MP3 and FLAC are decoded by libaudiocodec;
//! a Standard MIDI File goes to the midi service. A file is read whole (the
//! decoders read it in place, the midi service takes it in one buffer). PCM
//! of either kind is rendered on AUDIO_IPC_SPACE through the stream's
//! renderer, so each announcement decodes only what refills the ring.
//!
//! Keys, with the display focused (it is the window's keyboard target):
//! Space plays or pauses, S stops, N and P go to the next and previous track,
//! Left and Right seek 5 s, + and - change the volume, O adds a file.
//!
//! Every request to the audio and midi services and the file chooser is an
//! intent on the window's own loop, sent from the window's endpoint; the file
//! is read through the libsys fs layer on that loop's fs channel, in its
//! callback form. Each answer runs the next step. Nothing blocks. The services are
//! found by name (watchService), so a service started later, or again, is
//! picked up. What the player does is printed ("player: ...") for tests.
const std = @import("std");
const wasmos = @import("wasmos.zig");
const libui = @import("libui.zig");
const co = @import("coroutine.zig");
const audio = @import("audio.zig");
const driver = @import("driver.zig");
const codec = @import("audiocodec.zig");
const fc = @import("filechooser.zig");
const wav = @import("wav.zig");
const op = @import("wasmos_opcodes.zig");
const status = @import("wasmos_status.zig");

extern "wasmos" fn fs_endpoint() callconv(.c) i32;
extern "wasmos" fn sched_ticks() callconv(.c) i32;

// --- Look (explorer's palette) -------------------------------------------------------

const COLOR_WINDOW: u32 = 0xFF121821;
const COLOR_BAR: u32 = 0xFF171E29;
const COLOR_FIELD: u32 = 0xFF0E131A;
const COLOR_BORDER: u32 = 0xFF2A3546;
const COLOR_HOVER: u32 = 0xFF232D3C;
const COLOR_TEXT: u32 = 0xFFE4EAF2;
const COLOR_MUTED: u32 = 0xFF8798AD;
const COLOR_ACCENT: u32 = 0xFF5B9BE6;

const FONT_ROBOTO: i32 = 1;
const FONT_MONO: i32 = 2;

const WINDOW_W: i32 = 440;
const WINDOW_H: i32 = 500;
const DISPLAY_H: i32 = 112;
const SEEK_H: i32 = 26;
const TRANSPORT_H: i32 = 40;
const TOOLS_H: i32 = 36;
const BUTTON_W: i32 = 40;
const ICON_PX: i32 = 18;
const BARS: usize = 24;

// --- State ------------------------------------------------------------------------------

var g_ui: libui.Context = undefined;
var g_proc_ep: i32 = -1;
var g_audio_ep: i32 = -1;
var g_midi_ep: i32 = -1;
/// A MIDI track is loaded and waits for the midi service's watch to bind:
/// the audio and midi watches answer in either order, and the command line's
/// files start once audio is known.
var g_midi_waiting = false;
var g_fc_ep: i32 = -1;
var g_ready = false;

var g_display_id: i32 = 0;
var g_seek_id: i32 = 0;
var g_play_id: i32 = 0;
var g_volume_id: i32 = 0;
var g_list_id: i32 = 0;
var g_time_id: i32 = 0;
var g_count_id: i32 = 0;

const alloc = std.heap.wasm_allocator;

fn say(comptime fmt: []const u8, args: anytype) void {
    wasmos.stdlib.println("player: " ++ fmt, args) catch {};
}

/// Request ids of this app's own intents come from the loop; a reply finds
/// its continuation by id, so nothing here matches answers by hand.
fn intent(dest: i32, msg_type: i32, args: [4]i32, on_reply: co.MessageFn, user: ?*anyopaque) bool {
    return g_ui.eventLoop().intentSend(dest, g_ui.eventEndpoint(), msg_type, args, on_reply, user, null) == 0;
}

fn ticksMs() u32 {
    // sched_ticks counts the 250 Hz scheduler timer (src/kernel/timer.c).
    return @as(u32, @bitCast(sched_ticks())) *% 4;
}

// --- Playlist -----------------------------------------------------------------------------

const Track = struct {
    path: []u8,
    /// The file name, NUL-terminated for libui.
    name: [:0]u8,
};

var g_tracks: std.ArrayListUnmanaged(Track) = .empty;
/// The track playing or paused, or the one Play starts; -1 for none.
var g_current: i32 = -1;

fn addTrack(path: []const u8) void {
    const owned = alloc.dupe(u8, path) catch return;
    const base = if (std.mem.findScalarLast(u8, path, '/')) |i| path[i + 1 ..] else path;
    const name = alloc.dupeSentinel(u8, base, 0) catch {
        alloc.free(owned);
        return;
    };
    g_tracks.append(alloc, .{ .path = owned, .name = name }) catch {
        alloc.free(owned);
        alloc.free(name);
        return;
    };
    _ = g_ui.listAppend(g_list_id, name.ptr);
    g_ui.markDirty();
    say("added {s}", .{path});
}

fn removeTrack(index: i32) void {
    if (index < 0 or index >= @as(i32, @intCast(g_tracks.items.len))) return;
    if (index == g_current) {
        if (busy()) return say("wait for the track to start", .{});
        stop();
    }
    const t = g_tracks.orderedRemove(@intCast(index));
    alloc.free(t.path);
    alloc.free(t.name);
    if (g_current > index) g_current -= 1;
    g_ui.listClear(g_list_id);
    for (g_tracks.items) |tr| _ = g_ui.listAppend(g_list_id, tr.name.ptr);
    if (g_current >= 0) _ = g_ui.listSelect(g_list_id, g_current);
    g_ui.markDirty();
}

// --- Reading a file whole (fs-manager, one request at a time) -----------------------------

const LOAD_CHUNK: u32 = 65536;
const PATH_MAX: usize = 256;

var g_file: std.ArrayListUnmanaged(u8) = .empty;
var g_fd: i32 = -1;
/// The load's request on the window loop's fs channel (the libsys fs layer,
/// doc 33 "Callbacks and cancel"): OPEN, then each READ straight into g_file.
/// One request at a time; it and its destination stay the load's until its
/// callback has run.
var g_load_req: co.FsRequest = .{};
/// Bumped whenever a load is abandoned, so the callback of a request it
/// cancels changes nothing.
var g_load_gen: usize = 0;

/// End the load in flight: its request is cancelled, which runs its callback
/// before returning (a no-op for the stale generation), so g_file is the
/// player's again.
fn loadCancel() void {
    g_load_gen +%= 1;
    g_load_req.cancel();
}

fn genOf(user: ?*anyopaque) usize {
    return @intFromPtr(user);
}

/// A CLOSE nobody waits for, on a record of its own that lives until its
/// callback frees it.
fn closeFd(fd: i32) void {
    const r = alloc.create(co.FsRequest) catch return;
    r.* = .{};
    const req = driver.FsFdReq{ .fd = @bitCast(fd), .arg1 = 0, .arg2 = 0, .reserved = 0 };
    if (r.sendCb(g_ui.eventLoop(), fs_endpoint(), op.FS_IPC_CLOSE_REQ, std.mem.asBytes(&req), null, onClosed, r) != 0) alloc.destroy(r);
}

fn onClosed(user: ?*anyopaque, req: *co.FsRequest, code: i32) callconv(.c) void {
    _ = req;
    _ = code;
    alloc.destroy(@as(*co.FsRequest, @ptrCast(@alignCast(user.?))));
}

fn loadFailed(what: []const u8, code: i32) void {
    loadCancel();
    if (g_fd >= 0) closeFd(g_fd);
    g_fd = -1;
    say("cannot read {s}: {s} ({d})", .{ trackName(), what, code });
    g_state = .stopped;
    if (runDeferred()) return;
    refresh();
}

fn onIgnored(user: ?*anyopaque, msg: *const co.IpcMessage) callconv(.c) void {
    _ = user;
    _ = msg;
}

/// Read the current track whole into g_file, then start it.
fn loadStart() void {
    const path = g_tracks.items[@intCast(g_current)].path;
    loadCancel();
    g_file.clearRetainingCapacity();
    if (path.len >= PATH_MAX) return loadFailed("path too long", status.WASMOS_ERR_FS_PATH_TOO_LONG);
    var path_z: [PATH_MAX:0]u8 = @splat(0);
    @memcpy(path_z[0..path.len], path);
    g_state = .loading;
    refresh();
    const rc = g_load_req.pathSendCb(g_ui.eventLoop(), fs_endpoint(), op.FS_IPC_OPEN_REQ, &path_z, 0, null, onOpened, @ptrFromInt(g_load_gen));
    if (rc != 0) return loadFailed("open not sent", rc);
}

fn onOpened(user: ?*anyopaque, req: *co.FsRequest, code: i32) callconv(.c) void {
    if (genOf(user) != g_load_gen) return;
    if (code != 0) return loadFailed("open", code);
    g_fd = req.reply().arg0;
    if (g_deferred != .none) return abandonLoad();
    readNext();
}

/// The load is no longer wanted: close the file, then do what was asked.
fn abandonLoad() void {
    loadCancel();
    if (g_fd >= 0) closeFd(g_fd);
    g_fd = -1;
    g_state = .stopped;
    _ = runDeferred();
}

fn readNext() void {
    g_file.ensureUnusedCapacity(alloc, LOAD_CHUNK) catch return loadFailed("out of memory", status.WASMOS_NOMEM);
    const req = driver.FsFdReq{ .fd = @bitCast(g_fd), .arg1 = 0, .arg2 = 0, .reserved = 0 };
    const rc = g_load_req.sendCb(g_ui.eventLoop(), fs_endpoint(), op.FS_IPC_READ_REQ, std.mem.asBytes(&req), g_file.unusedCapacitySlice()[0..LOAD_CHUNK], onRead, @ptrFromInt(g_load_gen));
    if (rc != 0) return loadFailed("read not sent", rc);
}

fn onRead(user: ?*anyopaque, req: *co.FsRequest, code: i32) callconv(.c) void {
    if (genOf(user) != g_load_gen) return;
    if (code != 0) return loadFailed("read", code);
    if (g_deferred != .none) return abandonLoad();
    const n: usize = @intCast(@min(@max(req.reply().arg0, 0), @as(i32, @intCast(LOAD_CHUNK))));
    if (n > 0) {
        g_file.items.len += n;
        return readNext();
    }
    closeFd(g_fd);
    g_fd = -1;
    begin();
}

// --- Playback ---------------------------------------------------------------------------------

const State = enum { stopped, loading, opening, playing, paused };
const Kind = enum { none, pcm, decoded, midi };

var g_state: State = .stopped;
/// What the user asked for while a file was loading or its stream or song
/// opening: done when that step's answer arrives, so the file, stream or
/// song it opens is closed rather than left behind.
const Deferred = union(enum) { none, stop, play: i32 };
var g_deferred: Deferred = .none;

fn busy() bool {
    return g_state == .loading or g_state == .opening;
}

/// Run what was deferred, after the step in flight has been closed down.
fn runDeferred() bool {
    const d = g_deferred;
    if (d == .none) return false;
    g_deferred = .none;
    teardown();
    switch (d) {
        .stop => {
            say("stopped", .{});
            refresh();
        },
        .play => |i| playIndex(i),
        .none => {},
    }
    return true;
}
var g_kind: Kind = .none;
/// Bumped whenever playback is torn down, so a late answer for a stream or
/// song that is gone is ignored.
var g_play_gen: usize = 0;
var g_volume: u32 = 65536;

/// PCM (a WAV file or a decoder's output): the stream, its source and where
/// it stands, in frames at the file's rate.
const RING_CAPACITY: u32 = 32768;
const DECODE_FRAMES: usize = 1024;
var g_stream: audio.Stream = .{};
var g_renderer: audio.Renderer = .{};
var g_renderer_on = false;
var g_codec: ?*codec.Codec = null;
var g_pcm: [DECODE_FRAMES * 2]i16 = undefined;
var g_wav: []const u8 = &.{};
var g_wav_at: usize = 0;
var g_rate: u32 = 0;
var g_channels: u32 = 0;
var g_format: u32 = audio.FMT_S16LE;
var g_frame_bytes: u32 = 4;
var g_length: u64 = 0;
/// The next frame the source hands out.
var g_next_frame: u64 = 0;
var g_source_done = false;
var g_format_text: [64:0]u8 = @splat(0);

/// MIDI: the song at the midi service, its file buffer until OPEN is
/// answered, and its last reported position.
var g_song: i32 = -1;
var g_song_bid: i32 = -1;
var g_midi_pos_ms: u32 = 0;
var g_midi_len_ms: u32 = 0;

/// Levels for the visualizer: the peak of each slice of the frames last
/// rendered, 0..32767.
var g_levels: [BARS]u16 = @splat(0);
var g_last_refresh_ms: u32 = 0;

fn trackName() []const u8 {
    if (g_current < 0 or g_current >= @as(i32, @intCast(g_tracks.items.len))) return "";
    return g_tracks.items[@intCast(g_current)].name;
}

fn le16(b: []const u8) u16 {
    return @as(u16, b[0]) | (@as(u16, b[1]) << 8);
}

/// A PCM WAV (wav.zig): its format and data, or false.
fn parseWav(bytes: []const u8) bool {
    const w = wav.parse(bytes) orelse return false;
    g_channels = w.channels;
    g_rate = w.rate;
    g_format = if (w.format == .u8) audio.FMT_U8 else audio.FMT_S16LE;
    g_wav = w.data;
    return true;
}

/// The file is in g_file: start it by what its first bytes say.
fn begin() void {
    const data = g_file.items;
    g_next_frame = 0;
    g_source_done = false;
    g_levels = @splat(0);
    if (data.len >= 4 and std.mem.eql(u8, data[0..4], "MThd")) return beginMidi();
    if (parseWav(data)) {
        g_kind = .pcm;
        g_wav_at = 0;
        g_frame_bytes = (if (g_format == audio.FMT_U8) @as(u32, 1) else 2) * g_channels;
        g_length = g_wav.len / g_frame_bytes;
        _ = std.fmt.bufPrintSentinel(&g_format_text, "WAV  {d} Hz  {s}", .{ g_rate, if (g_channels == 1) "mono" else "stereo" }, 0) catch {};
        return openStream();
    }
    switch (codec.open(data)) {
        .err => |rc| return playFailed("cannot decode it", rc),
        .ok => |c| g_codec = c,
    }
    const c = g_codec.?;
    g_kind = .decoded;
    g_format = audio.FMT_S16LE;
    g_rate = codec.rate(c);
    g_channels = codec.channels(c);
    g_frame_bytes = 2 * g_channels;
    g_length = codec.length(c);
    const kind_name = switch (codec.kind(c)) {
        codec.VORBIS => "Ogg Vorbis",
        codec.MP3 => "MP3",
        codec.FLAC => "FLAC",
        else => "?",
    };
    _ = std.fmt.bufPrintSentinel(&g_format_text, "{s}  {d} Hz  {s}", .{ kind_name, g_rate, if (g_channels == 1) "mono" else "stereo" }, 0) catch {};
    openStream();
}

fn openStream() void {
    if (g_audio_ep < 0) return playFailed("no audio service", status.WASMOS_NOENT);
    if (!g_stream.prepare(g_audio_ep, g_ui.eventEndpoint(), g_format, g_channels, g_rate, RING_CAPACITY))
        return playFailed("cannot set up the stream ring", status.WASMOS_ERR_AUDIO_BAD_RING);
    if (!g_renderer_on) {
        if (g_renderer.register(g_ui.eventLoop()) != 0) return playFailed("handler table full", status.WASMOS_FULL);
        g_renderer_on = true;
    }
    g_renderer.add(&g_stream, fill, null, RING_CAPACITY / g_stream.frame_bytes);
    g_state = .opening;
    refresh();
    if (!intent(g_audio_ep, op.AUDIO_IPC_OPEN_REQ, .{ g_stream.desc_bid, 0, @sizeOf(driver.AudioStreamOpen), 0 }, onStreamOpened, @ptrFromInt(g_play_gen)))
        playFailed("open not sent", status.WASMOS_AGAIN);
}

/// The audio service's verdict in an answer: 0 or a packed AUDIO code.
fn audioCode(msg: *const co.IpcMessage) i32 {
    if (msg.type == op.AUDIO_IPC_RESP) return 0;
    if (msg.type == op.AUDIO_IPC_ERROR and msg.arg0 < 0) return msg.arg0;
    return status.WASMOS_ERR_AUDIO_BAD_STATE;
}

fn onStreamOpened(user: ?*anyopaque, msg: *const co.IpcMessage) callconv(.c) void {
    if (genOf(user) != g_play_gen) return;
    const rc = audioCode(msg);
    if (rc != 0) return playFailed("the audio service refused the stream", rc);
    g_stream.id = msg.arg1;
    g_stream.period_bytes = @bitCast(msg.arg2);
    if (runDeferred()) return;
    if (g_volume != 65536) _ = intent(g_audio_ep, op.AUDIO_IPC_SET_STREAM_VOLUME_REQ, .{ g_stream.id, @bitCast(g_volume), 0, 0 }, onIgnored, null);
    // The service announces space only after taking data: render once first.
    g_stream.render();
    if (!intent(g_audio_ep, op.AUDIO_IPC_START_REQ, .{ g_stream.id, 0, 0, 0 }, onStarted, @ptrFromInt(g_play_gen)))
        playFailed("start not sent", status.WASMOS_AGAIN);
}

fn onStarted(user: ?*anyopaque, msg: *const co.IpcMessage) callconv(.c) void {
    if (genOf(user) != g_play_gen) return;
    const rc = audioCode(msg);
    if (rc != 0) return playFailed("the audio service refused to start", rc);
    if (runDeferred()) return;
    if (g_state == .opening) {
        g_state = .playing;
        say("playing {s} ({s})", .{ trackName(), std.mem.sliceTo(&g_format_text, 0) });
    } else {
        say("resumed", .{});
        g_state = .playing;
    }
    // A track with no frames at all never hears a space announcement: it
    // ends here.
    if (g_source_done and g_stream.queued() == 0) return trackEnded();
    refresh();
}

fn playFailed(what: []const u8, code: i32) void {
    say("cannot play {s}: {s} ({d})", .{ trackName(), what, code });
    teardown();
    if (runDeferred()) return;
    refresh();
}

/// The levels of `frames` frames of S16 (or U8) PCM at `bytes`.
fn tapLevels(bytes: []const u8, frames: usize) void {
    if (frames == 0) return;
    const per = @max(frames / BARS, 1);
    var bar: usize = 0;
    while (bar < BARS) : (bar += 1) {
        var peak: u16 = 0;
        var f = bar * per;
        const end = @min(f + per, frames);
        while (f < end) : (f += 1) {
            const at = f * g_frame_bytes;
            const v: i32 = if (g_format == audio.FMT_U8)
                (@as(i32, bytes[at]) - 128) * 256
            else
                @as(i16, @bitCast(le16(bytes[at .. at + 2])));
            const a: u16 = @intCast(@min(@abs(v), 32767));
            if (a > peak) peak = a;
        }
        // Fall slowly, rise at once.
        g_levels[bar] = @max(peak, g_levels[bar] -| 2500);
    }
}

/// The stream's fill function: at most `want` frames from the source. The
/// ring has room for all of them (Stream.render asks for no more), so a
/// decoder's work per announcement is bounded by `want`.
fn fill(user: ?*anyopaque, stream: *audio.Stream, want: u32) callconv(.c) void {
    _ = user;
    var left: usize = want;
    while (!g_source_done and left > 0) {
        var bytes: []const u8 = undefined;
        var n: usize = 0;
        if (g_kind == .pcm) {
            const avail = (g_wav.len - g_wav_at) / g_frame_bytes;
            n = @min(left, @min(avail, DECODE_FRAMES));
            bytes = g_wav[g_wav_at .. g_wav_at + n * g_frame_bytes];
            g_wav_at += n * g_frame_bytes;
        } else if (g_codec) |c| {
            n = codec.read(c, g_pcm[0 .. @min(left, DECODE_FRAMES) * g_channels]);
            const raw: [*]const u8 = @ptrCast(&g_pcm);
            bytes = raw[0 .. n * g_frame_bytes];
        }
        if (n == 0) {
            g_source_done = true;
            break;
        }
        _ = stream.write(bytes);
        tapLevels(bytes, n);
        g_next_frame += n;
        left -= n;
    }
    if (g_source_done and stream.queued() == 0 and g_state == .playing) return trackEnded();
    const now = ticksMs();
    if (now -% g_last_refresh_ms >= 66) refresh();
}

fn trackEnded() void {
    say("finished {s}", .{trackName()});
    teardown();
    next();
}

/// Close what plays and forget it; the stream's buffers go once its CLOSE is
/// answered (the service reads the ring until then).
fn teardown() void {
    g_midi_waiting = false;
    g_play_gen +%= 1;
    loadCancel();
    if (g_kind == .pcm or g_kind == .decoded) {
        g_renderer.remove(&g_stream);
        // The service reads the ring until CLOSE is answered: the buffers go
        // then, with a record of their own, so a next track's stream can open
        // meanwhile.
        const closing = if (g_stream.id >= 0) alloc.create(audio.Stream) catch null else null;
        if (closing) |c| {
            c.* = g_stream;
            if (!intent(g_audio_ep, op.AUDIO_IPC_CLOSE_REQ, .{ g_stream.id, 0, 0, 0 }, onStreamClosed, c)) {
                c.release();
                alloc.destroy(c);
            }
        } else {
            g_stream.release();
        }
        g_stream = .{};
    }
    if (g_kind == .midi and g_song >= 0) _ = intent(g_midi_ep, op.MIDI_IPC_CLOSE_REQ, .{ g_song, 0, 0, 0 }, onIgnored, null);
    if (g_song_bid > 0) driver.bufferRelease(g_song_bid);
    g_song_bid = -1;
    g_song = -1;
    codec.close(g_codec);
    g_codec = null;
    g_kind = .none;
    g_state = .stopped;
    g_levels = @splat(0);
}

/// A stream's CLOSE was answered: its buffers go.
fn onStreamClosed(user: ?*anyopaque, msg: *const co.IpcMessage) callconv(.c) void {
    _ = msg;
    const c: *audio.Stream = @ptrCast(@alignCast(user orelse return));
    c.release();
    alloc.destroy(c);
}

// --- MIDI ---------------------------------------------------------------------------------------

fn midiCode(msg: *const co.IpcMessage) i32 {
    if (msg.type == op.MIDI_IPC_RESP) return 0;
    if (msg.type == op.MIDI_IPC_ERROR and msg.arg0 < 0) return msg.arg0;
    return status.WASMOS_ERR_MIDI_BAD_STATE;
}

fn beginMidi() void {
    g_kind = .midi;
    g_midi_pos_ms = 0;
    g_midi_len_ms = 0;
    _ = std.fmt.bufPrintSentinel(&g_format_text, "MIDI  {d} bytes", .{g_file.items.len}, 0) catch {};
    if (g_midi_ep < 0) {
        g_midi_waiting = true;
        say("{s}: waiting for the midi service", .{trackName()});
        return;
    }
    // The song travels in a buffer this app owns, lent READ; the service
    // copies it before answering OPEN.
    g_song_bid = driver.bufferAcquire(g_file.items.len) orelse return playFailed("no buffer", status.WASMOS_NOMEM);
    if (!driver.bufferWrite(g_song_bid, g_file.items, 0)) return playFailed("cannot write the song", status.WASMOS_INVAL);
    _ = driver.bufferBorrow(g_midi_ep, g_song_bid, driver.BUFFER_GRANT_READ) orelse return playFailed("cannot lend the song", status.WASMOS_DENIED);
    g_state = .opening;
    refresh();
    if (!intent(g_midi_ep, op.MIDI_IPC_OPEN_REQ, .{ g_song_bid, 0, @intCast(g_file.items.len), 0 }, onSongOpened, @ptrFromInt(g_play_gen)))
        playFailed("open not sent", status.WASMOS_AGAIN);
}

fn onSongOpened(user: ?*anyopaque, msg: *const co.IpcMessage) callconv(.c) void {
    if (genOf(user) != g_play_gen) return;
    if (g_song_bid > 0) driver.bufferRelease(g_song_bid);
    g_song_bid = -1;
    const rc = midiCode(msg);
    if (rc != 0) return playFailed("the midi service refused the song", rc);
    g_song = msg.arg1;
    if (runDeferred()) return;
    if (g_volume != 65536) _ = intent(g_midi_ep, op.MIDI_IPC_VOLUME_REQ, .{ g_song, @bitCast(g_volume), 0, 0 }, onIgnored, null);
    if (!intent(g_midi_ep, op.MIDI_IPC_PLAY_REQ, .{ g_song, 0, 0, 0 }, onSongPlaying, @ptrFromInt(g_play_gen)))
        playFailed("play not sent", status.WASMOS_AGAIN);
}

fn onSongPlaying(user: ?*anyopaque, msg: *const co.IpcMessage) callconv(.c) void {
    if (genOf(user) != g_play_gen) return;
    const rc = midiCode(msg);
    if (rc != 0) return playFailed("the midi service refused to play", rc);
    if (runDeferred()) return;
    say("{s} {s} ({s})", .{ if (g_state == .opening) "playing" else "resumed", if (g_state == .opening) trackName() else "", std.mem.sliceTo(&g_format_text, 0) });
    g_state = .playing;
    askMidiPosition();
    refresh();
}

/// MIDI_IPC_END: the song played out.
fn onSongEnd(user: ?*anyopaque, msg: *const co.IpcMessage) callconv(.c) void {
    _ = user;
    if (g_kind != .midi or msg.source != g_midi_ep or msg.arg0 != g_song) return;
    trackEnded();
}

fn askMidiPosition() void {
    if (g_kind != .midi or g_song < 0) return;
    _ = intent(g_midi_ep, op.MIDI_IPC_POSITION_REQ, .{ g_song, 0, 0, 0 }, onMidiPosition, @ptrFromInt(g_play_gen));
}

fn onMidiPosition(user: ?*anyopaque, msg: *const co.IpcMessage) callconv(.c) void {
    if (genOf(user) != g_play_gen or midiCode(msg) != 0) return;
    g_midi_pos_ms = @bitCast(msg.arg1);
    g_midi_len_ms = @bitCast(msg.arg2);
    refresh();
}

// --- Transport -------------------------------------------------------------------------------

fn playIndex(index: i32) void {
    if (busy()) {
        g_deferred = .{ .play = index };
        return;
    }
    teardown();
    if (index < 0 or index >= @as(i32, @intCast(g_tracks.items.len))) {
        g_current = -1;
        say("playlist finished", .{});
        refresh();
        return;
    }
    g_current = index;
    _ = g_ui.listSelect(g_list_id, index);
    loadStart();
}

fn next() void {
    playIndex(g_current + 1);
}

fn previous() void {
    playIndex(if (g_current > 0) g_current - 1 else 0);
}

fn stop() void {
    if (g_state == .stopped) return;
    if (busy()) {
        g_deferred = .stop;
        return;
    }
    teardown();
    say("stopped", .{});
    refresh();
}

fn playPause() void {
    switch (g_state) {
        .playing => {
            if (g_kind == .midi) {
                _ = intent(g_midi_ep, op.MIDI_IPC_PAUSE_REQ, .{ g_song, 0, 0, 0 }, onIgnored, null);
            } else {
                _ = intent(g_audio_ep, op.AUDIO_IPC_STOP_REQ, .{ g_stream.id, 0, 0, 0 }, onIgnored, null);
            }
            g_state = .paused;
            say("paused", .{});
            refresh();
        },
        .paused => {
            if (g_kind == .midi) {
                if (!intent(g_midi_ep, op.MIDI_IPC_RESUME_REQ, .{ g_song, 0, 0, 0 }, onSongPlaying, @ptrFromInt(g_play_gen))) return;
            } else {
                if (!intent(g_audio_ep, op.AUDIO_IPC_START_REQ, .{ g_stream.id, 0, 0, 0 }, onStarted, @ptrFromInt(g_play_gen))) return;
            }
        },
        .stopped => playIndex(if (g_current >= 0) g_current else 0),
        .loading, .opening => {},
    }
}

/// Elapsed and total time of the track, in milliseconds.
fn elapsedMs() u32 {
    if (g_kind == .midi) return g_midi_pos_ms;
    if (g_rate == 0 or (g_kind != .pcm and g_kind != .decoded)) return 0;
    const queued: u64 = g_stream.queued() / @max(g_frame_bytes, 1);
    const played = g_next_frame -| queued;
    return @intCast(@min(played * 1000 / g_rate, std.math.maxInt(u32)));
}

fn lengthMs() u32 {
    if (g_kind == .midi) return g_midi_len_ms;
    if (g_rate == 0) return 0;
    return @intCast(@min(g_length * 1000 / g_rate, std.math.maxInt(u32)));
}

fn seekTo(ms: u32) void {
    switch (g_kind) {
        .midi => {
            if (g_song < 0) return;
            _ = intent(g_midi_ep, op.MIDI_IPC_SEEK_REQ, .{ g_song, @intCast(@min(ms, std.math.maxInt(i32))), 0, 0 }, onIgnored, null);
            g_midi_pos_ms = ms;
        },
        .pcm, .decoded => {
            const frame = @as(u64, ms) * g_rate / 1000;
            if (g_kind == .pcm) {
                g_wav_at = @min(frame * g_frame_bytes, g_wav.len - g_wav.len % g_frame_bytes);
                g_next_frame = g_wav_at / g_frame_bytes;
            } else if (g_codec) |c| {
                if (codec.seek(c, frame) != 0) return;
                g_next_frame = frame;
            }
            g_source_done = false;
            // A stream that had drained and heard its last announcement takes
            // frames again only when rendered.
            g_stream.render();
        },
        .none => return,
    }
    say("seek {d} ms", .{ms});
    refresh();
}

fn setVolume(percent: i32) void {
    const p: u32 = @intCast(std.math.clamp(percent, 0, 100));
    g_volume = p * 65536 / 100;
    if (g_kind == .midi and g_song >= 0) {
        _ = intent(g_midi_ep, op.MIDI_IPC_VOLUME_REQ, .{ g_song, @bitCast(g_volume), 0, 0 }, onIgnored, null);
    } else if ((g_kind == .pcm or g_kind == .decoded) and g_stream.id >= 0) {
        _ = intent(g_audio_ep, op.AUDIO_IPC_SET_STREAM_VOLUME_REQ, .{ g_stream.id, @bitCast(g_volume), 0, 0 }, onIgnored, null);
    }
    _ = g_ui.sliderSetValue(g_volume_id, @intCast(p));
    say("volume {d}%", .{p});
}

// --- Adding files through the file chooser ----------------------------------------------------

var g_chooser: fc.Request = .{};
var g_choosing = false;
var g_chosen: [1024]u8 = undefined;

fn addFromChooser() void {
    if (g_choosing) return;
    if (g_fc_ep < 0) return say("no file chooser", .{});
    // The chooser shows its dialog as a transient window of this one, which
    // the compositor allows only with this window's leave. Granted with each
    // request, ahead of it: the compositor hears the grant before the
    // chooser, having heard the request, asks to be made transient.
    if (!g_ui.allowTransient(g_fc_ep)) say("the dialog will not sit over this window", .{});
    if (!g_chooser.prepare(g_fc_ep, "Add to playlist", ".wav;.ogg;.mp3;.flac;.mid;.midi", "", 0, g_ui.windowId(), g_chosen.len)) {
        g_chooser.release();
        return say("cannot ask the file chooser", .{});
    }
    if (!intent(g_fc_ep, op.FILECHOOSER_IPC_OPEN_REQ, g_chooser.args(), onChosen, null)) {
        g_chooser.release();
        return say("cannot ask the file chooser", .{});
    }
    g_choosing = true;
}

fn onChosen(user: ?*anyopaque, msg: *const co.IpcMessage) callconv(.c) void {
    _ = user;
    g_choosing = false;
    const was_idle = g_state == .stopped;
    const first_new: i32 = @intCast(g_tracks.items.len);
    switch (g_chooser.result(msg.type, msg.arg0, msg.arg2, g_chosen[0..])) {
        .err => |code| say("nothing chosen ({d})", .{code}),
        .paths => |list| {
            var it = fc.Paths{ .list = list };
            while (it.next()) |p| addTrack(p);
        },
    }
    g_chooser.release();
    if (was_idle and @as(i32, @intCast(g_tracks.items.len)) > first_new) playIndex(first_new);
}

// --- Display ---------------------------------------------------------------------------------------

var g_face_time: ?*libui.Face = null;
var g_face_text: ?*libui.Face = null;
var g_time_text: [24:0]u8 = @splat(0);

fn fmtTime(buf: []u8, ms: u32) []const u8 {
    const s = ms / 1000;
    return std.fmt.bufPrint(buf, "{d:0>2}:{d:0>2}", .{ s / 60, s % 60 }) catch "";
}

/// Bring the slider, the time and the play button up to date and repaint.
fn refresh() void {
    g_last_refresh_ms = ticksMs();
    reportShown();
    const len = lengthMs();
    const at = elapsedMs();
    _ = g_ui.sliderSetRange(g_seek_id, @intCast(len), 5000);
    _ = g_ui.sliderSetValue(g_seek_id, @intCast(@min(at, len)));
    var a: [12]u8 = undefined;
    var b: [12]u8 = undefined;
    _ = std.fmt.bufPrintSentinel(&g_time_text, "{s} / {s}", .{ fmtTime(&a, at), fmtTime(&b, len) }, 0) catch {};
    g_ui.setText(g_time_id, &g_time_text);
    _ = g_ui.setButtonIcon(g_play_id, if (g_state == .playing) libui.Icon.PAUSE else libui.Icon.PLAY, ICON_PX, COLOR_HOVER);
    var count: [32:0]u8 = @splat(0);
    _ = std.fmt.bufPrintSentinel(&count, "{d} track{s}", .{ g_tracks.items.len, if (g_tracks.items.len == 1) "" else "s" }, 0) catch {};
    g_ui.setText(g_count_id, &count);
    g_ui.markDirty();
}

fn onPaint(ctx: *anyopaque, id: i32, bounds: libui.Rect, clip: libui.Rect, user: ?*anyopaque) callconv(.c) void {
    _ = id;
    _ = user;
    var ui = libui.Context.fromHandle(ctx);
    ui.fill(bounds.x, bounds.y, bounds.w, bounds.h, COLOR_FIELD, clip);
    const pad: i32 = 12;
    var buf: [96:0]u8 = @splat(0);
    const title: []const u8 = if (g_current >= 0) trackName() else "No track";
    _ = std.fmt.bufPrintSentinel(&buf, "{s}", .{title[0..@min(title.len, 90)]}, 0) catch {};
    ui.drawText(g_face_text, bounds.x + pad, bounds.y + pad, &buf, COLOR_TEXT, clip);
    const state_text: [:0]const u8 = switch (g_state) {
        .stopped => "Stopped",
        .loading => "Loading",
        .opening => "Opening",
        .playing => "Playing",
        .paused => "Paused",
    };
    var line: [96:0]u8 = @splat(0);
    _ = std.fmt.bufPrintSentinel(&line, "{s}   {s}", .{ state_text, if (g_kind != .none) std.mem.sliceTo(&g_format_text, 0) else "" }, 0) catch {};
    ui.drawText(g_face_text, bounds.x + pad, bounds.y + pad + 20, &line, COLOR_MUTED, clip);
    var t: [12]u8 = undefined;
    var time: [12:0]u8 = @splat(0);
    _ = std.fmt.bufPrintSentinel(&time, "{s}", .{fmtTime(&t, elapsedMs())}, 0) catch {};
    ui.drawText(g_face_time, bounds.x + pad, bounds.y + bounds.h - pad - 30, &time, COLOR_ACCENT, clip);
    // The visualizer: one bar per slice of the frames last rendered.
    const vis_w: i32 = 200;
    const vis_h: i32 = 48;
    const vx = bounds.x + bounds.w - pad - vis_w;
    const vy = bounds.y + bounds.h - pad - vis_h;
    const bw = @divTrunc(vis_w, @as(i32, BARS));
    for (g_levels, 0..) |lv, i| {
        const h = @max(@divTrunc(@as(i32, lv) * vis_h, 32767), 2);
        ui.fill(vx + @as(i32, @intCast(i)) * bw, vy + vis_h - h, bw - 2, h, if (g_state == .playing) COLOR_ACCENT else COLOR_BORDER, clip);
    }
}

fn onKey(ctx: *anyopaque, id: i32, key: u32, flags: u32, user: ?*anyopaque) callconv(.c) void {
    _ = ctx;
    _ = id;
    _ = flags;
    _ = user;
    const ch = libui.keyChar(key);
    switch (ch) {
        ' ' => playPause(),
        's', 'S' => stop(),
        'n', 'N' => next(),
        'p', 'P' => previous(),
        'o', 'O' => addFromChooser(),
        '+', '=' => setVolume(@as(i32, @intCast(g_volume * 100 / 65536)) + 10),
        '-' => setVolume(@as(i32, @intCast(g_volume * 100 / 65536)) - 10),
        else => switch (libui.keyScancode(key)) {
            0x4D => seekTo(elapsedMs() + 5000),
            0x4B => seekTo(elapsedMs() -| 5000),
            else => {},
        },
    }
}

fn onSeek(ctx: *anyopaque, id: i32, value: i32, final: i32, user: ?*anyopaque) callconv(.c) void {
    _ = ctx;
    _ = id;
    _ = user;
    if (final != 0) seekTo(@intCast(value));
}

fn onVolume(ctx: *anyopaque, id: i32, value: i32, final: i32, user: ?*anyopaque) callconv(.c) void {
    _ = ctx;
    _ = id;
    _ = user;
    if (final != 0) setVolume(value);
}

fn onButton(ctx: *anyopaque, id: i32, user: ?*anyopaque) callconv(.c) void {
    _ = ctx;
    _ = id;
    switch (@intFromPtr(user)) {
        1 => previous(),
        2 => playPause(),
        3 => stop(),
        4 => next(),
        5 => addFromChooser(),
        6 => {
            removeTrack(g_selected);
            g_selected = -1;
        },
        7 => toggleMute(),
        else => {},
    }
}

var g_selected: i32 = -1;
var g_mute_id: i32 = 0;
/// The volume before muting, restored by unmuting; 0 when not muted.
var g_unmuted: i32 = 0;

fn toggleMute() void {
    const now: i32 = @intCast(g_volume * 100 / 65536);
    if (g_unmuted > 0) {
        setVolume(g_unmuted);
        g_unmuted = 0;
    } else if (now > 0) {
        g_unmuted = now;
        setVolume(0);
    }
    _ = g_ui.setButtonIcon(g_mute_id, if (g_unmuted > 0) libui.Icon.VOLUME_MUTE else libui.Icon.VOLUME, ICON_PX, COLOR_HOVER);
}

fn onSelect(ctx: *anyopaque, id: i32, index: i32, user: ?*anyopaque) callconv(.c) void {
    _ = ctx;
    _ = id;
    _ = user;
    g_selected = index;
    // The display keeps the keyboard.
    _ = g_ui.focus(g_display_id);
}

fn onActivate(ctx: *anyopaque, id: i32, index: i32, user: ?*anyopaque) callconv(.c) void {
    _ = ctx;
    _ = id;
    _ = user;
    playIndex(index);
}

// --- Services and the loop ------------------------------------------------------------------------

fn onAudio(user: ?*anyopaque, watch: *anyopaque, endpoint: i32) callconv(.c) void {
    _ = user;
    _ = watch;
    g_audio_ep = endpoint;
    startArgs();
}

fn onMidi(user: ?*anyopaque, watch: *anyopaque, endpoint: i32) callconv(.c) void {
    _ = user;
    _ = watch;
    g_midi_ep = endpoint;
    if (g_midi_waiting) {
        g_midi_waiting = false;
        beginMidi();
    }
}

fn onChooser(user: ?*anyopaque, watch: *anyopaque, endpoint: i32) callconv(.c) void {
    _ = user;
    _ = watch;
    g_fc_ep = endpoint;
    say("chooser ready", .{});
}

/// A service the player uses ended: what it served stops. watchService
/// reports it again when it is back.
fn onHangup(ctx: *anyopaque, msg: *const co.IpcMessage) callconv(.c) void {
    _ = ctx;
    const gone = msg.arg0;
    if (gone == g_audio_ep and (g_kind == .pcm or g_kind == .decoded)) {
        // Nothing to close at a service that is gone: only buffers to free.
        g_renderer.remove(&g_stream);
        g_stream.release();
        g_stream = .{};
        teardown();
    }
    if (gone == g_midi_ep and g_kind == .midi) {
        g_song = -1;
        teardown();
    }
    if (gone == g_fc_ep and g_choosing) {
        g_choosing = false;
        g_chooser.release();
    }
    if (gone == g_audio_ep) g_audio_ep = -1;
    if (gone == g_midi_ep) g_midi_ep = -1;
    if (gone == g_fc_ep) g_fc_ep = -1;
    refresh();
}

/// The loop's idle tick: no message for a while. A MIDI song's position is
/// the midi service's to tell, so it is asked here.
fn onTick(user: ?*anyopaque) callconv(.c) void {
    _ = user;
    reportShown();
    if (g_kind == .midi and g_state == .playing) askMidiPosition();
    // Levels fall back while nothing renders.
    var any = false;
    for (&g_levels) |*lv| {
        if (lv.* > 0) any = true;
        lv.* -|= 4000;
    }
    if (any) g_ui.markDirty();
}

var g_args_started = false;
var g_shown = false;

/// Say once that the window is on screen: its first frame is what gives it
/// the keyboard, so keys typed after this reach it.
fn reportShown() void {
    if (g_shown or g_ui.presentedFrames() == 0) return;
    g_shown = true;
    say("shown", .{});
}

/// Play the command line's files once the audio service is known.
fn startArgs() void {
    if (g_args_started or !g_ready) return;
    g_args_started = true;
    if (g_tracks.items.len > 0 and g_state == .stopped) playIndex(0);
}

fn onReady(ctx: *anyopaque, rc: i32, user: ?*anyopaque) callconv(.c) void {
    _ = ctx;
    _ = user;
    if (rc != 0) return;
    g_ready = true;
    g_face_time = g_ui.fontFace(FONT_MONO, 28);
    g_face_text = g_ui.fontFace(FONT_ROBOTO, 14);
    if (!g_ui.watchService("audio", onAudio, null, null) or
        !g_ui.watchService("midi", onMidi, null, null) or
        !g_ui.watchService("filechooser", onChooser, null, null))
    {
        say("cannot watch the services", .{});
    }
    say("ready", .{});
    refresh();
}

fn button(parent: i32, icon: u32, tag: usize) !i32 {
    const id = try g_ui.createButton();
    g_ui.style(id, .{ .bg = COLOR_BAR, .fg = COLOR_TEXT, .preferred_h = BUTTON_W, .clickable = true, .radius = 8 });
    _ = g_ui.setButtonIcon(id, icon, ICON_PX, COLOR_HOVER);
    g_ui.setClickCallback(id, onButton, @ptrFromInt(tag));
    g_ui.appendChild(parent, id);
    return id;
}

fn build() !void {
    const root = g_ui.rootId();
    g_ui.style(root, .{ .bg = COLOR_WINDOW, .pad = 10, .gap = 8 });

    g_display_id = try g_ui.createCanvas();
    g_ui.style(g_display_id, .{ .bg = COLOR_FIELD, .preferred_h = DISPLAY_H, .radius = 10 });
    _ = g_ui.setCanvas(g_display_id, onPaint, onKey, null);
    g_ui.appendChild(root, g_display_id);

    const seek_row = try g_ui.createLayoutRow();
    g_ui.style(seek_row, .{ .bg = COLOR_WINDOW, .preferred_h = SEEK_H, .gap = 8 });
    g_ui.setBorderWidth(seek_row, 0);
    g_ui.appendChild(root, seek_row);
    g_time_id = try g_ui.createLabel();
    g_ui.style(g_time_id, .{ .bg = COLOR_WINDOW, .fg = COLOR_MUTED, .preferred_h = 96 });
    g_ui.setBorderWidth(g_time_id, 0);
    g_ui.appendChild(seek_row, g_time_id);
    // The last child of a row takes the rest of it.
    g_seek_id = try g_ui.createSlider();
    g_ui.style(g_seek_id, .{ .bg = COLOR_WINDOW });
    _ = g_ui.setSliderAction(g_seek_id, onSeek, null);
    g_ui.appendChild(seek_row, g_seek_id);

    const transport = try g_ui.createLayoutRow();
    g_ui.style(transport, .{ .bg = COLOR_BAR, .preferred_h = TRANSPORT_H, .gap = 4, .pad = 0, .radius = 10 });
    g_ui.appendChild(root, transport);
    _ = try button(transport, libui.Icon.SKIP_BACK, 1);
    g_play_id = try button(transport, libui.Icon.PLAY, 2);
    _ = try button(transport, libui.Icon.STOP, 3);
    _ = try button(transport, libui.Icon.SKIP_FORWARD, 4);
    g_mute_id = try button(transport, libui.Icon.VOLUME, 7);
    g_volume_id = try g_ui.createSlider();
    g_ui.style(g_volume_id, .{ .bg = COLOR_BAR });
    _ = g_ui.sliderSetRange(g_volume_id, 100, 10);
    _ = g_ui.sliderSetValue(g_volume_id, 100);
    _ = g_ui.setSliderAction(g_volume_id, onVolume, null);
    g_ui.appendChild(transport, g_volume_id);

    g_list_id = try g_ui.createListView();
    g_ui.style(g_list_id, .{ .bg = COLOR_WINDOW, .preferred_h = WINDOW_H - 20 - DISPLAY_H - SEEK_H - TRANSPORT_H - TOOLS_H - 4 * 8, .border = COLOR_BORDER, .border_px = 1, .pad = 4, .radius = 10 });
    _ = g_ui.listStyleModern(g_list_id, 26, true);
    g_ui.setListSelectAction(g_list_id, onSelect, null);
    g_ui.setListActivateAction(g_list_id, onActivate, null);
    g_ui.appendChild(root, g_list_id);

    const tools = try g_ui.createLayoutRow();
    g_ui.style(tools, .{ .bg = COLOR_WINDOW, .preferred_h = TOOLS_H, .gap = 4 });
    g_ui.setBorderWidth(tools, 0);
    g_ui.appendChild(root, tools);
    _ = try button(tools, libui.Icon.PLUS, 5);
    _ = try button(tools, libui.Icon.TRASH, 6);
    g_count_id = try g_ui.createLabel();
    g_ui.style(g_count_id, .{ .bg = COLOR_WINDOW, .fg = COLOR_MUTED });
    g_ui.setBorderWidth(g_count_id, 0);
    g_ui.appendChild(tools, g_count_id);

    _ = g_ui.focus(g_display_id);
    _ = g_ui.setDefaultFocus(g_display_id);
}

pub fn main() u8 {
    g_proc_ep = wasmos.startup.arg(0);
    g_ui = libui.Context.open(g_proc_ep, WINDOW_W, WINDOW_H, onReady, null) catch return 1;
    g_ui.setTitle("Player");
    g_ui.setHangupCallback(onHangup);
    build() catch {
        say("cannot build the window", .{});
        return 1;
    };
    const loop = g_ui.eventLoop();
    if (loop.register(op.MIDI_IPC_END, onSongEnd, null) != 0) return 1;
    loop.poll_timeout_ms = 250;
    loop.on_timeout = @ptrCast(&onTick);
    loop.timeout_user = null;

    const args = wasmos.cliArgs();
    var i: usize = 0;
    if (args.len > 0 and (std.mem.endsWith(u8, args[0], "player") or std.mem.endsWith(u8, args[0], ".wap"))) i = 1;
    while (i < args.len) : (i += 1) {
        if (args[i].len > 0) addTrack(args[i]);
    }

    const rc = g_ui.run();
    teardown();
    g_ui.deinit();
    return if (rc == 0) 0 else 1;
}
