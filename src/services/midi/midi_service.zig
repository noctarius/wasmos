//! midi_service.zig — the system MIDI service, class "midi"
//! (docs/architecture/39-audio.md, "Music").
//!
//! An app hands the service a Standard MIDI File (MIDI_IPC_OPEN_REQ, the file
//! in a buffer the app owns) and controls it by request; the service plays it
//! with the General MIDI SoundFont at /boot/system/sounds/gm.sf2 through an
//! audio-service stream of its own, one per song, S16LE stereo at 48 kHz.
//!
//! Synthesis and sequencing are midi_synth.c over TinySoundFont. A song's
//! frames are rendered when the audio service announces space in its ring
//! (AUDIO_IPC_SPACE), and the song's clock is the frames rendered, so it keeps
//! time with the card however slowly the service is scheduled.
//!
//! The SoundFont loads on the first OPEN, not at boot: it costs twice its
//! sample data in memory (TinySoundFont keeps samples as float), and a system
//! that plays no music should not pay it. OPENs that arrive while it loads are
//! answered when it has.
//!
//! Every request is answered without waiting. The file-system reads, the class
//! lookup and the audio-service requests are sent from this endpoint, which
//! also takes client requests, so their answers are matched by sender and
//! request id here -- the rule a loop intent also applies (#554) -- and a
//! client's request with the same id is never taken for an answer.
const std = @import("std");
const driver = @import("driver.zig");
const audio = @import("audio.zig");
const co = @import("coroutine.zig");
const op = @import("wasmos_opcodes.zig");
const status = @import("wasmos_status.zig");
const host = @import("wasmos_imports.zig");
const cmem = @import("cmem.zig");
const midi_malloc = cmem.midi_malloc;
const midi_free = cmem.midi_free;

const FONT_PATH = "/boot/system/sounds/gm.sf2";
/// Every song plays at the canonical rate, so the audio service never
/// resamples it.
const RATE: u32 = 48000;
/// A song's ring: 32 KiB, 8192 frames (170 ms) of S16 stereo.
const RING_CAPACITY: u32 = 32768;
/// Frames a song keeps queued ahead of the card: the whole ring, so a service
/// scheduled late under emulation still has frames in it.
const FILL_FRAMES: u32 = RING_CAPACITY / 4;
/// One file-system read: 1 MiB, inside a transfer buffer's 16 MiB limit.
const FS_CHUNK: u32 = 1 << 20;
/// A song file larger than one transfer buffer cannot be lent in one.
const MAX_SONG_BYTES: i32 = 16 << 20;
const VOLUME_UNITY: i32 = 65536;

// --- async service contract ---------------------------------------------------

const AsyncServiceConfig = extern struct {
    runtime: co.Runtime = .{},
    root: co.Coroutine = .{},
    event_loop: co.EventLoop = .{},
    reply_endpoint: i32 = 0,
    @"resume": ?co.TaskResume = null,
    prepare: ?*const fn (?*anyopaque, i32, i32, i32, i32) callconv(.c) void = null,
    user: ?*anyopaque = null,
};

export var wasmos_async_service: AsyncServiceConfig = .{
    .@"resume" = rootTask,
    .prepare = prepare,
};

fn loop() *co.EventLoop {
    return &wasmos_async_service.event_loop;
}

fn endpoint() i32 {
    return wasmos_async_service.reply_endpoint;
}

var g_proc_endpoint: i32 = -1;
var g_request_id: i32 = 0x7100;

fn nextRequestId() i32 {
    g_request_id +%= 1;
    return g_request_id;
}

fn logCode(what: []const u8, code: i32) void {
    var line = driver.Line{};
    _ = line.str("[midi] ").str(what).str(" code=0x").hex(@as(u32, @bitCast(code)), 8);
    line.end();
}

// --- the synthesizer (midi_synth.c) -----------------------------------------------

const CSong = opaque {};
extern fn midi_font_load(data: [*]const u8, bytes: i32) i32;
extern fn midi_song_open(data: [*]const u8, bytes: i32, rate: u32) ?*CSong;
extern fn midi_song_close(s: *CSong) void;
extern fn midi_song_set_loop(s: *CSong, loop: i32) void;
extern fn midi_song_rewind(s: *CSong) void;
extern fn midi_song_render(s: *CSong, out: [*]i16, frames: i32) i32;
extern fn midi_song_finished(s: *const CSong) i32;
extern fn midi_song_seek(s: *CSong, frame: u64) void;
extern fn midi_song_length(s: *const CSong) u64;
extern fn midi_song_frame(s: *const CSong) u64;

