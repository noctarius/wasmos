//! audio.zig — client side of the `audio` protocol
//! (docs/architecture/39-audio.md): open a playback stream on the audio
//! service, fill its ring, start, stop and close it.
//!
//! The stream ring and the open descriptor are transfer buffers this client
//! OWNS and lends to the service; the ring is a wasmos/ringbuf.h ring the
//! client produces into and the service consumes from. Every request is
//! asynchronous: a `*Start` call returns the future of its reply, and the
//! caller awaits it in its own task, then takes the outcome with `result`.
//!
//! The service sends AUDIO_IPC_SPACE whenever it took data from the ring;
//! `onSpace` (registered on the caller's event loop) settles `spaceFuture`, so
//! a producer that found the ring full awaits that instead of polling.
//!
//! Card-clocked rendering
//! ----------------------
//! A source with its own timeline -- a synthesizer, a decoder, a game's mixer
//! -- renders through a `Renderer`: it owns the loop's AUDIO_IPC_SPACE handler
//! and, on each announcement, asks the stream's fill function for exactly the
//! frames that fit below the stream's fill target. Production then follows
//! the frames the card has played, never the app's own pace. The service
//! announces space only after taking data, so the producer renders once
//! itself after START (and whenever it has data again after rendering none).
const driver = @import("driver.zig");
const ringbuf = @import("ringbuf.zig");
const co = @import("coroutine.zig");
const op = @import("wasmos_opcodes.zig");
const status = @import("wasmos_status.zig");

pub const FMT_U8 = driver.AUDIO_FMT_U8;
pub const FMT_S16LE = driver.AUDIO_FMT_S16LE;

/// The audio service's endpoint: the first provider of class "audio", or null
/// when there is none.
pub fn lookup(proc_endpoint: i32) ?i32 {
    var entries: [1]driver.ClassEntry = undefined;
    const total = driver.lookupClass(proc_endpoint, driver.AUDIO_CLASS, entries[0..], 0x5A00) orelse return null;
    if (total < 1) return null;
    return @bitCast(entries[0].endpoint);
}

