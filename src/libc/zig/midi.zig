//! midi.zig — client side of the `midi` protocol
//! (docs/architecture/39-audio.md, "Music"): find the midi service, hand it a
//! Standard MIDI File and control the song.
//!
//! Every request is asynchronous: a `*Start` call returns the future of its
//! reply, and the caller awaits it in its own task, then takes the outcome
//! with `result`. The futures match replies by request id, so the reply
//! endpoint must be the caller's own (an app's private reply endpoint, never a
//! service endpoint that also takes requests).
//!
//! OPEN lends the service a transfer buffer this client owns, holding the
//! file; the service copies it before answering, and `result` gives the buffer
//! back. The service announces a song that played out with MIDI_IPC_END;
//! `onEnd` (registered on the caller's event loop) settles `endFuture`.
const std = @import("std");
const driver = @import("driver.zig");
const co = @import("coroutine.zig");
const op = @import("wasmos_opcodes.zig");
const status = @import("wasmos_status.zig");

/// Finding the midi service: the class lookup as a request on the caller's
/// loop, never a blocking call.
pub const Lookup = struct {
    request: co.IpcFuture = .{},
    bid: i32 = -1,

    /// Ask the process manager for the "midi" class; null when the request
    /// could not be sent.
    pub fn start(self: *Lookup, proc_endpoint: i32, reply_endpoint: i32) ?*co.Future {
        const loop = co.asyncEventLoop() orelse return null;
        var name: [16]u8 = @splat(0);
        @memcpy(name[0..driver.MIDI_CLASS.len], driver.MIDI_CLASS);
        self.bid = driver.bufferAcquire(@max(name.len, @sizeOf(driver.ClassEntry))) orelse return null;
        if (!driver.bufferWrite(self.bid, name[0..], 0)) return null;
        self.request.init(null, null);
        var request_id: i32 = 0;
        return self.request.send(loop, proc_endpoint, reply_endpoint, op.SVC_IPC_LOOKUP_CLASS_REQ, .{ self.bid, 1, 0, 0 }, &request_id);
    }

    /// The service's endpoint from the settled lookup, or null when no "midi"
    /// service is registered. Releases the lookup's buffer.
    pub fn result(self: *Lookup) ?i32 {
        defer self.release();
        const reply = self.request.reply();
        if (reply.type != op.SVC_IPC_LOOKUP_CLASS_RESP or reply.arg0 < 1) return null;
        var entry: driver.ClassEntry = undefined;
        if (!driver.bufferRead(self.bid, &entry, 0)) return null;
        return @bitCast(entry.endpoint);
    }

    pub fn release(self: *Lookup) void {
        if (self.bid > 0) driver.bufferRelease(self.bid);
        self.bid = -1;
    }
};