const allocator = std.heap.wasm_allocator;

// --- songs ---------------------------------------------------------------------------

const State = enum {
    stopped,
    /// PLAY is waiting for the audio service to be found or the stream opened.
    opening,
    /// START sent (from PLAY or RESUME); the client's answer waits for it.
    starting,
    playing,
    paused,
};

/// The one audio-service request a song has in flight.
const AudioRequest = enum { none, open, start };

const Song = struct {
    next: ?*Song = null,
    id: i32,
    owner: i32,
    synth: *CSong,
    state: State = .stopped,
    volume: i32 = VOLUME_UNITY,
    stream: audio.Stream = .{},
    has_stream: bool = false,
    request: AudioRequest = .none,
    request_id: i32 = 0,
    /// The client request (PLAY or RESUME) answered once the stream runs.
    answer_to: i32 = -1,
    answer_id: i32 = 0,
};

var g_songs: ?*Song = null;
var g_next_song_id: i32 = 1;

fn findSong(id: i32) ?*Song {
    var it = g_songs;
    while (it) |s| : (it = s.next) {
        if (s.id == id) return s;
    }
    return null;
}

fn unlinkSong(victim: *Song) void {
    var link: *?*Song = &g_songs;
    while (link.*) |s| {
        if (s == victim) {
            link.* = s.next;
            return;
        }
        link = &s.next;
    }
}

fn reply(dest: i32, request_id: i32, arg1: i32) void {
    _ = driver.send(dest, endpoint(), op.MIDI_IPC_RESP, request_id, 0, arg1, 0, 0);
}

fn refuse(dest: i32, request_id: i32, code: i32) void {
    if (dest < 0) return;
    _ = driver.send(dest, endpoint(), op.MIDI_IPC_ERROR, request_id, code, 0, 0, 0);
}

/// Answer the PLAY or RESUME waiting on the song's stream: 0 or a code.
fn answerPending(s: *Song, code: i32) void {
    if (s.answer_to < 0) return;
    if (code == 0) reply(s.answer_to, s.answer_id, 0) else refuse(s.answer_to, s.answer_id, code);
    s.answer_to = -1;
}

/// An audio OPEN whose song went away before it was answered: the stream it
/// opens is closed when the answer comes.
const OrphanOpen = struct {
    next: ?*OrphanOpen = null,
    request_id: i32,
};
var g_orphans: ?*OrphanOpen = null;

/// The answer to an orphaned OPEN: close the stream it opened. True when the
/// answer was one.
fn closeOrphan(msg: *const co.IpcMessage) bool {
    var link: *?*OrphanOpen = &g_orphans;
    while (link.*) |o| {
        if (o.request_id == msg.request_id) {
            link.* = o.next;
            allocator.destroy(o);
            if (msg.type == op.AUDIO_IPC_RESP) {
                _ = driver.send(g_audio_endpoint, endpoint(), op.AUDIO_IPC_CLOSE_REQ, nextRequestId(), msg.arg1, 0, 0, 0);
            }
            return true;
        }
        link = &o.next;
    }
    return false;
}

/// Close the song's stream and give its buffers back, which detaches the audio
/// service's window on the ring. Frames still queued are not played. A stream
/// whose OPEN is still unanswered is closed when the answer comes.
fn closeStream(s: *Song) void {
    if (!s.has_stream) return;
    if (s.stream.id >= 0 and g_audio_endpoint >= 0) {
        _ = driver.send(g_audio_endpoint, endpoint(), op.AUDIO_IPC_CLOSE_REQ, nextRequestId(), s.stream.id, 0, 0, 0);
    } else if (s.request == .open and g_audio_endpoint >= 0) {
        if (allocator.create(OrphanOpen)) |o| {
            o.* = .{ .request_id = s.request_id, .next = g_orphans };
            g_orphans = o;
        } else |_| {
            // TODO(#463): with no memory for the record, the stream the
            // audio service opens stays open until this service ends.
        }
    }
    s.stream.release();
    s.stream = .{};
    s.has_stream = false;
    s.request = .none;
}

/// PLAY or RESUME could not get a running stream.
fn playFailed(s: *Song, code: i32) void {
    closeStream(s);
    s.state = .stopped;
    answerPending(s, code);
}

