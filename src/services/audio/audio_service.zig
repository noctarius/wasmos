//! audio_service.zig — the system audio service, class "audio"
//! (docs/architecture/39-audio.md).
//!
//! Applications open playback streams here; the service converts each to the
//! canonical format (S16LE, stereo, 48 kHz), mixes them, applies the master
//! volume and feeds ONE device stream on the first provider of class "pcm".
//!
//! Rings
//! -----
//! Each client stream ring is the CLIENT's buffer, mapped here with
//! `xfer_buffer_map_borrow(READ|WRITE)`; this service consumes it. The device
//! ring is THIS service's buffer, lent to the driver, which consumes it. A ring
//! dies with its owner's borrow: a client that ends takes its ring with it,
//! and its window here reads zeros from then on.
//!
//! Clock
//! -----
//! The card is the clock. Every PCM_IPC_PERIOD the driver sends mixes the
//! device ring back up to TARGET_PERIODS periods. Whenever a client ring gave
//! data, its owner hears AUDIO_IPC_SPACE. The device stream starts when a
//! client starts and stops after IDLE_STOP_PERIODS periods with no started
//! client, so an idle system takes no period interrupts.
//!
//! Position
//! --------
//! Device frames are counted from the service's start (`g_written`). Each
//! stream records which of them it filled (mix.Position). The card's played
//! position (`g_card_played`) advances by the ring frames each PCM_IPC_PERIOD
//! reports played, which leaves out the silence a driver padded a short period
//! with; the frames between the two are in flight, the latency a POSITION
//! answer reports.
//!
//! Every request is answered without waiting: client requests from state the
//! service holds (an OPEN that arrives while the device stream is being found
//! or opened is answered when it is), driver and process-manager requests as
//! ordinary messages matched by their sender and request id.
const driver = @import("driver.zig");
const ringbuf = @import("ringbuf.zig");
const co = @import("coroutine.zig");
const op = @import("wasmos_opcodes.zig");
const status = @import("wasmos_status.zig");
const abi = @import("wasmos_constants.zig");
const mix = @import("mix.zig");

/// Device ring data capacity: 16 KiB, about 85 ms of the canonical stream.
const DEVICE_RING_CAPACITY: u32 = 16384;
/// Periods the driver keeps queued on the card.
const DEVICE_PERIODS: u32 = 2;
/// Device period requested: 10 ms.
const DEVICE_PERIOD_FRAMES: u32 = 480;
/// Device ring fill the mixer keeps, in periods.
const TARGET_PERIODS: u32 = 2;
/// Periods without a started client after which the device stream stops.
const IDLE_STOP_PERIODS: u32 = 16;
/// A client ring smaller than this cannot hold a period of the slowest format.
const MIN_CLIENT_RING: u32 = 1024;
/// Output frames mixed per pass, bounding the static mix buffers.
const MIX_FRAMES: usize = 512;
/// Input bytes a client stream stages per ring read.
const STAGE_BYTES: usize = 1024;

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

/// The service endpoint: client requests, driver answers and notifications,
/// class events and hangups all arrive here.
fn endpoint() i32 {
    return wasmos_async_service.reply_endpoint;
}

var g_proc_endpoint: i32 = -1;
var g_request_id: i32 = 0x6100;
var g_volume: u32 = mix.UNITY;

fn nextRequestId() i32 {
    g_request_id +%= 1;
    return g_request_id;
}

// --- client streams -------------------------------------------------------------

const Client = struct {
    next: ?*Client = null,
    id: i32 = 0,
    owner: i32 = -1,
    /// The kernel-resolved borrow the ring window was mapped by; -1 once the
    /// window is gone.
    ring_borrow: i32 = -1,
    ring: ringbuf.Ring = .{},
    conv: mix.Converter = .{},
    frame_bytes: u32 = 0,
    rate: u32 = 0,
    started: bool = false,
    /// OPEN arrived before the device stream existed; its answer waits for the
    /// device stream (or the failure to get one).
    open_pending: bool = false,
    open_request: i32 = 0,
    /// CLOSE answered, ring gone; mixed until the converter's tail is played.
    closing: bool = false,
    drained: bool = false,
    /// Input taken from the ring, not yet converted (whole frames).
    stage: [STAGE_BYTES]u8 = undefined,
    stage_pos: usize = 0,
    stage_len: usize = 0,
    /// Bytes taken from the ring during the current mix pass.
    took: u32 = 0,
    /// Which device frames this stream filled.
    position: mix.Position = .{},
};

