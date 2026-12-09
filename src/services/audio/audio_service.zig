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
//! Every request is answered without waiting: client requests from state the
//! service holds, device requests through the event loop's intents.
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
    ring_borrow: i32 = -1,
    ring: ringbuf.Ring = .{},
    conv: mix.Converter = .{},
    frame_bytes: u32 = 0,
    rate: u32 = 0,
    started: bool = false,
    /// Input taken from the ring, not yet converted (whole frames).
    stage: [STAGE_BYTES]u8 = undefined,
    stage_pos: usize = 0,
    stage_len: usize = 0,
    /// Bytes taken from the ring during the current mix pass.
    took: u32 = 0,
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

fn findClient(id: i32) ?*Client {
    var it = g_clients;
    while (it) |c| : (it = c.next) {
        if (c.id == id) return c;
    }
    return null;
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
    driver.bufferUnmapBorrow(victim.ring_borrow);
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
};

var g_dev: Device = .{};

/// Forget the device stream and give its buffers back, which revokes the
/// driver's borrows (and with them its window on the device ring).
fn dropDevice() void {
    if (g_dev.desc_bid > 0) driver.bufferRelease(g_dev.desc_bid);
    if (g_dev.ring_bid > 0) driver.bufferRelease(g_dev.ring_bid);
    g_dev = .{};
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
    if (loop().intentSend(pcm_endpoint, endpoint(), op.PCM_IPC_OPEN_REQ, .{ g_dev.desc_bid, 0, @sizeOf(driver.PcmStreamOpen), 0 }, onDeviceOpened, null, null) != 0) {
        deviceFailed("open send");
    }
}

fn deviceFailed(what: []const u8) void {
    var line = driver.Line{};
    _ = line.str("[audio] device stream failed: ").str(what);
    line.end();
    dropDevice();
}

fn onDeviceOpened(user: ?*anyopaque, msg: *const co.IpcMessage) callconv(.c) void {
    _ = user;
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
    if (anyStarted()) startDevice();
}

/// Prime the device ring and start the device stream.
fn startDevice() void {
    if (g_dev.state != .prepared) return;
    mixAhead();
    g_dev.state = .starting;
    g_dev.idle_periods = 0;
    if (loop().intentSend(g_dev.endpoint, endpoint(), op.PCM_IPC_START_REQ, .{ g_dev.stream_id, 0, 0, 0 }, onDeviceStarted, null, null) != 0) {
        g_dev.state = .prepared;
    }
}

fn onDeviceStarted(user: ?*anyopaque, msg: *const co.IpcMessage) callconv(.c) void {
    _ = user;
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
    if (loop().intentSend(g_dev.endpoint, endpoint(), op.PCM_IPC_STOP_REQ, .{ g_dev.stream_id, 0, 0, 0 }, onDeviceStopped, null, null) != 0) {
        g_dev.state = .running;
    }
}

fn onDeviceStopped(user: ?*anyopaque, msg: *const co.IpcMessage) callconv(.c) void {
    _ = user;
    _ = msg;
    if (g_dev.state != .stopping) return;
    g_dev.state = .prepared;
    if (anyStarted()) startDevice();
}

/// Adopt the first "pcm" provider as the output when there is none.
fn findDevice() void {
    if (g_dev.state != .none) return;
    var providers: [4]driver.ClassEntry = undefined;
    const total = driver.lookupClass(g_proc_endpoint, driver.PCM_CLASS, providers[0..], nextRequestId()) orelse return;
    if (total < 1) return;
    openDevice(@bitCast(providers[0].endpoint), providers[0].instance);
}

// --- the mixer ---------------------------------------------------------------------

var g_acc: [MIX_FRAMES * 2]i32 = undefined;
var g_out: [MIX_FRAMES * driver.PCM_FRAME_BYTES]u8 = undefined;

/// Mix `frames` output frames of client `c` into g_acc.
///
/// A byte taken from a client ring is one the client may consider played:
/// a client closes once `read` reaches `write`, and its stream goes with it.
/// So the stage takes only the input these output frames consume -- their
/// span at the stream's rate, plus the resampler's one frame of lookahead --
/// never a read-ahead that a close would throw away.
fn pull(c: *Client, frames: usize) void {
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
            if (want == 0) return;
            const got = c.ring.read(c.stage[0..want]);
            c.took += got;
            c.stage_pos = 0;
            c.stage_len = got;
            if (got == 0) return;
        }
        var consumed: usize = 0;
        done += c.conv.mix(c.stage[c.stage_pos..c.stage_len], &consumed, g_acc[2 * done ..], frames - done);
        c.stage_pos += consumed;
    }
}

/// Fill the device ring up to TARGET_PERIODS periods from every started
/// client, then tell each client that gave data.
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
            if (c.started) pull(c, frames);
        }
        mix.finish(g_acc[0 .. 2 * frames], &g_out, frames, g_volume);
        _ = g_dev.ring.write(g_out[0 .. frames * driver.PCM_FRAME_BYTES]);
    }
    it = g_clients;
    while (it) |c| : (it = c.next) {
        if (c.took > 0) _ = driver.send(c.owner, endpoint(), op.AUDIO_IPC_SPACE, 0, c.id, 0, 0, 0);
    }
}