pub const Stream = struct {
    service: i32 = -1,
    reply_endpoint: i32 = -1,
    /// The stream id the service named in its OPEN answer.
    id: i32 = -1,
    /// Bytes of the stream's format the service takes per device period.
    period_bytes: u32 = 0,
    frame_bytes: u32 = 0,
    ring_bid: i32 = -1,
    ring_borrow: i32 = -1,
    desc_bid: i32 = -1,
    desc_borrow: i32 = -1,
    ring: ringbuf.Ring = .{},
    request: co.IpcFuture = .{},
    space_future: co.Future = .{},
    space_promise: co.Promise = .{},
    space_armed: bool = false,
    /// The request in flight, so `result` knows what its answer carries.
    request_type: i32 = 0,
    /// From the last POSITION answer: frames of the stream the card has
    /// played (free-running) and frames in flight below the service, both at
    /// the stream's rate.
    played: u32 = 0,
    latency: u32 = 0,
    /// Renderer membership (`Renderer.add`).
    render_next: ?*Stream = null,
    fill: ?FillFn = null,
    fill_user: ?*anyopaque = null,
    fill_target: u32 = 0,

    /// Acquire and format the stream ring (`capacity` data bytes, a power of
    /// two) and the open descriptor, and lend both to `service`. Nothing is
    /// sent yet. False when a buffer could not be acquired, mapped or lent;
    /// `release` undoes what was done.
    pub fn prepare(self: *Stream, service: i32, reply_endpoint: i32, format: u32, channels: u32, rate: u32, capacity: u32) bool {
        self.* = .{ .service = service, .reply_endpoint = reply_endpoint };
        const fb: u32 = switch (format) {
            FMT_U8 => channels,
            FMT_S16LE => 2 * channels,
            else => 0,
        };
        if (fb == 0) return false;
        self.frame_bytes = fb;
        const bytes = ringbuf.bytesFor(capacity);
        self.ring_bid = driver.bufferAcquire(bytes) orelse return false;
        const base = driver.bufferMap(self.ring_bid) orelse return false;
        if (!self.ring.init(base, bytes, capacity)) return false;
        self.ring_borrow = driver.bufferBorrow(service, self.ring_bid, driver.BUFFER_GRANT_READ | driver.BUFFER_GRANT_WRITE) orelse return false;
        const desc = driver.AudioStreamOpen{
            .sample_format = format,
            .channels = channels,
            .rate = rate,
            .ring_buffer_id = @bitCast(self.ring_bid),
            .ring_borrow_id = @bitCast(self.ring_borrow),
            .ring_bytes = bytes,
        };
        self.desc_bid = driver.bufferAcquire(@sizeOf(driver.AudioStreamOpen)) orelse return false;
        const raw: [*]const u8 = @ptrCast(&desc);
        if (!driver.bufferWrite(self.desc_bid, raw[0..@sizeOf(driver.AudioStreamOpen)], 0)) return false;
        self.desc_borrow = driver.bufferBorrow(service, self.desc_bid, driver.BUFFER_GRANT_READ) orelse return false;
        return true;
    }

    fn send(self: *Stream, msg_type: i32, args: [4]i32) ?*co.Future {
        const loop = co.asyncEventLoop() orelse return null;
        self.request.init(null, null);
        self.request_type = msg_type;
        var request_id: i32 = 0;
        return self.request.send(loop, self.service, self.reply_endpoint, msg_type, args, &request_id);
    }

    /// AUDIO_IPC_OPEN_REQ with the prepared descriptor.
    pub fn openStart(self: *Stream) ?*co.Future {
        return self.send(op.AUDIO_IPC_OPEN_REQ, .{ self.desc_bid, 0, @sizeOf(driver.AudioStreamOpen), 0 });
    }

    pub fn startStart(self: *Stream) ?*co.Future {
        return self.send(op.AUDIO_IPC_START_REQ, .{ self.id, 0, 0, 0 });
    }

    pub fn stopStart(self: *Stream) ?*co.Future {
        return self.send(op.AUDIO_IPC_STOP_REQ, .{ self.id, 0, 0, 0 });
    }

    pub fn closeStart(self: *Stream) ?*co.Future {
        return self.send(op.AUDIO_IPC_CLOSE_REQ, .{ self.id, 0, 0, 0 });
    }

    /// AUDIO_IPC_SET_STREAM_VOLUME_REQ: this stream's own volume, 0..65536
    /// (Q16, 65536 = unity), applied before the master volume.
    pub fn setVolumeStart(self: *Stream, volume: u32) ?*co.Future {
        return self.send(op.AUDIO_IPC_SET_STREAM_VOLUME_REQ, .{ self.id, @bitCast(volume), 0, 0 });
    }

    /// AUDIO_IPC_POSITION_REQ; `result` then fills `played` and `latency`.
    pub fn positionStart(self: *Stream) ?*co.Future {
        return self.send(op.AUDIO_IPC_POSITION_REQ, .{ self.id, 0, 0, 0 });
    }

    /// The settled request's outcome: 0, or the packed WASMOS_ERR_AUDIO_* code
    /// (WASMOS_ERR_AUDIO_BAD_STATE for an answer of the wrong type). An OPEN
    /// answer also records the stream id and period bytes; a POSITION answer
    /// records `played` and `latency`.
    pub fn result(self: *Stream) i32 {
        const reply = self.request.reply();
        if (reply.type == op.AUDIO_IPC_ERROR) return if (reply.arg0 < 0) reply.arg0 else status.WASMOS_ERR_AUDIO_BAD_STATE;
        if (reply.type != op.AUDIO_IPC_RESP) return status.WASMOS_ERR_AUDIO_BAD_STATE;
        if (self.request_type == op.AUDIO_IPC_OPEN_REQ and self.id < 0) {
            self.id = reply.arg1;
            self.period_bytes = @bitCast(reply.arg2);
        } else if (self.request_type == op.AUDIO_IPC_POSITION_REQ) {
            self.played = @bitCast(reply.arg1);
            self.latency = @bitCast(reply.arg2);
        }
        return 0;
    }

    /// Ask the fill function for the frames that fit below the fill target
    /// (and in the ring). A stream with no fill function, or already at its
    /// target, renders nothing.
    pub fn render(self: *Stream) void {
        const fill = self.fill orelse return;
        const held = self.ring.used() / self.frame_bytes;
        if (held >= self.fill_target) return;
        var frames = self.fill_target - held;
        const room = self.ring.free() / self.frame_bytes;
        if (frames > room) frames = room;
        if (frames > 0) fill(self.fill_user, self, frames);
    }

    /// Copy whole frames of `bytes` into the ring; returns the bytes taken.
    pub fn write(self: *Stream, bytes: []const u8) usize {
        var room = self.ring.free();
        if (room > bytes.len) room = @intCast(bytes.len);
        room -= room % self.frame_bytes;
        if (room == 0) return 0;
        return self.ring.write(bytes[0..room]);
    }

    /// Bytes still queued in the ring: the service has not taken them yet.
    pub fn queued(self: *Stream) u32 {
        return self.ring.used();
    }

    pub fn free(self: *Stream) u32 {
        return self.ring.free();
    }

    /// A future that settles on the next AUDIO_IPC_SPACE for this stream.
    /// Re-check the ring after it is armed: space the service made before the
    /// arm has already been announced.
    pub fn spaceFuture(self: *Stream) *co.Future {
        self.space_future.init(&self.space_promise);
        self.space_armed = true;
        return &self.space_future;
    }

    /// AUDIO_IPC_SPACE handler body: settle the armed space future.
    pub fn onSpace(self: *Stream, msg: *const co.IpcMessage) void {
        if (msg.arg0 != self.id or msg.source != self.service or !self.space_armed) return;
        self.space_armed = false;
        _ = self.space_promise.resolve(0);
    }

    /// Release both buffers, which revokes the service's borrows and detaches
    /// its window on the ring.
    pub fn release(self: *Stream) void {
        if (self.desc_bid > 0) driver.bufferRelease(self.desc_bid);
        if (self.ring_bid > 0) driver.bufferRelease(self.ring_bid);
        self.desc_bid = -1;
        self.ring_bid = -1;
    }
};