fn closeSong(s: *Song) void {
    closeStream(s);
    answerPending(s, status.WASMOS_ERR_MIDI_NO_SONG);
    unlinkSong(s);
    midi_song_close(s.synth);
    allocator.destroy(s);
}

// --- rendering ---------------------------------------------------------------------

/// Render scratch: 512 frames of S16 stereo.
var g_pcm: [512 * 2]i16 = undefined;

/// The stream's fill function (audio.Renderer contract): up to `want` frames.
fn fillSong(user: ?*anyopaque, stream: *audio.Stream, want: u32) callconv(.c) void {
    const s: *Song = @ptrCast(@alignCast(user orelse return));
    var left = want;
    while (left > 0) {
        const n: u32 = @min(left, g_pcm.len / 2);
        const got: u32 = @intCast(midi_song_render(s.synth, &g_pcm, @intCast(n)));
        if (got == 0) return;
        const bytes: [*]const u8 = @ptrCast(&g_pcm);
        _ = stream.write(bytes[0 .. got * 4]);
        left -= got;
        if (got < n) return;
    }
}

/// A finished song whose every frame the audio service has taken ends: its
/// stream closes, it rewinds, and its owner hears MIDI_IPC_END.
fn checkEnd(s: *Song) void {
    if (s.state != .playing or midi_song_finished(s.synth) == 0 or s.stream.queued() != 0) return;
    closeStream(s);
    midi_song_rewind(s.synth);
    s.state = .stopped;
    _ = driver.send(s.owner, endpoint(), op.MIDI_IPC_END, 0, s.id, 0, 0, 0);
}

/// AUDIO_IPC_SPACE: render the announced song into the room its ring has.
fn onSpace(user: ?*anyopaque, msg: *const co.IpcMessage) callconv(.c) void {
    _ = user;
    if (g_audio_endpoint < 0 or msg.source != g_audio_endpoint) return;
    var it = g_songs;
    while (it) |s| : (it = s.next) {
        if (!s.has_stream or s.stream.id != msg.arg0) continue;
        if (s.state == .playing) s.stream.render();
        checkEnd(s);
        return;
    }
}

// --- the audio service -----------------------------------------------------------------

var g_audio_endpoint: i32 = -1;
const LOOKUP_ENTRIES: usize = 1;
var g_lookup_bid: i32 = -1;
var g_lookup_id: i32 = 0;

/// Look up the "audio" class: answered in onLookup, which opens the stream of
/// every song waiting for it.
fn findAudio() void {
    if (g_lookup_id != 0) return;
    if (g_lookup_bid < 0) {
        g_lookup_bid = driver.bufferAcquire(LOOKUP_ENTRIES * @sizeOf(driver.ClassEntry)) orelse return lookupFailed();
    }
    var name: [16]u8 = @splat(0);
    @memcpy(name[0..driver.AUDIO_CLASS.len], driver.AUDIO_CLASS);
    if (!driver.bufferWrite(g_lookup_bid, name[0..], 0)) return lookupFailed();
    const id = nextRequestId();
    if (driver.send(g_proc_endpoint, endpoint(), op.SVC_IPC_LOOKUP_CLASS_REQ, id, g_lookup_bid, @intCast(LOOKUP_ENTRIES), 0, 0) != 0) {
        return lookupFailed();
    }
    g_lookup_id = id;
}

fn lookupFailed() void {
    var it = g_songs;
    while (it) |s| : (it = s.next) {
        if (s.state == .opening and !s.has_stream) playFailed(s, status.WASMOS_ERR_MIDI_NO_AUDIO);
    }
}

fn onLookup(msg: *const co.IpcMessage) void {
    if (msg.source != g_proc_endpoint or g_lookup_id == 0 or msg.request_id != g_lookup_id) return;
    g_lookup_id = 0;
    if (msg.type != op.SVC_IPC_LOOKUP_CLASS_RESP) return lookupFailed();
    var entries: [LOOKUP_ENTRIES]driver.ClassEntry = undefined;
    if (msg.arg0 < 1 or !driver.bufferRead(g_lookup_bid, &entries, 0)) return lookupFailed();
    g_audio_endpoint = @bitCast(entries[0].endpoint);
    var it = g_songs;
    while (it) |s| : (it = s.next) {
        if (s.state == .opening and !s.has_stream) openStream(s);
    }
}

