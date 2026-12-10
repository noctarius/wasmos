//! pcm_server.zig — the driver half of the `pcm` protocol
//! (docs/architecture/39-audio.md), shared by every sound driver.
//!
//! It owns everything a driver must get right regardless of its card: the
//! OPEN descriptor and the ring it names (authenticated against the requester,
//! extent proven), stream ownership, the open/start/stop/close sequence with
//! deferred answers, and closing the stream for an owner that ended. A card is
//! a `Backend`: it configures, starts, stops and releases its hardware, and
//! reports a step it could not finish at once with `complete`.
//!
//! One stream, one client (the audio service), the canonical format only.
//!
//! Data: the backend copies each period out of the client's ring with
//! `fillPeriod` into its own DMA memory, and calls `periodPlayed` when the
//! card has played one; that sends PCM_IPC_PERIOD, the clock the client mixes
//! by. Periods complete in the order they were filled, so the ring frames in
//! each queued period are kept in fill order and the one played is counted:
//! PCM_IPC_PERIOD carries the ring frames the card has played, which excludes
//! the silence a short period was padded with.
const driver = @import("driver.zig");
const ringbuf = @import("ringbuf.zig");
const co = @import("coroutine.zig");
const op = @import("wasmos_opcodes.zig");
const status = @import("wasmos_status.zig");

/// Default period: 10 ms of the canonical stream.
pub const DEFAULT_PERIOD_BYTES: u32 = 480 * driver.PCM_FRAME_BYTES;
pub const MIN_PERIOD_BYTES: u32 = 64 * driver.PCM_FRAME_BYTES;
pub const MAX_PERIOD_BYTES: u32 = 4096 * driver.PCM_FRAME_BYTES;
pub const DEFAULT_PERIODS: u32 = 4;
pub const MAX_PERIODS: u32 = 8;

/// The outcome of a backend step: finished, finished with a packed
/// WASMOS_ERR_AUDIO_* code, or still running (the backend calls `complete`).
pub const Result = union(enum) {
    done,
    failed: i32,
    pending,
};

pub const Backend = struct {
    /// Log prefix, e.g. "[ac97]".
    tag: []const u8,
    /// The card is up and takes requests.
    ready: *const fn () bool,
    /// Configure the card for `period_bytes` x `periods` of the canonical
    /// format. `periods` may be adjusted with `setPeriods` before returning.
    open: *const fn (period_bytes: u32, periods: u32) Result,
    /// Queue the first periods (filled with `fillPeriod`) and start playing.
    start: *const fn () Result,
    stop: *const fn () Result,
    /// Undo `open`; the stream's ring is unmapped after it.
    release: *const fn () Result,
};

const State = enum { closed, opening, prepared, starting, running, stopping, releasing };

const Stream = struct {
    state: State = .closed,
    owner: i32 = -1,
    ring: ringbuf.Ring = .{},
    ring_borrow: i32 = -1,
    period_bytes: u32 = DEFAULT_PERIOD_BYTES,
    periods: u32 = DEFAULT_PERIODS,
    played: u32 = 0,
    underruns: u32 = 0,
    /// Ring frames the card has played, free-running.
    frames_played: u32 = 0,
    /// Ring frames of each filled, not yet played period, oldest first. A
    /// backend refills a period before reporting the one played, so the card's
    /// queue plus one bounds it.
    queued: [MAX_PERIODS + 1]u32 = [_]u32{0} ** (MAX_PERIODS + 1),
    queued_head: u32 = 0,
    queued_len: u32 = 0,
};

/// The client request the running step answers once it ends.
const Pending = struct {
    reply_to: i32 = -1,
    request_id: i32 = 0,
    /// Closing for an owner that ended: nobody waits for the answer.
    silent: bool = false,
};

var g_backend: *const Backend = undefined;
var g_endpoint: *const fn () i32 = undefined;
var g_stream: Stream = .{};
var g_pending: Pending = .{};
/// The step after a STOP: RELEASE when closing, nothing when only stopping.
var g_closing: bool = false;
/// The owner ended while a step was running; the stream is closed for it once
/// the steps settle.
var g_owner_gone: bool = false;

