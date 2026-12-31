//! filechooser_probe — a client of the system file chooser
//! (docs/architecture/20-graphics-framebuffer-and-compositor.md, "File
//! Chooser"), for tests/test_filechooser.py.
//!
//!     filechooser_probe file      a request it does not lend is refused, then
//!                                 one for a sound in /wasmos/system/sounds
//!     filechooser_probe folder    a directory, starting in /wasmos/system
//!     filechooser_probe withdraw  a request in /wasmos the test ends the probe
//!                                 during (run as a unit, killed with svc)
//!
//! Each step prints a `[test] filechooser` marker; the paths the user chose
//! print as `[test] filechooser chose <path>`. The test answers the dialog by
//! typing into it. Every request is a future awaited by one task.
const std = @import("std");
const wasmos = @import("wasmos.zig");
const co = @import("coroutine.zig");
const driver = @import("driver.zig");
const fc = @import("filechooser.zig");
const op = @import("wasmos_opcodes.zig");
const status = @import("wasmos_status.zig");

const Mode = enum { file, folder, withdraw };
const State = enum { begin, found, refused, answered };

var g_mode: Mode = .file;
var g_state: State = .begin;
var g_wait: ?*co.Future = null;
var g_request: co.IpcFuture = .{};
var g_service: i32 = -1;
var g_call: fc.Request = .{};
var g_bare: i32 = -1;
var g_paths: [512]u8 = undefined;
var g_status: u8 = 0;

fn say(comptime fmt: []const u8, args: anytype) void {
    wasmos.stdlib.println(fmt, args) catch {};
}

fn fail(step: []const u8, code: i32) i32 {
    say("[test] filechooser failed: {s} ({d})", .{ step, code });
    g_status = 1;
    g_call.release();
    return co.TaskResult.complete;
}

fn send(dest: i32, msg_type: i32, args: [4]i32, next: State) i32 {
    const loop = co.asyncEventLoop() orelse return fail("no event loop", status.WASMOS_NOENT);
    g_request.init(null, null);
    var request_id: i32 = 0;
    g_wait = g_request.send(loop, dest, co.asyncReplyEndpoint(), msg_type, args, &request_id) orelse
        return fail("request could not be sent", status.WASMOS_AGAIN);
    g_state = next;
    return co.TaskResult.yielded;
}

/// The dialog request of this mode.
fn ask() i32 {
    const ok = switch (g_mode) {
        .file => g_call.prepare(g_service, "Probe: a sound", ".ogg;.mp3", "/wasmos/system/sounds", 0, 0, 256),
        .folder => g_call.prepare(g_service, "Probe: a folder", "", "/wasmos/system", fc.FLAG_DIRECTORY, 0, 256),
        .withdraw => g_call.prepare(g_service, "Probe: withdrawn", "", "/wasmos", 0, 0, 256),
    };
    if (!ok) return fail("cannot prepare the request", status.WASMOS_NOMEM);
    say("[test] filechooser asked", .{});
    return send(g_service, op.FILECHOOSER_IPC_OPEN_REQ, g_call.args(), .answered);
}

fn task(user: ?*anyopaque, out: *usize) callconv(.c) i32 {
    _ = user;
    out.* = 0;
    if (g_wait) |f| {
        switch (f.awaitValue()) {
            .pending => return co.TaskResult.yielded,
            .invalid => return fail("await refused", status.WASMOS_INVAL),
            // An ERROR answer settles the future too; its code is read below.
            .failed, .ready => {},
        }
        g_wait = null;
    }
    switch (g_state) {
        .begin => return send(wasmos.startup.procEndpoint(), op.SVC_IPC_LOOKUP_REQ, driver.packName16(driver.FILECHOOSER_NAME), .found),
        .found => {
            const r = g_request.reply();
            if (r.type != op.SVC_IPC_LOOKUP_RESP or @as(u32, @bitCast(r.arg0)) == 0xFFFFFFFF) return fail("no filechooser service", status.WASMOS_NOENT);
            g_service = r.arg0;
            if (g_mode != .file) return ask();
            // A buffer the service was never lent: the request is refused.
            g_bare = driver.bufferAcquire(64) orelse return fail("cannot acquire", status.WASMOS_NOMEM);
            return send(g_service, op.FILECHOOSER_IPC_OPEN_REQ, .{ g_bare, 0, 64, 0 }, .refused);
        },
        .refused => {
            driver.bufferRelease(g_bare);
            const r = g_request.reply();
            if (r.type != op.FILECHOOSER_IPC_ERROR or r.arg0 != status.WASMOS_ERR_FILECHOOSER_BAD_REQUEST)
                return fail("an unlent request was not refused BAD_REQUEST", r.arg0);
            say("[test] filechooser bad request refused", .{});
            return ask();
        },
        .answered => {
            const r = g_request.reply();
            switch (g_call.result(r.type, r.arg0, r.arg2, g_paths[0..])) {
                .err => |code| return fail("the dialog answered", code),
                .paths => |list| {
                    var it = fc.Paths{ .list = list };
                    while (it.next()) |p| say("[test] filechooser chose {s}", .{p});
                },
            }
            g_call.release();
            say("[test] filechooser done", .{});
            return co.TaskResult.complete;
        },
    }
}

pub fn main() u8 {
    const args = wasmos.cliArgs();
    for (args) |a| {
        if (std.mem.eql(u8, a, "folder")) g_mode = .folder;
        if (std.mem.eql(u8, a, "withdraw")) g_mode = .withdraw;
    }
    const rc = co.runAsyncTask(task);
    if (rc < 0) g_status = 1;
    return g_status;
}