fn audioRequest(s: *Song, kind: AudioRequest, msg_type: i32, a0: i32, a1: i32, a2: i32) bool {
    const id = nextRequestId();
    if (driver.send(g_audio_endpoint, endpoint(), msg_type, id, a0, a1, a2, 0) != 0) return false;
    s.request = kind;
    s.request_id = id;
    return true;
}

/// Lend the song a ring and open its stream on the audio service.
fn openStream(s: *Song) void {
    if (!s.stream.prepare(g_audio_endpoint, endpoint(), audio.FMT_S16LE, 2, RATE, RING_CAPACITY)) {
        return playFailed(s, status.WASMOS_ERR_MIDI_NO_AUDIO);
    }
    s.has_stream = true;
    s.stream.fill = fillSong;
    s.stream.fill_user = s;
    s.stream.fill_target = FILL_FRAMES;
    if (!audioRequest(s, .open, op.AUDIO_IPC_OPEN_REQ, s.stream.desc_bid, 0, @sizeOf(driver.AudioStreamOpen))) {
        playFailed(s, status.WASMOS_ERR_MIDI_NO_AUDIO);
    }
}

/// Prime the ring and start the stream; the client is answered when it runs.
fn startStream(s: *Song) void {
    s.state = .starting;
    s.stream.render();
    if (!audioRequest(s, .start, op.AUDIO_IPC_START_REQ, s.stream.id, 0, 0)) {
        playFailed(s, status.WASMOS_ERR_MIDI_NO_AUDIO);
    }
}

fn sendVolume(s: *Song) void {
    if (!s.has_stream or s.stream.id < 0) return;
    _ = driver.send(g_audio_endpoint, endpoint(), op.AUDIO_IPC_SET_STREAM_VOLUME_REQ, nextRequestId(), s.stream.id, s.volume, 0, 0);
}

/// An answer from the audio service, routed to the song whose request it
/// answers. Answers to requests nobody waits on (CLOSE, STOP, volume) match no
/// song and are dropped.
fn onAudioAnswer(msg: *const co.IpcMessage) void {
    if (g_audio_endpoint < 0 or msg.source != g_audio_endpoint) return;
    if (closeOrphan(msg)) return;
    var it = g_songs;
    while (it) |s| : (it = s.next) {
        if (s.request == .none or s.request_id != msg.request_id) continue;
        const kind = s.request;
        s.request = .none;
        if (msg.type != op.AUDIO_IPC_RESP) {
            logCode("audio service refused the stream", msg.arg0);
            return playFailed(s, status.WASMOS_ERR_MIDI_NO_AUDIO);
        }
        switch (kind) {
            .open => {
                s.stream.id = msg.arg1;
                s.stream.period_bytes = @bitCast(msg.arg2);
                if (s.volume != VOLUME_UNITY) sendVolume(s);
                startStream(s);
            },
            .start => {
                s.state = .playing;
                answerPending(s, 0);
                s.stream.render();
                // A song with nothing left to render (an empty one, or one
                // that ran out while paused) gives the audio service no data
                // to take, so no space announcement would ever end it.
                checkEnd(s);
            },
            .none => {},
        }
        return;
    }
}

// --- the SoundFont ------------------------------------------------------------------------

/// A load that fails returns to `unloaded`: the OPENs waiting for it are
/// refused, and the next OPEN tries again (the font may have been installed
/// or the file system restarted meanwhile).
const FontState = enum { unloaded, loading, ready };
var g_font: FontState = .unloaded;

/// The font file read: STAT for its size, OPEN, READs of FS_CHUNK into one
/// buffer lent to fs-manager once for the whole loop
/// (docs/architecture/18-filesystem-stack.md, "Transfer-Buffer Borrow
/// Semantics"), CLOSE.
const FsStep = enum { none, stat, open, read, close };
var g_fs_step: FsStep = .none;
var g_fs_id: i32 = 0;
var g_fs_endpoint: i32 = -1;
var g_fs_bid: i32 = -1;
var g_fs_borrow: i32 = -1;
var g_fs_fd: i32 = -1;
var g_font_data: ?[*]u8 = null;
var g_font_size: u32 = 0;
var g_font_read: u32 = 0;

/// An OPEN waiting for the font: the client's file, already copied.
const PendingOpen = struct {
    next: ?*PendingOpen = null,
    source: i32,
    request_id: i32,
    data: [*]u8,
    size: i32,
};
var g_pending: ?*PendingOpen = null;