pub fn init(backend: *const Backend, endpoint: *const fn () i32) void {
    g_backend = backend;
    g_endpoint = endpoint;
}

// --- for backends --------------------------------------------------------------

pub fn periodBytes() u32 {
    return g_stream.period_bytes;
}

pub fn periods() u32 {
    return g_stream.periods;
}

/// From `open`: the card keeps a different number of periods queued than the
/// client asked for (a BDL of 32 entries wants a power of two, say).
pub fn setPeriods(n: u32) void {
    g_stream.periods = n;
}

/// Periods are being played: the card's completions refill and report.
pub fn running() bool {
    return g_stream.state == .running or g_stream.state == .starting;
}

/// Copy the next period out of the client's ring into `dst` (one period long),
/// in whole frames, and fill the rest with silence -- an underrun when there
/// was not a whole period to play.
pub fn fillPeriod(dst: []u8) void {
    const period = dst.len;
    var have: usize = g_stream.ring.used();
    if (have > period) have = period;
    have -= have % driver.PCM_FRAME_BYTES;
    const got = if (have > 0) g_stream.ring.read(dst[0..have]) else 0;
    if (g_stream.queued_len < g_stream.queued.len) {
        const at = (g_stream.queued_head + g_stream.queued_len) % g_stream.queued.len;
        g_stream.queued[at] = @intCast(got / driver.PCM_FRAME_BYTES);
        g_stream.queued_len += 1;
    }
    if (got < period) {
        @memset(dst[got..period], 0);
        g_stream.underruns +%= 1;
    }
}

/// The card played one period, the oldest one filled: tell the client
/// (PCM_IPC_PERIOD).
pub fn periodPlayed() void {
    g_stream.played +%= 1;
    if (g_stream.queued_len > 0) {
        g_stream.frames_played +%= g_stream.queued[g_stream.queued_head];
        g_stream.queued_head = (g_stream.queued_head + 1) % g_stream.queued.len;
        g_stream.queued_len -= 1;
    }
    _ = driver.send(
        g_stream.owner,
        g_endpoint(),
        op.PCM_IPC_PERIOD,
        0,
        1,
        @bitCast(g_stream.played),
        @bitCast(g_stream.underruns),
        @bitCast(g_stream.frames_played),
    );
}

/// A step the backend reported `pending` has ended: 0, or a packed
/// WASMOS_ERR_AUDIO_* code. Whatever the outcome, the stream of an owner that
/// ended during the step is closed once the steps settle.
pub fn complete(code: i32) void {
    defer settleOwnerGone();
    switch (g_stream.state) {
        .opening => {
            if (code != 0) {
                dropStream();
                return finish(code, 0, 0);
            }
            g_stream.state = .prepared;
            var line = driver.Line{};
            _ = line.str(g_backend.tag).str(" stream open period=").dec(g_stream.period_bytes);
            _ = line.str(" periods=").dec(g_stream.periods);
            line.end();
            finish(0, 1, @intCast(g_stream.period_bytes));
        },
        .starting => {
            if (code != 0) {
                g_stream.state = .prepared;
                return finish(code, 0, 0);
            }
            g_stream.state = .running;
            var line = driver.Line{};
            _ = line.str(g_backend.tag).str(" stream started");
            line.end();
            finish(0, 0, 0);
        },
        .stopping => {
            if (code != 0) {
                // The card may still be playing: the stream stays running, so
                // its completions are still serviced and a STOP can be retried.
                g_stream.state = .running;
                g_closing = false;
                if (g_pending.silent) return abandon(code);
                return finish(code, 0, 0);
            }
            g_stream.state = .prepared;
            if (g_closing) return beginRelease();
            finish(0, 0, 0);
        },
        .releasing => {
            g_closing = false;
            if (code != 0) {
                // The card still holds the stream; CLOSE may be retried.
                g_stream.state = .prepared;
                if (g_pending.silent) return abandon(code);
                return finish(code, 0, 0);
            }
            dropStream();
            finish(0, 0, 0);
        },
        else => {},
    }
}