/// Client records live in the module heap: a bump region above live data,
/// with closed records reused. The only limit is that memory.
extern var __heap_base: u8;
const HEAP_BYTES: usize = 1 << 20;
var g_heap_cursor: usize = 0;
var g_free: ?*Client = null;
var g_clients: ?*Client = null;
var g_next_id: i32 = 1;

fn allocClient() ?*Client {
    if (g_free) |c| {
        g_free = c.next;
        return c;
    }
    const base = @intFromPtr(&__heap_base);
    if (g_heap_cursor == 0) g_heap_cursor = base;
    const at = (g_heap_cursor + @alignOf(Client) - 1) & ~@as(usize, @alignOf(Client) - 1);
    if (at + @sizeOf(Client) > base + HEAP_BYTES) return null;
    g_heap_cursor = at + @sizeOf(Client);
    return @ptrFromInt(at);
}

/// A stream the owner can address: answered OPEN, not closed.
fn findClient(id: i32) ?*Client {
    var it = g_clients;
    while (it) |c| : (it = c.next) {
        if (c.id == id and !c.open_pending and !c.closing) return c;
    }
    return null;
}

fn unmapRing(c: *Client) void {
    if (c.ring_borrow > 0) driver.bufferUnmapBorrow(c.ring_borrow);
    c.ring_borrow = -1;
    c.ring = .{};
}

/// Unlink and recycle `victim`, detaching its ring window.
fn dropClient(victim: *Client) void {
    var link: *?*Client = &g_clients;
    while (link.*) |c| {
        if (c == victim) {
            link.* = c.next;
            break;
        }
        link = &c.next;
    }
    unmapRing(victim);
    victim.* = .{};
    victim.next = g_free;
    g_free = victim;
}

fn anyStarted() bool {
    var it = g_clients;
    while (it) |c| : (it = c.next) {
        if (c.started) return true;
    }
    return false;
}

/// The client's share of one device period, in its own format.
fn periodShare(c: *const Client) i32 {
    const dev_frames = g_dev.period_bytes / driver.PCM_FRAME_BYTES;
    const frames = (dev_frames * c.rate + mix.OUT_RATE - 1) / mix.OUT_RATE;
    return @intCast(frames * c.frame_bytes);
}

/// Answer every OPEN that waited for the device stream.
fn answerPendingOpens() void {
    var it = g_clients;
    while (it) |c| : (it = c.next) {
        if (!c.open_pending) continue;
        c.open_pending = false;
        _ = driver.send(c.owner, endpoint(), op.AUDIO_IPC_RESP, c.open_request, 0, c.id, periodShare(c), 0);
    }
}

/// Refuse every OPEN that waited for a device stream that will not come.
fn refusePendingOpens(code: i32) void {
    var it = g_clients;
    while (it) |c| {
        it = c.next;
        if (!c.open_pending) continue;
        _ = driver.send(c.owner, endpoint(), op.AUDIO_IPC_ERROR, c.open_request, code, 0, 0, 0);
        dropClient(c);
    }
}

// --- the device stream ------------------------------------------------------------

const DevState = enum { none, opening, prepared, starting, running, stopping };

const Device = struct {
    endpoint: i32 = -1,
    instance: u32 = 0,
    state: DevState = .none,
    stream_id: i32 = 0,
    period_bytes: u32 = DEVICE_PERIOD_FRAMES * driver.PCM_FRAME_BYTES,
    ring_bid: i32 = -1,
    ring_borrow: i32 = -1,
    ring: ringbuf.Ring = .{},
    desc_bid: i32 = -1,
    idle_periods: u32 = 0,
    played: u32 = 0,
    underruns: u32 = 0,
    /// The driver's free-running count of ring frames played, as last reported.
    frames_played: u32 = 0,
};