// TODO(#1062): the font's requests reach fs-manager as plain IPC, not on an fs
// channel. driver.send yields and sends again while fs-manager's queue is
// full, up to IPC_SEND_RETRY_LIMIT (4096) tries, and then the load fails
// ("stat", "read"); fs-manager also refuses a request past its cap on this
// context's plain-IPC requests in flight (WASMOS_ERR_FS_CLIENT_INFLIGHT). Under
// load the font fails to load where a channel request would wait.
fn fsRequest(step: FsStep, msg_type: i32, a0: i32, a1: i32, a2: i32, a3: i32) bool {
    const id = nextRequestId();
    if (driver.send(g_fs_endpoint, endpoint(), msg_type, id, a0, a1, a2, a3) != 0) return false;
    g_fs_step = step;
    g_fs_id = id;
    return true;
}

fn startFontLoad() void {
    g_font = .loading;
    g_fs_endpoint = host.fs_endpoint();
    if (g_fs_endpoint < 0) return fontFailed("no file system");
    g_fs_bid = driver.bufferAcquire(FS_CHUNK) orelse return fontFailed("buffer acquire");
    g_fs_borrow = driver.bufferBorrow(g_fs_endpoint, g_fs_bid, driver.BUFFER_GRANT_READ | driver.BUFFER_GRANT_WRITE) orelse
        return fontFailed("buffer lend");
    if (!fsPathRequest(.stat, op.FS_IPC_STAT_REQ)) return fontFailed("stat");
}

/// A path request on the font. fs-manager rewrites the path in the buffer to
/// the routed backend's own (docs/architecture/18-filesystem-stack.md), so it
/// is written afresh for every request.
fn fsPathRequest(step: FsStep, msg_type: i32) bool {
    const path = FONT_PATH ++ "\x00";
    return driver.bufferWrite(g_fs_bid, path, 0) and
        fsRequest(step, msg_type, FONT_PATH.len, 0, g_fs_bid, g_fs_borrow);
}

fn releaseFsBuffer() void {
    if (g_fs_bid > 0) driver.bufferRelease(g_fs_bid);
    g_fs_bid = -1;
    g_fs_borrow = -1;
}

fn freeFontData() void {
    if (g_font_data) |d| midi_free(d);
    g_font_data = null;
}

fn fontFailed(what: []const u8) void {
    var line = driver.Line{};
    _ = line.str("[midi] no SoundFont: ").str(what);
    line.end();
    if (g_fs_fd >= 0) _ = driver.send(g_fs_endpoint, endpoint(), op.FS_IPC_CLOSE_REQ, nextRequestId(), g_fs_fd, 0, 0, 0);
    g_fs_fd = -1;
    g_fs_step = .none;
    releaseFsBuffer();
    freeFontData();
    g_font = .unloaded;
    settlePending();
}

fn readNext() void {
    const want = @min(FS_CHUNK, g_font_size - g_font_read);
    if (!fsRequest(.read, op.FS_IPC_READ_REQ, g_fs_fd, @intCast(want), g_fs_bid, g_fs_borrow)) fontFailed("read");
}

fn onFs(msg: *const co.IpcMessage) void {
    if (g_fs_step == .none or msg.source != g_fs_endpoint or msg.request_id != g_fs_id) return;
    const step = g_fs_step;
    g_fs_step = .none;
    if (step == .close) return;
    if (msg.type != op.FS_IPC_RESP) {
        logCode(switch (step) {
            .stat => "font stat refused",
            .open => "font open refused",
            else => "font read refused",
        }, msg.arg0);
        return fontFailed(FONT_PATH);
    }
    switch (step) {
        .stat => {
            if (msg.arg0 <= 12) return fontFailed("empty file");
            g_font_size = @intCast(msg.arg0);
            g_font_data = @ptrCast(midi_malloc(g_font_size) orelse return fontFailed("out of memory"));
            g_font_read = 0;
            if (!fsPathRequest(.open, op.FS_IPC_OPEN_REQ)) fontFailed("open");
        },
        .open => {
            g_fs_fd = msg.arg0;
            readNext();
        },
        .read => {
            if (msg.arg0 <= 0) return fontFailed("short file");
            const n: u32 = @min(@as(u32, @intCast(msg.arg0)), g_font_size - g_font_read);
            if (!driver.bufferReadBytes(g_fs_bid, g_font_data.?[g_font_read .. g_font_read + n], 0)) return fontFailed("buffer read");
            g_font_read += n;
            if (g_font_read < g_font_size) return readNext();
            _ = fsRequest(.close, op.FS_IPC_CLOSE_REQ, g_fs_fd, 0, 0, 0);
            g_fs_fd = -1;
            releaseFsBuffer();
            loadFont();
        },
        else => {},
    }
}