/// A stream's fill function: write at most `frames` frames with
/// `Stream.write`. Fewer is allowed (the source has no more yet); a stream
/// left empty hears no further AUDIO_IPC_SPACE, so its producer calls
/// `Stream.render` again once it has data.
pub const FillFn = *const fn (user: ?*anyopaque, stream: *Stream, frames: u32) callconv(.c) void;

/// The AUDIO_IPC_SPACE handler of one event loop, rendering every stream
/// added to it. The loop has one handler per message type, so an app with
/// several streams on one loop adds them all to one Renderer.
pub const Renderer = struct {
    head: ?*Stream = null,

    /// Take over the loop's AUDIO_IPC_SPACE handler. 0, or
    /// WASMOS_ERR_LIBSYS_HANDLER_TABLE_FULL when the loop's handler table is full.
    pub fn register(self: *Renderer, loop: *co.EventLoop) i32 {
        return loop.register(op.AUDIO_IPC_SPACE, onSpaceMessage, self);
    }

    /// Render `stream` on its space announcements: `fill` is asked for the
    /// frames that keep at most `target_frames` frames queued. Add a stream
    /// after `Stream.prepare`, which clears it, and remove it before
    /// preparing it again.
    pub fn add(self: *Renderer, stream: *Stream, fill: FillFn, user: ?*anyopaque, target_frames: u32) void {
        self.remove(stream);
        stream.fill = fill;
        stream.fill_user = user;
        stream.fill_target = target_frames;
        stream.render_next = self.head;
        self.head = stream;
    }

    pub fn remove(self: *Renderer, stream: *Stream) void {
        var link: *?*Stream = &self.head;
        while (link.*) |s| {
            if (s == stream) {
                link.* = s.render_next;
                break;
            }
            link = &s.render_next;
        }
        stream.render_next = null;
        stream.fill = null;
    }

    /// Render the announced stream, then settle its armed space future.
    fn onSpaceMessage(user: ?*anyopaque, msg: *const co.IpcMessage) callconv(.c) void {
        const self: *Renderer = @ptrCast(@alignCast(user orelse return));
        var it = self.head;
        while (it) |s| : (it = s.render_next) {
            if (s.id != msg.arg0 or s.service != msg.source) continue;
            s.render();
            s.onSpace(msg);
            return;
        }
    }
};