var g_dev: Device = .{};

/// Device frames mixed since the service started, across every device stream.
var g_written: u64 = 0;
/// Device frames the card has played. Frames that can no longer be played --
/// taken by a card that was stopped, or held by a device stream that was
/// dropped -- count as played, so the position moves on past them.
var g_card_played: u64 = 0;

/// Device frames written but not yet heard.
fn inFlight() u64 {
    return g_written - g_card_played;
}

/// Device frames the driver has taken from the device ring.
fn cardTaken() u64 {
    const in_ring: u64 = switch (g_dev.state) {
        .none, .opening => 0,
        else => g_dev.ring.used() / driver.PCM_FRAME_BYTES,
    };
    return g_written - @min(in_ring, g_written);
}

/// The card played `frames` more device frames; it cannot have played more
/// than the driver took.
fn cardPlayed(frames: u64) void {
    g_card_played = @min(g_card_played + frames, cardTaken());
}

/// Everything already taken from the device ring is either played or lost.
fn cardTookAll() void {
    const taken = cardTaken();
    if (taken > g_card_played) g_card_played = taken;
}

/// The one request on the driver, if any. Its answer is matched in onMessage
/// by the driver's endpoint and this id, so a client's request that happens to
/// carry the same id on this shared endpoint is not taken for the driver's
/// answer -- the rule a loop intent also applies (sender and id, #554).
const DevRequest = enum { none, open, start, stop };
var g_dev_req: DevRequest = .none;
var g_dev_req_id: i32 = 0;

fn deviceRequest(kind: DevRequest, msg_type: i32, a0: i32, a1: i32, a2: i32) bool {
    const id = nextRequestId();
    if (driver.send(g_dev.endpoint, endpoint(), msg_type, id, a0, a1, a2, 0) != 0) return false;
    g_dev_req = kind;
    g_dev_req_id = id;
    return true;
}

/// Forget the device stream and give its buffers back, which revokes the
/// driver's borrows (and with them its window on the device ring). OPENs that
/// waited for it are refused; streams that were draining are dropped, since
/// nothing will play their tail.
fn dropDevice() void {
    g_card_played = g_written;
    if (g_dev.desc_bid > 0) driver.bufferRelease(g_dev.desc_bid);
    if (g_dev.ring_bid > 0) driver.bufferRelease(g_dev.ring_bid);
    g_dev = .{};
    g_dev_req = .none;
    refusePendingOpens(status.WASMOS_ERR_AUDIO_NO_DEVICE);
    var it = g_clients;
    while (it) |c| {
        it = c.next;
        if (c.closing) dropClient(c);
    }
}

fn log2(s: []const u8, a: []const u8, v: u64) void {
    var line = driver.Line{};
    _ = line.str(s).str(a).dec(v);
    line.end();
}

/// Open the device stream on `pcm_endpoint`: a device ring of this service's
/// own, lent READ|WRITE, and the descriptor, lent READ.
fn openDevice(pcm_endpoint: i32, instance: u32) void {
    g_dev = .{ .endpoint = pcm_endpoint, .instance = instance };
    const bytes = ringbuf.bytesFor(DEVICE_RING_CAPACITY);
    g_dev.ring_bid = driver.bufferAcquire(bytes) orelse return deviceFailed("ring acquire");
    const base = driver.bufferMap(g_dev.ring_bid) orelse return deviceFailed("ring map");
    if (!g_dev.ring.init(base, bytes, DEVICE_RING_CAPACITY)) return deviceFailed("ring init");
    g_dev.ring_borrow = driver.bufferBorrow(pcm_endpoint, g_dev.ring_bid, driver.BUFFER_GRANT_READ | driver.BUFFER_GRANT_WRITE) orelse
        return deviceFailed("ring lend");
    const desc = driver.PcmStreamOpen{
        .period_bytes = DEVICE_PERIOD_FRAMES * driver.PCM_FRAME_BYTES,
        .periods = DEVICE_PERIODS,
        .ring_buffer_id = @bitCast(g_dev.ring_bid),
        .ring_borrow_id = @bitCast(g_dev.ring_borrow),
        .ring_bytes = bytes,
    };
    g_dev.desc_bid = driver.bufferAcquire(@sizeOf(driver.PcmStreamOpen)) orelse return deviceFailed("descriptor acquire");
    const raw: [*]const u8 = @ptrCast(&desc);
    if (!driver.bufferWrite(g_dev.desc_bid, raw[0..@sizeOf(driver.PcmStreamOpen)], 0) or
        driver.bufferBorrow(pcm_endpoint, g_dev.desc_bid, driver.BUFFER_GRANT_READ) == null)
    {
        return deviceFailed("descriptor lend");
    }
    g_dev.state = .opening;
    if (!deviceRequest(.open, op.PCM_IPC_OPEN_REQ, g_dev.desc_bid, 0, @sizeOf(driver.PcmStreamOpen))) {
        deviceFailed("open send");
    }
}