/// Parse the font read into memory: the samples are copied as float, so the
/// file's bytes are freed after.
fn loadFont() void {
    const rc = midi_font_load(g_font_data.?, @intCast(g_font_size));
    freeFontData();
    if (rc != 0) {
        g_font = .unloaded;
        driver.log("[midi] no SoundFont: " ++ FONT_PATH ++ " is not a SoundFont");
    } else {
        g_font = .ready;
        driver.log("[midi] SoundFont loaded");
    }
    settlePending();
}

/// Answer every OPEN that waited for the font.
fn settlePending() void {
    while (g_pending) |p| {
        g_pending = p.next;
        if (g_font == .ready) {
            openSong(p.source, p.request_id, p.data, p.size);
        } else {
            midi_free(p.data);
            refuse(p.source, p.request_id, status.WASMOS_ERR_MIDI_NO_SOUNDFONT);
        }
        allocator.destroy(p);
    }
}

// --- client requests ----------------------------------------------------------------------

/// Parse the song and answer the OPEN; the copy of the file is freed either way.
fn openSong(source: i32, request_id: i32, data: [*]u8, size: i32) void {
    const synth = midi_song_open(data, size, RATE);
    midi_free(data);
    const c = synth orelse return refuse(source, request_id, status.WASMOS_ERR_MIDI_BAD_SONG);
    const s = allocator.create(Song) catch {
        midi_song_close(c);
        return refuse(source, request_id, status.WASMOS_ERR_MIDI_NO_MEMORY);
    };
    s.* = .{ .id = g_next_song_id, .owner = source, .synth = c };
    g_next_song_id +%= 1;
    if (g_next_song_id <= 0) g_next_song_id = 1;
    s.next = g_songs;
    g_songs = s;
    reply(source, request_id, s.id);
}

/// OPEN: the file is copied out of the client's buffer at once, so the buffer
/// is the client's again whatever happens next.
fn handleOpen(msg: *const co.IpcMessage) void {
    const size = msg.arg2;
    if (size <= 0 or size > MAX_SONG_BYTES or msg.arg1 < 0 or
        !driver.bufferLentBy(msg.arg0, msg.source, driver.BUFFER_GRANT_READ))
    {
        return refuse(msg.source, msg.request_id, status.WASMOS_ERR_MIDI_BAD_BUFFER);
    }
    const raw = midi_malloc(@intCast(size)) orelse return refuse(msg.source, msg.request_id, status.WASMOS_ERR_MIDI_NO_MEMORY);
    const data: [*]u8 = @ptrCast(raw);
    if (!driver.bufferReadBytes(msg.arg0, data[0..@intCast(size)], msg.arg1)) {
        midi_free(raw);
        return refuse(msg.source, msg.request_id, status.WASMOS_ERR_MIDI_BAD_BUFFER);
    }
    if (g_font == .ready) return openSong(msg.source, msg.request_id, data, size);
    const p = allocator.create(PendingOpen) catch {
        midi_free(raw);
        return refuse(msg.source, msg.request_id, status.WASMOS_ERR_MIDI_NO_MEMORY);
    };
    p.* = .{ .source = msg.source, .request_id = msg.request_id, .data = data, .size = size, .next = g_pending };
    g_pending = p;
    if (g_font == .unloaded) startFontLoad();
}

/// The song a request names, if the sender owns it; refuses otherwise.
fn ownSong(msg: *const co.IpcMessage) ?*Song {
    const s = findSong(msg.arg0) orelse {
        refuse(msg.source, msg.request_id, status.WASMOS_ERR_MIDI_NO_SONG);
        return null;
    };
    if (s.owner != msg.source) {
        refuse(msg.source, msg.request_id, status.WASMOS_ERR_MIDI_NOT_OWNER);
        return null;
    }
    return s;
}

/// A song between states (its stream opening or starting) takes no other
/// lifecycle request until the one in flight is answered.
fn settled(s: *Song, msg: *const co.IpcMessage) bool {
    if (s.state == .opening or s.state == .starting) {
        refuse(msg.source, msg.request_id, status.WASMOS_ERR_MIDI_BAD_STATE);
        return false;
    }
    return true;
}