pub const Song = struct {
    service: i32 = -1,
    reply_endpoint: i32 = -1,
    /// The song id the service named in its OPEN answer.
    id: i32 = -1,
    file_bid: i32 = -1,
    request: co.IpcFuture = .{},
    request_type: i32 = 0,
    end_future: co.Future = .{},
    end_promise: co.Promise = .{},
    end_armed: bool = false,
    /// From the last POSITION answer: where the song stands and its length,
    /// in milliseconds.
    position_ms: u32 = 0,
    length_ms: u32 = 0,

    fn send(self: *Song, msg_type: i32, args: [4]i32) ?*co.Future {
        const loop = co.asyncEventLoop() orelse return null;
        self.request.init(null, null);
        self.request_type = msg_type;
        var request_id: i32 = 0;
        return self.request.send(loop, self.service, self.reply_endpoint, msg_type, args, &request_id);
    }

    /// MIDI_IPC_OPEN_REQ: lend the service a buffer holding `file`. Null when
    /// the buffer could not be acquired, filled or lent.
    pub fn openStart(self: *Song, service: i32, reply_endpoint: i32, file: []const u8) ?*co.Future {
        self.* = .{ .service = service, .reply_endpoint = reply_endpoint };
        self.file_bid = driver.bufferAcquire(file.len) orelse return null;
        if (!driver.bufferWrite(self.file_bid, file, 0) or
            driver.bufferBorrow(service, self.file_bid, driver.BUFFER_GRANT_READ) == null)
        {
            self.release();
            return null;
        }
        return self.send(op.MIDI_IPC_OPEN_REQ, .{ self.file_bid, 0, @intCast(file.len), 0 });
    }

    pub fn playStart(self: *Song) ?*co.Future {
        return self.send(op.MIDI_IPC_PLAY_REQ, .{ self.id, 0, 0, 0 });
    }

    pub fn stopStart(self: *Song) ?*co.Future {
        return self.send(op.MIDI_IPC_STOP_REQ, .{ self.id, 0, 0, 0 });
    }

    pub fn pauseStart(self: *Song) ?*co.Future {
        return self.send(op.MIDI_IPC_PAUSE_REQ, .{ self.id, 0, 0, 0 });
    }

    pub fn resumeStart(self: *Song) ?*co.Future {
        return self.send(op.MIDI_IPC_RESUME_REQ, .{ self.id, 0, 0, 0 });
    }

    pub fn loopStart(self: *Song, loop: bool) ?*co.Future {
        return self.send(op.MIDI_IPC_LOOP_REQ, .{ self.id, @intFromBool(loop), 0, 0 });
    }

    /// The song's volume, 0..65536 (Q16, 65536 = unity).
    pub fn volumeStart(self: *Song, volume: u32) ?*co.Future {
        return self.send(op.MIDI_IPC_VOLUME_REQ, .{ self.id, @bitCast(volume), 0, 0 });
    }

    /// MIDI_IPC_SEEK_REQ: continue at `ms` milliseconds from the start.
    pub fn seekStart(self: *Song, ms: u32) ?*co.Future {
        return self.send(op.MIDI_IPC_SEEK_REQ, .{ self.id, @intCast(@min(ms, @as(u32, std.math.maxInt(i32)))), 0, 0 });
    }

    /// MIDI_IPC_POSITION_REQ; `result` then fills `position_ms` and `length_ms`.
    pub fn positionStart(self: *Song) ?*co.Future {
        return self.send(op.MIDI_IPC_POSITION_REQ, .{ self.id, 0, 0, 0 });
    }

    pub fn closeStart(self: *Song) ?*co.Future {
        return self.send(op.MIDI_IPC_CLOSE_REQ, .{ self.id, 0, 0, 0 });
    }

    /// The settled request's outcome: 0, or the packed WASMOS_ERR_MIDI_* code
    /// (WASMOS_ERR_MIDI_BAD_STATE for an answer of the wrong type). An OPEN
    /// answer records the song id and gives the file buffer back; a POSITION
    /// answer records `position_ms` and `length_ms`.
    pub fn result(self: *Song) i32 {
        const reply = self.request.reply();
        if (self.request_type == op.MIDI_IPC_OPEN_REQ) self.release();
        if (reply.type == op.MIDI_IPC_ERROR) return if (reply.arg0 < 0) reply.arg0 else status.WASMOS_ERR_MIDI_BAD_STATE;
        if (reply.type != op.MIDI_IPC_RESP) return status.WASMOS_ERR_MIDI_BAD_STATE;
        if (self.request_type == op.MIDI_IPC_OPEN_REQ) self.id = reply.arg1;
        if (self.request_type == op.MIDI_IPC_POSITION_REQ) {
            self.position_ms = @bitCast(reply.arg1);
            self.length_ms = @bitCast(reply.arg2);
        }
        return 0;
    }

    /// A future that settles on the next MIDI_IPC_END for this song.
    pub fn endFuture(self: *Song) *co.Future {
        self.end_future.init(&self.end_promise);
        self.end_armed = true;
        return &self.end_future;
    }

    /// MIDI_IPC_END handler body: settle the armed end future.
    pub fn onEnd(self: *Song, msg: *const co.IpcMessage) void {
        if (msg.arg0 != self.id or msg.source != self.service or !self.end_armed) return;
        self.end_armed = false;
        _ = self.end_promise.resolve(0);
    }

    /// Give the file buffer back (the service holds nothing of it once OPEN
    /// is answered).
    pub fn release(self: *Song) void {
        if (self.file_bid > 0) driver.bufferRelease(self.file_bid);
        self.file_bid = -1;
    }
};