fn deviceFailed(what: []const u8) void {
    var line = driver.Line{};
    _ = line.str("[audio] device stream failed: ").str(what);
    line.end();
    dropDevice();
}

fn onDeviceOpened(msg: *const co.IpcMessage) void {
    if (g_dev.state != .opening) return;
    if (msg.type != op.PCM_IPC_RESP) {
        log2("[audio] pcm open refused", " code=", @as(u32, @bitCast(msg.arg0)));
        dropDevice();
        return;
    }
    // The descriptor has served; the ring stays lent for the stream's life.
    driver.bufferRelease(g_dev.desc_bid);
    g_dev.desc_bid = -1;
    g_dev.stream_id = msg.arg1;
    if (msg.arg2 > 0) g_dev.period_bytes = @bitCast(msg.arg2);
    g_dev.state = .prepared;
    log2("[audio] device stream open", " period=", g_dev.period_bytes);
    answerPendingOpens();
    if (anyStarted()) startDevice();
}

/// Prime the device ring and start the device stream.
fn startDevice() void {
    if (g_dev.state != .prepared) return;
    mixAhead();
    g_dev.state = .starting;
    g_dev.idle_periods = 0;
    if (!deviceRequest(.start, op.PCM_IPC_START_REQ, g_dev.stream_id, 0, 0)) g_dev.state = .prepared;
}

fn onDeviceStarted(msg: *const co.IpcMessage) void {
    if (g_dev.state != .starting) return;
    if (msg.type != op.PCM_IPC_RESP) {
        log2("[audio] pcm start refused", " code=", @as(u32, @bitCast(msg.arg0)));
        g_dev.state = .prepared;
        return;
    }
    g_dev.state = .running;
    // Starting queued every period the ring held on the card, emptying it; the
    // next period the card hands back is refilled from the ring, so fill it
    // now rather than on that period's event, which comes after the refill.
    mixAhead();
}

fn stopDevice() void {
    if (g_dev.state != .running) return;
    g_dev.state = .stopping;
    if (!deviceRequest(.stop, op.PCM_IPC_STOP_REQ, g_dev.stream_id, 0, 0)) g_dev.state = .running;
}

fn onDeviceStopped(msg: *const co.IpcMessage) void {
    _ = msg;
    if (g_dev.state != .stopping) return;
    cardTookAll();
    g_dev.state = .prepared;
    if (anyStarted()) startDevice();
}

/// The driver answered: route it to the step that asked, if it is the answer
/// to the one request on the driver.
fn onDeviceAnswer(msg: *const co.IpcMessage) void {
    if (g_dev.state == .none or msg.source != g_dev.endpoint) return;
    if (g_dev_req == .none or msg.request_id != g_dev_req_id) return;
    const kind = g_dev_req;
    g_dev_req = .none;
    switch (kind) {
        .open => onDeviceOpened(msg),
        .start => onDeviceStarted(msg),
        .stop => onDeviceStopped(msg),
        .none => {},
    }
}

// --- finding a device ---------------------------------------------------------------