fn handlePlay(msg: *const co.IpcMessage) void {
    const s = ownSong(msg) orelse return;
    if (!settled(s, msg)) return;
    switch (s.state) {
        .playing => return reply(msg.source, msg.request_id, 0),
        .paused => return handleResume(msg),
        else => {},
    }
    s.answer_to = msg.source;
    s.answer_id = msg.request_id;
    s.state = .opening;
    if (g_audio_endpoint < 0) return findAudio();
    openStream(s);
}

fn handleResume(msg: *const co.IpcMessage) void {
    const s = ownSong(msg) orelse return;
    if (s.state != .paused) return refuse(msg.source, msg.request_id, status.WASMOS_ERR_MIDI_BAD_STATE);
    s.answer_to = msg.source;
    s.answer_id = msg.request_id;
    startStream(s);
}

/// PAUSE stops the stream where it stands: what its ring holds plays on
/// RESUME, and the synthesizer renders nothing meanwhile.
fn handlePause(msg: *const co.IpcMessage) void {
    const s = ownSong(msg) orelse return;
    if (s.state != .playing) return refuse(msg.source, msg.request_id, status.WASMOS_ERR_MIDI_BAD_STATE);
    _ = driver.send(g_audio_endpoint, endpoint(), op.AUDIO_IPC_STOP_REQ, nextRequestId(), s.stream.id, 0, 0, 0);
    s.state = .paused;
    reply(msg.source, msg.request_id, 0);
}

fn handleStop(msg: *const co.IpcMessage) void {
    const s = ownSong(msg) orelse return;
    if (!settled(s, msg)) return;
    closeStream(s);
    midi_song_rewind(s.synth);
    s.state = .stopped;
    reply(msg.source, msg.request_id, 0);
}

fn handleLoop(msg: *const co.IpcMessage) void {
    const s = ownSong(msg) orelse return;
    midi_song_set_loop(s.synth, if (msg.arg1 != 0) 1 else 0);
    reply(msg.source, msg.request_id, 0);
}

fn handleVolume(msg: *const co.IpcMessage) void {
    const s = ownSong(msg) orelse return;
    if (msg.arg1 < 0 or msg.arg1 > VOLUME_UNITY) return refuse(msg.source, msg.request_id, status.WASMOS_ERR_MIDI_BAD_VOLUME);
    s.volume = msg.arg1;
    sendVolume(s);
    reply(msg.source, msg.request_id, 0);
}

/// SEEK moves the synthesizer only: what the song's ring already holds plays
/// first, at most its fill target. A paused or stopped song plays from the
/// new position when it resumes or plays.
fn handleSeek(msg: *const co.IpcMessage) void {
    const s = ownSong(msg) orelse return;
    if (!settled(s, msg)) return;
    if (msg.arg1 < 0) return refuse(msg.source, msg.request_id, status.WASMOS_ERR_MIDI_BAD_POSITION);
    const frame = @as(u64, @intCast(msg.arg1)) * RATE / 1000;
    midi_song_seek(s.synth, frame);
    reply(msg.source, msg.request_id, 0);
    // A playing song that had rendered its end may hear no further space
    // announcement (its ring may be empty): it renders from its new position
    // at once, and one sought past its end ends.
    if (s.state == .playing) {
        s.stream.render();
        checkEnd(s);
    }
}

fn msOf(frames: u64) i32 {
    return @intCast(@min(frames * 1000 / RATE, @as(u64, std.math.maxInt(i32))));
}

/// POSITION: the song's frame less what its ring holds, which the card has
/// yet to play; the audio service's own latency is not counted.
fn handlePosition(msg: *const co.IpcMessage) void {
    const s = ownSong(msg) orelse return;
    var frame = midi_song_frame(s.synth);
    if (s.has_stream and s.stream.frame_bytes > 0) frame -|= s.stream.queued() / s.stream.frame_bytes;
    _ = driver.send(msg.source, endpoint(), op.MIDI_IPC_RESP, msg.request_id, 0, msOf(frame), msOf(midi_song_length(s.synth)), 0);
}

fn handleClose(msg: *const co.IpcMessage) void {
    const s = ownSong(msg) orelse return;
    closeSong(s);
    reply(msg.source, msg.request_id, 0);
}