/// A close for an owner that ended failed at the card, and nobody is left to
/// retry it. The stream is forgotten -- its ring is already revoked -- so a new
/// owner can open; the card stays as the failed step left it, and the next
/// OPEN's configuration step reports a card that cannot recover.
fn abandon(code: i32) void {
    var line = driver.Line{};
    _ = line.str(g_backend.tag).str(" closing for an ended owner failed, code=").dec(@as(u32, @bitCast(code)));
    line.end();
    dropStream();
    finish(code, 0, 0);
}

// --- protocol -------------------------------------------------------------------

fn busy() bool {
    return switch (g_stream.state) {
        .opening, .starting, .stopping, .releasing => true,
        else => false,
    };
}

fn sendError(dest: i32, request_id: i32, code: i32) void {
    if (dest < 0) return;
    _ = driver.send(dest, g_endpoint(), op.PCM_IPC_ERROR, request_id, code, 0, 0, 0);
}

fn finish(code: i32, arg1: i32, arg2: i32) void {
    const p = g_pending;
    g_pending = .{};
    if (p.silent or p.reply_to < 0) return;
    if (code != 0) return sendError(p.reply_to, p.request_id, code);
    _ = driver.send(p.reply_to, g_endpoint(), op.PCM_IPC_RESP, p.request_id, 0, arg1, arg2, 0);
}

fn run(r: Result) void {
    switch (r) {
        .done => complete(0),
        .failed => |c| complete(c),
        .pending => {},
    }
}

/// Forget the stream: unmap the ring (the borrow is the owner's to end).
fn dropStream() void {
    if (g_stream.ring_borrow > 0) driver.bufferUnmapBorrow(g_stream.ring_borrow);
    var line = driver.Line{};
    _ = line.str(g_backend.tag).str(" stream closed periods=").dec(g_stream.played);
    _ = line.str(" underruns=").dec(g_stream.underruns);
    line.end();
    g_stream = .{};
    g_owner_gone = false;
}

fn beginRelease() void {
    g_stream.state = .releasing;
    run(g_backend.release());
}

/// STOP, and RELEASE after it when closing.
fn beginStop(reply_to: i32, request_id: i32, closing: bool, silent: bool) void {
    g_closing = closing;
    g_pending = .{ .reply_to = reply_to, .request_id = request_id, .silent = silent };
    if (g_stream.state == .running) {
        g_stream.state = .stopping;
        return run(g_backend.stop());
    }
    if (closing) return beginRelease();
    finish(0, 0, 0);
}

/// Close the stream of an owner that ended during a step, once the steps have
/// settled. An open that failed meanwhile left nothing to close.
fn settleOwnerGone() void {
    if (!g_owner_gone or busy()) return;
    g_owner_gone = false;
    if (g_stream.owner >= 0 and g_stream.state != .closed) beginStop(-1, 0, true, true);
}

/// A request the driver can take now: the card up, no step running. Answers
/// the refusal itself and returns false otherwise.
fn admit(msg: *const co.IpcMessage) bool {
    if (!g_backend.ready()) {
        sendError(msg.source, msg.request_id, status.WASMOS_ERR_AUDIO_NO_DEVICE);
        return false;
    }
    if (busy()) {
        sendError(msg.source, msg.request_id, status.WASMOS_ERR_AUDIO_BAD_STATE);
        return false;
    }
    return true;
}

/// The stream named by a START/STOP/CLOSE, owned by the sender.
fn ownStream(msg: *const co.IpcMessage) bool {
    if (g_stream.state == .closed or msg.arg0 != 1) {
        sendError(msg.source, msg.request_id, status.WASMOS_ERR_AUDIO_NO_STREAM);
        return false;
    }
    if (msg.source != g_stream.owner) {
        sendError(msg.source, msg.request_id, status.WASMOS_ERR_AUDIO_NOT_OWNER);
        return false;
    }
    return true;
}