/// The class lookup is an ordinary request on this loop, answered from the
/// process manager's endpoint into a buffer acquired once: a synchronous
/// lookup would park the service's only worker inside a hangup or a class
/// event.
const LOOKUP_ENTRIES: usize = 4;
var g_lookup_bid: i32 = -1;
var g_lookup_id: i32 = 0;

fn lookupPending() bool {
    return g_lookup_id != 0;
}

/// Adopt the first "pcm" provider as the output when there is none.
fn findDevice() void {
    if (g_dev.state != .none or lookupPending() or g_lookup_bid < 0) return;
    var name: [16]u8 = @splat(0);
    @memcpy(name[0..driver.PCM_CLASS.len], driver.PCM_CLASS);
    if (!driver.bufferWrite(g_lookup_bid, name[0..], 0)) return;
    const id = nextRequestId();
    if (driver.send(g_proc_endpoint, endpoint(), op.SVC_IPC_LOOKUP_CLASS_REQ, id, g_lookup_bid, @intCast(LOOKUP_ENTRIES), 0, 0) != 0) return;
    g_lookup_id = id;
}

fn onLookup(msg: *const co.IpcMessage) void {
    if (msg.source != g_proc_endpoint or !lookupPending() or msg.request_id != g_lookup_id) return;
    g_lookup_id = 0;
    if (g_dev.state != .none) return;
    if (msg.arg0 < 1) return refusePendingOpens(status.WASMOS_ERR_AUDIO_NO_DEVICE);
    var entries: [LOOKUP_ENTRIES]driver.ClassEntry = undefined;
    if (!driver.bufferRead(g_lookup_bid, &entries, 0)) return refusePendingOpens(status.WASMOS_ERR_AUDIO_NO_DEVICE);
    openDevice(@bitCast(entries[0].endpoint), entries[0].instance);
}

// --- the mixer ---------------------------------------------------------------------

var g_acc: [MIX_FRAMES * 2]i32 = undefined;
var g_out: [MIX_FRAMES * driver.PCM_FRAME_BYTES]u8 = undefined;

/// Mix up to `frames` output frames of client `c` into g_acc, from the start
/// of the pass; returns how many.
///
/// A byte taken from a client ring is one the client may consider played:
/// a client closes once `read` reaches `write`, and its stream goes with it.
/// So the stage takes only the input these output frames consume -- their
/// span at the stream's rate, plus the resampler's one frame of lookahead --
/// never a read-ahead that a close would throw away. A closing stream has no
/// ring left; its stage and the converter's held frame are played out, then
/// it is marked drained.
fn pull(c: *Client, frames: usize) usize {
    var done: usize = 0;
    while (done < frames) {
        if (c.stage_pos == c.stage_len) {
            const step: u64 = c.conv.step;
            const in_frames: u64 = (@as(u64, frames - done) * step + mix.UNITY - 1) / mix.UNITY + 1;
            var want = c.ring.used();
            const need: u64 = in_frames * c.frame_bytes;
            if (want > need) want = @intCast(need);
            if (want > STAGE_BYTES) want = STAGE_BYTES;
            want -= want % c.frame_bytes;
            const got = if (want > 0) c.ring.read(c.stage[0..want]) else 0;
            c.took += got;
            c.stage_pos = 0;
            c.stage_len = got;
            if (got == 0) break;
        }
        var consumed: usize = 0;
        done += c.conv.mix(c.stage[c.stage_pos..c.stage_len], &consumed, g_acc[2 * done ..], frames - done);
        c.stage_pos += consumed;
    }
    if (c.closing and done < frames) {
        const r = c.conv.flush(g_acc[2 * done ..], frames - done);
        done += r.produced;
        if (r.done) c.drained = true;
    }
    return done;
}