/// A peer ended: `arg0` names its endpoint. Its songs close; if it was the
/// audio service, every stream is gone and its songs stop.
fn handleHangup(msg: *const co.IpcMessage) void {
    if (g_font == .loading and g_fs_endpoint >= 0 and msg.arg0 == g_fs_endpoint) {
        // The file system ended mid-load: its answer will never come.
        g_fs_fd = -1;
        fontFailed("the file system ended");
    }
    var it = g_songs;
    while (it) |s| {
        it = s.next;
        if (s.owner == msg.arg0) closeSong(s);
    }
    var pit = &g_pending;
    while (pit.*) |p| {
        if (p.source == msg.arg0) {
            pit.* = p.next;
            midi_free(p.data);
            allocator.destroy(p);
        } else {
            pit = &p.next;
        }
    }
    if (g_audio_endpoint >= 0 and msg.arg0 == g_audio_endpoint) {
        driver.log("[midi] audio service ended");
        g_audio_endpoint = -1;
        it = g_songs;
        while (it) |s| : (it = s.next) {
            if (!s.has_stream) continue;
            // The service is gone: nothing to send it, only buffers to free.
            s.stream.release();
            s.stream = .{};
            s.has_stream = false;
            s.request = .none;
            if (s.state != .stopped) {
                s.state = .stopped;
                answerPending(s, status.WASMOS_ERR_MIDI_NO_AUDIO);
            }
        }
    }
}

/// Messages nobody asked for, or of a type this service does not serve, get no
/// answer.
fn onMessage(user: ?*anyopaque, msg: *const co.IpcMessage) callconv(.c) void {
    _ = user;
    switch (msg.type) {
        op.MIDI_IPC_OPEN_REQ => handleOpen(msg),
        op.MIDI_IPC_PLAY_REQ => handlePlay(msg),
        op.MIDI_IPC_STOP_REQ => handleStop(msg),
        op.MIDI_IPC_PAUSE_REQ => handlePause(msg),
        op.MIDI_IPC_RESUME_REQ => handleResume(msg),
        op.MIDI_IPC_LOOP_REQ => handleLoop(msg),
        op.MIDI_IPC_VOLUME_REQ => handleVolume(msg),
        op.MIDI_IPC_CLOSE_REQ => handleClose(msg),
        op.MIDI_IPC_SEEK_REQ => handleSeek(msg),
        op.MIDI_IPC_POSITION_REQ => handlePosition(msg),
        op.FS_IPC_RESP, op.FS_IPC_ERROR => onFs(msg),
        op.AUDIO_IPC_RESP, op.AUDIO_IPC_ERROR => onAudioAnswer(msg),
        op.SVC_IPC_LOOKUP_CLASS_RESP, op.SVC_IPC_ERROR => onLookup(msg),
        op.WASMOS_IPC_HANGUP => handleHangup(msg),
        else => {},
    }
}

// --- root task and entry -----------------------------------------------------------

var g_wake_future: co.Future = .{};
var g_wake_promise: co.Promise = .{};

/// Every step runs in `onMessage` and `onSpace`; the root task only parks.
fn rootTask(user: ?*anyopaque, out_value: *usize) callconv(.c) i32 {
    _ = user;
    _ = out_value;
    g_wake_future.init(&g_wake_promise);
    _ = g_wake_future.awaitValue();
    return co.TaskResult.yielded;
}

fn prepare(user: ?*anyopaque, arg0: i32, arg1: i32, arg2: i32, arg3: i32) callconv(.c) void {
    _ = user;
    _ = arg0;
    _ = arg1;
    _ = arg2;
    _ = arg3;
    loop().default_on_message = @ptrCast(&onMessage);
    if (loop().register(op.AUDIO_IPC_SPACE, onSpace, null) != 0) {
        driver.log("[midi] no handler slot for AUDIO_IPC_SPACE");
        return;
    }
    g_proc_endpoint = driver.procEndpoint();
    if (g_proc_endpoint < 0 or endpoint() < 0) {
        driver.log("[midi] no process-manager endpoint");
        return;
    }
    // TODO(#139): registration is a synchronous call to the process manager,
    // made before the loop runs (as every Zig service's is); no asynchronous
    // registration exists for Zig yet.
    if (driver.registerService(g_proc_endpoint, endpoint(), "midi", driver.MIDI_CLASS, 0, nextRequestId()) == null) {
        driver.log("[midi] service registration failed");
        return;
    }
    driver.notifyReady(g_proc_endpoint);
    driver.log("[midi] ready");
}