fn onPeriod(msg: *const co.IpcMessage) void {
    if (msg.source != g_dev.endpoint or g_dev.state != .running) return;
    const underruns: u32 = @bitCast(msg.arg2);
    if (underruns != g_dev.underruns and anyStarted()) {
        // Counted, never fatal: the card played silence for that period.
        g_dev.underruns = underruns;
    }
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

fn handleOpen(msg: *const co.IpcMessage) void {
    if (g_dev.state == .none) return refuse(msg, status.WASMOS_ERR_AUDIO_NO_DEVICE);
    var desc = driver.AudioStreamOpen{};
    if (msg.arg2 != @sizeOf(driver.AudioStreamOpen) or
        !driver.bufferRead(msg.arg0, &desc, msg.arg1) or
        desc.version != driver.AUDIO_STREAM_OPEN_VERSION or desc.bytes != @sizeOf(driver.AudioStreamOpen) or
        desc.direction != driver.AUDIO_DIR_PLAYBACK)
    {
        return refuse(msg, status.WASMOS_ERR_AUDIO_BAD_DESCRIPTOR);
    }
    if (!mix.supported(desc.sample_format, desc.channels, desc.rate)) {
        return refuse(msg, status.WASMOS_ERR_AUDIO_UNSUPPORTED_FORMAT);
    }
    const borrow: i32 = @bitCast(desc.ring_borrow_id);
    const base = driver.bufferMapBorrow(borrow, driver.BUFFER_GRANT_READ | driver.BUFFER_GRANT_WRITE) orelse
        return refuse(msg, status.WASMOS_ERR_AUDIO_BAD_RING);
    var ring = ringbuf.Ring{};
    if (!ring.attach(base, desc.ring_bytes) or ring.capacity() < MIN_CLIENT_RING) {
        driver.bufferUnmapBorrow(borrow);
        return refuse(msg, status.WASMOS_ERR_AUDIO_BAD_RING);
    }
    const c = allocClient() orelse {
        driver.bufferUnmapBorrow(borrow);
        return refuse(msg, status.WASMOS_ERR_AUDIO_BUSY);
    };
    c.* = .{
        .id = g_next_id,
        .owner = msg.source,
        .ring_borrow = borrow,
        .ring = ring,
        .conv = mix.Converter.init(desc.sample_format, desc.channels, desc.rate),
        .frame_bytes = mix.frameBytes(desc.sample_format, desc.channels),
        .rate = desc.rate,
    };
    g_next_id +%= 1;
    if (g_next_id <= 0) g_next_id = 1;
    c.next = g_clients;
    g_clients = c;
    // The client's share of one device period, in its own format.
    const dev_frames = g_dev.period_bytes / driver.PCM_FRAME_BYTES;
    const frames = (dev_frames * desc.rate + mix.OUT_RATE - 1) / mix.OUT_RATE;
    reply(msg, c.id, @intCast(frames * c.frame_bytes));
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

fn handleClose(msg: *const co.IpcMessage) void {
    const c = ownStream(msg) orelse return;
    dropClient(c);
    reply(msg, 0, 0);
}

fn handleSetVolume(msg: *const co.IpcMessage) void {
    if (msg.arg0 < 0 or msg.arg0 > @as(i32, @intCast(mix.UNITY))) return refuse(msg, status.WASMOS_ERR_AUDIO_BAD_DESCRIPTOR);
    g_volume = @intCast(msg.arg0);
    reply(msg, 0, 0);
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
/// its endpoint.
fn handleClassEvent(msg: *const co.IpcMessage) void {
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

fn onMessage(user: ?*anyopaque, msg: *const co.IpcMessage) callconv(.c) void {
    _ = user;
    switch (msg.type) {
        op.AUDIO_IPC_OPEN_REQ => handleOpen(msg),
        op.AUDIO_IPC_START_REQ => handleStart(msg),
        op.AUDIO_IPC_STOP_REQ => handleStop(msg),
        op.AUDIO_IPC_CLOSE_REQ => handleClose(msg),
        op.AUDIO_IPC_SET_VOLUME_REQ => handleSetVolume(msg),
        op.PCM_IPC_PERIOD => onPeriod(msg),
        op.WASMOS_IPC_HANGUP => handleHangup(msg),
        op.SVC_IPC_CLASS_EVENT => handleClassEvent(msg),
        // A driver's late answer to an intent this service no longer tracks.
        op.PCM_IPC_RESP, op.PCM_IPC_ERROR => {},
        else => refuse(msg, status.WASMOS_ERR_AUDIO_BAD_STATE),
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
    findDevice();
    if (driver.registerService(g_proc_endpoint, endpoint(), "audio", driver.AUDIO_CLASS, 0, nextRequestId()) == null) {
        driver.log("[audio] service registration failed");
        return;
    }
    driver.notifyReady(g_proc_endpoint);
    driver.log("[audio] ready");
}