/// Fill the device ring up to TARGET_PERIODS periods from every started
/// client, then tell each client that gave data and retire drained ones.
fn mixAhead() void {
    if (g_dev.state == .none or g_dev.state == .opening) return;
    const target = TARGET_PERIODS * g_dev.period_bytes;
    var it = g_clients;
    while (it) |c| : (it = c.next) c.took = 0;
    while (true) {
        const used = g_dev.ring.used();
        if (used >= target) break;
        var frames: usize = (target - used) / driver.PCM_FRAME_BYTES;
        if (frames > MIX_FRAMES) frames = MIX_FRAMES;
        const free_frames = g_dev.ring.free() / driver.PCM_FRAME_BYTES;
        if (frames > free_frames) frames = free_frames;
        if (frames == 0) break;
        @memset(g_acc[0 .. 2 * frames], 0);
        it = g_clients;
        while (it) |c| : (it = c.next) {
            if (c.started and !c.drained) c.position.record(g_written, pull(c, frames));
        }
        mix.finish(g_acc[0 .. 2 * frames], &g_out, frames, g_volume);
        _ = g_dev.ring.write(g_out[0 .. frames * driver.PCM_FRAME_BYTES]);
        g_written += frames;
    }
    it = g_clients;
    while (it) |c| {
        it = c.next;
        if (c.drained) {
            dropClient(c);
        } else if (c.took > 0) {
            // TODO(#502): sent every period the client's ring was drawn from,
            // so a client slower than real time keeps its endpoint full and
            // its own requests are refused IPC_ERR_FULL.
            _ = driver.send(c.owner, endpoint(), op.AUDIO_IPC_SPACE, 0, c.id, 0, 0, 0);
        }
    }
}

fn onPeriod(msg: *const co.IpcMessage) void {
    if (msg.source != g_dev.endpoint) return;
    if (g_dev.state == .starting or g_dev.state == .running or g_dev.state == .stopping) {
        const count: u32 = @bitCast(msg.arg3);
        cardPlayed(count -% g_dev.frames_played);
        g_dev.frames_played = count;
    }
    if (g_dev.state != .running) return;
    // Underruns are counted by the driver, never fatal: the card played
    // silence for a period the ring could not fill.
    g_dev.underruns = @bitCast(msg.arg2);
    g_dev.played = @bitCast(msg.arg1);
    mixAhead();
    if (anyStarted()) {
        g_dev.idle_periods = 0;
    } else {
        g_dev.idle_periods += 1;
        if (g_dev.idle_periods >= IDLE_STOP_PERIODS) stopDevice();
    }
}

// --- client requests ----------------------------------------------------------------

fn reply(msg: *const co.IpcMessage, arg1: i32, arg2: i32) void {
    _ = driver.send(msg.source, endpoint(), op.AUDIO_IPC_RESP, msg.request_id, 0, arg1, arg2, 0);
}

fn refuse(msg: *const co.IpcMessage, code: i32) void {
    if (msg.source < 0) return;
    _ = driver.send(msg.source, endpoint(), op.AUDIO_IPC_ERROR, msg.request_id, code, 0, 0, 0);
}