fn handleOpen(msg: *const co.IpcMessage) void {
    if (!admit(msg)) return;
    if (g_stream.state != .closed) return sendError(msg.source, msg.request_id, status.WASMOS_ERR_AUDIO_BUSY);
    var desc = driver.PcmStreamOpen{};
    // The descriptor must be the requester's own, lent to this driver.
    if (msg.arg2 != @sizeOf(driver.PcmStreamOpen) or
        !driver.bufferLentBy(msg.arg0, msg.source, driver.BUFFER_GRANT_READ) or
        !driver.bufferRead(msg.arg0, &desc, msg.arg1) or
        desc.version != driver.PCM_STREAM_OPEN_VERSION or desc.bytes != @sizeOf(driver.PcmStreamOpen))
    {
        return sendError(msg.source, msg.request_id, status.WASMOS_ERR_AUDIO_BAD_DESCRIPTOR);
    }
    if (desc.rate != driver.PCM_RATE or desc.channels != driver.PCM_CHANNELS or
        desc.sample_format != driver.AUDIO_FMT_S16LE)
    {
        return sendError(msg.source, msg.request_id, status.WASMOS_ERR_AUDIO_UNSUPPORTED_FORMAT);
    }
    var period = if (desc.period_bytes == 0) DEFAULT_PERIOD_BYTES else desc.period_bytes;
    period -= period % driver.PCM_FRAME_BYTES;
    var n = if (desc.periods == 0) DEFAULT_PERIODS else desc.periods;
    if (period < MIN_PERIOD_BYTES or period > MAX_PERIOD_BYTES or n < 2) {
        return sendError(msg.source, msg.request_id, status.WASMOS_ERR_AUDIO_BAD_DESCRIPTOR);
    }
    if (n > MAX_PERIODS) n = MAX_PERIODS;
    // The ring is the requester's buffer, under the borrow the kernel says it
    // granted, and only as far as its real extent reaches.
    const window = driver.mapLentBuffer(msg.source, @bitCast(desc.ring_buffer_id), desc.ring_bytes) orelse
        return sendError(msg.source, msg.request_id, status.WASMOS_ERR_AUDIO_BAD_RING);
    var ring = ringbuf.Ring{};
    if (!ring.attach(window.base, desc.ring_bytes) or ring.capacity() < period) {
        driver.bufferUnmapBorrow(window.borrow);
        return sendError(msg.source, msg.request_id, status.WASMOS_ERR_AUDIO_BAD_RING);
    }
    g_stream = .{
        .state = .opening,
        .owner = msg.source,
        .ring = ring,
        .ring_borrow = window.borrow,
        .period_bytes = period,
        .periods = n,
    };
    g_pending = .{ .reply_to = msg.source, .request_id = msg.request_id };
    run(g_backend.open(period, n));
}

fn handleStart(msg: *const co.IpcMessage) void {
    if (!admit(msg) or !ownStream(msg)) return;
    if (g_stream.state != .prepared) return sendError(msg.source, msg.request_id, status.WASMOS_ERR_AUDIO_BAD_STATE);
    g_pending = .{ .reply_to = msg.source, .request_id = msg.request_id };
    g_stream.state = .starting;
    // A start queues freshly filled periods; what a stop left queued is gone.
    g_stream.queued_head = 0;
    g_stream.queued_len = 0;
    run(g_backend.start());
}

/// The stream's owner ended: close the stream for it. Its ring is already
/// detached (the kernel revoked the borrow), so nothing more is played from it.
/// A step that is running is let finish first.
fn handleHangup(msg: *const co.IpcMessage) void {
    if (g_stream.owner < 0 or msg.arg0 != g_stream.owner) return;
    if (busy()) {
        g_owner_gone = true;
        return;
    }
    if (g_stream.state != .closed) beginStop(-1, 0, true, true);
}

/// Serve a `pcm` request or a hangup; false for any other message.
pub fn handle(msg: *const co.IpcMessage) bool {
    switch (msg.type) {
        op.PCM_IPC_OPEN_REQ => handleOpen(msg),
        op.PCM_IPC_START_REQ => handleStart(msg),
        op.PCM_IPC_STOP_REQ => if (admit(msg) and ownStream(msg)) beginStop(msg.source, msg.request_id, false, false),
        op.PCM_IPC_CLOSE_REQ => if (admit(msg) and ownStream(msg)) beginStop(msg.source, msg.request_id, true, false),
        op.WASMOS_IPC_HANGUP => handleHangup(msg),
        else => return false,
    }
    return true;
}