/// OPEN: answered at once when the device stream exists, deferred while it is
/// being found or opened, refused when there is no device to find.
fn handleOpen(msg: *const co.IpcMessage) void {
    const deferred = g_dev.state == .opening or (g_dev.state == .none and lookupPending());
    if (g_dev.state == .none and !deferred) return refuse(msg, status.WASMOS_ERR_AUDIO_NO_DEVICE);
    var desc = driver.AudioStreamOpen{};
    // The descriptor must be the requester's own, lent to this service.
    if (msg.arg2 != @sizeOf(driver.AudioStreamOpen) or
        !driver.bufferLentBy(msg.arg0, msg.source, driver.BUFFER_GRANT_READ) or
        !driver.bufferRead(msg.arg0, &desc, msg.arg1) or
        desc.version != driver.AUDIO_STREAM_OPEN_VERSION or desc.bytes != @sizeOf(driver.AudioStreamOpen) or
        desc.direction != driver.AUDIO_DIR_PLAYBACK)
    {
        return refuse(msg, status.WASMOS_ERR_AUDIO_BAD_DESCRIPTOR);
    }
    if (!mix.supported(desc.sample_format, desc.channels, desc.rate)) {
        return refuse(msg, status.WASMOS_ERR_AUDIO_UNSUPPORTED_FORMAT);
    }
    // The ring is the requester's buffer, under the borrow the kernel says it
    // granted, and only as far as its real extent reaches.
    const window = driver.mapLentBuffer(msg.source, @bitCast(desc.ring_buffer_id), desc.ring_bytes) orelse
        return refuse(msg, status.WASMOS_ERR_AUDIO_BAD_RING);
    var ring = ringbuf.Ring{};
    if (!ring.attach(window.base, desc.ring_bytes) or ring.capacity() < MIN_CLIENT_RING) {
        driver.bufferUnmapBorrow(window.borrow);
        return refuse(msg, status.WASMOS_ERR_AUDIO_BAD_RING);
    }
    const c = allocClient() orelse {
        driver.bufferUnmapBorrow(window.borrow);
        return refuse(msg, status.WASMOS_ERR_AUDIO_BUSY);
    };
    c.* = .{
        .id = g_next_id,
        .owner = msg.source,
        .ring_borrow = window.borrow,
        .ring = ring,
        .conv = mix.Converter.init(desc.sample_format, desc.channels, desc.rate),
        .frame_bytes = mix.frameBytes(desc.sample_format, desc.channels),
        .rate = desc.rate,
        .open_pending = deferred,
        .open_request = msg.request_id,
    };
    g_next_id +%= 1;
    if (g_next_id <= 0) g_next_id = 1;
    c.next = g_clients;
    g_clients = c;
    if (!deferred) reply(msg, c.id, periodShare(c));
}

/// The stream a START/STOP/CLOSE names, if the sender owns it; refuses
/// otherwise.
fn ownStream(msg: *const co.IpcMessage) ?*Client {
    const c = findClient(msg.arg0) orelse {
        refuse(msg, status.WASMOS_ERR_AUDIO_NO_STREAM);
        return null;
    };
    if (c.owner != msg.source) {
        refuse(msg, status.WASMOS_ERR_AUDIO_NOT_OWNER);
        return null;
    }
    return c;
}

fn handleStart(msg: *const co.IpcMessage) void {
    const c = ownStream(msg) orelse return;
    c.started = true;
    reply(msg, 0, 0);
    switch (g_dev.state) {
        .prepared => startDevice(),
        .running => mixAhead(),
        else => {},
    }
}

fn handleStop(msg: *const co.IpcMessage) void {
    const c = ownStream(msg) orelse return;
    c.started = false;
    reply(msg, 0, 0);
}

/// CLOSE: answered at once, and the ring window goes with it. What the stream
/// already gave -- its stage and the converter's held frame -- still plays
/// while the device runs, so a client that closed at `read == write` loses
/// nothing; the record is retired once that tail is out.
fn handleClose(msg: *const co.IpcMessage) void {
    const c = ownStream(msg) orelse return;
    reply(msg, 0, 0);
    if (c.started and (g_dev.state == .running or g_dev.state == .starting)) {
        c.closing = true;
        unmapRing(c);
    } else {
        dropClient(c);
    }
}

fn validVolume(v: i32) bool {
    return v >= 0 and v <= @as(i32, @intCast(mix.UNITY));
}

fn handleSetVolume(msg: *const co.IpcMessage) void {
    if (!validVolume(msg.arg0)) return refuse(msg, status.WASMOS_ERR_AUDIO_BAD_VOLUME);
    g_volume = @intCast(msg.arg0);
    reply(msg, 0, 0);
}

/// SET_STREAM_VOLUME: the stream's own volume, applied as it is mixed, so it
/// is heard from the next frames the service takes; frames already in the
/// device ring keep the volume they were mixed at.
fn handleSetStreamVolume(msg: *const co.IpcMessage) void {
    const c = ownStream(msg) orelse return;
    if (!validVolume(msg.arg1)) return refuse(msg, status.WASMOS_ERR_AUDIO_BAD_VOLUME);
    c.conv.gain = @intCast(msg.arg1);
    reply(msg, 0, 0);
}

/// POSITION: the stream's frames the card has played and the frames in flight
/// between the service and the card, both at the stream's rate. The client's
/// own ring is not counted: the client knows what it still holds.
fn handlePosition(msg: *const co.IpcMessage) void {
    const c = ownStream(msg) orelse return;
    const played = mix.streamFrames(c.position.played(g_card_played), c.conv.step);
    const latency = mix.streamFrames(inFlight(), c.conv.step);
    reply(msg, @bitCast(@as(u32, @truncate(played))), @intCast(@min(latency, 0x7fff_ffff)));
}

/// A peer ended: `arg0` names its endpoint. Close the streams it owned; if it
/// was the output device, drop the device stream and look for another.
fn handleHangup(msg: *const co.IpcMessage) void {
    var it = g_clients;
    while (it) |c| {
        it = c.next;
        if (c.owner == msg.arg0) dropClient(c);
    }
    if (g_dev.state != .none and msg.arg0 == g_dev.endpoint) {
        driver.log("[audio] output device ended");
        dropDevice();
        findDevice();
    }
}

/// A "pcm" provider arrived or left: arg0 the kind, arg1 the instance, arg2
/// its endpoint. Only the process manager sends these; the type is not
/// kernel-restricted, so the source is checked.
fn handleClassEvent(msg: *const co.IpcMessage) void {
    if (msg.source != g_proc_endpoint) return;
    if (msg.arg0 == @as(i32, @intCast(abi.SVC_CLASS_EVENT_REMOVE))) {
        if (g_dev.state != .none and msg.arg2 == g_dev.endpoint) {
            dropDevice();
            findDevice();
        }
        return;
    }
    if (msg.arg0 != @as(i32, @intCast(abi.SVC_CLASS_EVENT_ADD))) return;
    if (g_dev.state == .none) openDevice(msg.arg2, @bitCast(msg.arg1));
}

/// Messages nobody asked for, or of a type this service does not serve, get no
/// answer: replying to the unsolicited is how two services end up exchanging
/// errors forever.
fn onMessage(user: ?*anyopaque, msg: *const co.IpcMessage) callconv(.c) void {
    _ = user;
    switch (msg.type) {
        op.AUDIO_IPC_OPEN_REQ => handleOpen(msg),
        op.AUDIO_IPC_START_REQ => handleStart(msg),
        op.AUDIO_IPC_STOP_REQ => handleStop(msg),
        op.AUDIO_IPC_CLOSE_REQ => handleClose(msg),
        op.AUDIO_IPC_SET_VOLUME_REQ => handleSetVolume(msg),
        op.AUDIO_IPC_SET_STREAM_VOLUME_REQ => handleSetStreamVolume(msg),
        op.AUDIO_IPC_POSITION_REQ => handlePosition(msg),
        op.PCM_IPC_PERIOD => onPeriod(msg),
        op.PCM_IPC_RESP, op.PCM_IPC_ERROR => onDeviceAnswer(msg),
        op.SVC_IPC_LOOKUP_CLASS_RESP => onLookup(msg),
        op.WASMOS_IPC_HANGUP => handleHangup(msg),
        op.SVC_IPC_CLASS_EVENT => handleClassEvent(msg),
        else => {},
    }
}

// --- root task and entry -----------------------------------------------------------

var g_wake_future: co.Future = .{};
var g_wake_promise: co.Promise = .{};

/// Every step runs in `onMessage`; the root task only parks.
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
    g_proc_endpoint = driver.procEndpoint();
    if (g_proc_endpoint < 0 or endpoint() < 0) {
        driver.log("[audio] no process-manager endpoint");
        return;
    }
    if (!driver.subscribeClass(g_proc_endpoint, endpoint(), driver.PCM_CLASS, nextRequestId())) {
        driver.log("[audio] pcm class subscription failed");
    }
    g_lookup_bid = driver.bufferAcquire(LOOKUP_ENTRIES * @sizeOf(driver.ClassEntry)) orelse -1;
    findDevice();
    if (driver.registerService(g_proc_endpoint, endpoint(), "audio", driver.AUDIO_CLASS, 0, nextRequestId()) == null) {
        driver.log("[audio] service registration failed");
        return;
    }
    driver.notifyReady(g_proc_endpoint);
    driver.log("[audio] ready");
}
