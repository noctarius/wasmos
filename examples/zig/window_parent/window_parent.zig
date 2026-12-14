//! window_parent — exercise GFX_IPC_SET_WINDOW_PARENT
//! (docs/architecture/20-graphics-framebuffer-and-compositor.md).
//!
//! Opens two windows of its own, A and B, and makes B transient for A: a
//! window cannot be its own parent, and A cannot then be made transient for B
//! (a cycle). While B is visible, focusing A gives the focus to B; hiding the
//! focused B gives the focus back to A. B cannot be made transient for a
//! window of another process that has not allowed it. Each step prints a `[test] window parent`
//! marker; the last is `[test] window parent done`, or a `failed` line naming
//! the step. Every request is a future awaited by one task; the focus events
//! are heard by a handler on the same loop.
const std = @import("std");
const wasmos = @import("wasmos.zig");
const co = @import("coroutine.zig");
const driver = @import("driver.zig");
const op = @import("wasmos_opcodes.zig");
const status = @import("wasmos_status.zig");

// Copies of gfx_ipc.h's event type and window flag (C macros and enums are
// not in the generated Zig constants).
const GFX_EVENT_FOCUS_GAINED: i32 = 1;
const GFX_WINDOW_FLAG_INVISIBLE: i32 = 1 << 2;

const State = enum {
    begin,
    found,
    a_created,
    b_created,
    self_refused,
    linked,
    cycle_refused,
    focus_child,
    child_focused,
    hidden,
    parent_focused,
    listed,
    foreign_refused,
};

var g_state: State = .begin;
var g_wait: ?*co.Future = null;
var g_request: co.IpcFuture = .{};
var g_gfx: i32 = -1;
/// Pulls the windows' events from the compositor (co.GfxEvents).
var g_events: co.GfxEvents = .{};
var g_a: i32 = 0;
var g_b: i32 = 0;
var g_list_index: i32 = 0;
var g_status: u8 = 0;

/// The window the last FOCUS_GAINED named, and the future the task parks on
/// until it arrives.
var g_focused: i32 = 0;
var g_focus_future: co.Future = .{};
var g_focus_promise: co.Promise = .{};
var g_focus_armed = false;

fn say(comptime fmt: []const u8, args: anytype) void {
    wasmos.stdlib.println(fmt, args) catch {};
}

fn fail(step: []const u8, code: i32) i32 {
    say("[test] window parent failed: {s} ({d})", .{ step, code });
    g_status = 1;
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

fn gfx(msg_type: i32, args: [4]i32, next: State) i32 {
    return send(g_gfx, msg_type, args, next);
}

/// The answer's status: 0, a packed GFX code, or INVAL for a stray type.
fn answer() i32 {
    const r = g_request.reply();
    if (r.type != op.GFX_IPC_RESP and r.type != op.GFX_IPC_ERROR) return status.WASMOS_INVAL;
    return r.arg0;
}

fn armFocus() void {
    g_focused = 0;
    g_focus_future.init(&g_focus_promise);
    g_focus_armed = true;
}

fn onEvent(user: ?*anyopaque, ev: *const co.GfxEvent) callconv(.c) void {
    _ = user;
    if (ev.event_type != GFX_EVENT_FOCUS_GAINED) return;
    g_focused = ev.arg1;
    if (g_focus_armed) {
        g_focus_armed = false;
        _ = g_focus_promise.resolve(0);
    }
}

fn task(user: ?*anyopaque, out: *usize) callconv(.c) i32 {
    _ = user;
    out.* = 0;
    if (g_wait) |f| {
        switch (f.awaitValue()) {
            .pending => return co.TaskResult.yielded,
            .invalid => return fail("await refused", status.WASMOS_INVAL),
            .failed => |s| return fail("request failed", s),
            .ready => {},
        }
        g_wait = null;
    }
    switch (g_state) {
        .begin => {
            const loop = co.asyncEventLoop() orelse return fail("no event loop", status.WASMOS_NOENT);
            if (g_events.init(loop, co.asyncReplyEndpoint(), onEvent, null) != 0) return fail("handler table full", status.WASMOS_FULL);
            return send(wasmos.startup.procEndpoint(), op.SVC_IPC_LOOKUP_REQ, driver.packName16("gfx"), .found);
        },
        .found => {
            const r = g_request.reply();
            if (r.type != op.SVC_IPC_LOOKUP_RESP or @as(u32, @bitCast(r.arg0)) == 0xFFFFFFFF) return fail("no gfx service", status.WASMOS_NOENT);
            g_gfx = r.arg0;
            const bound = g_events.bind(g_gfx);
            if (bound != 0) return fail("event buffer", bound);
            return gfx(op.GFX_IPC_CREATE_WINDOW, .{ 96, 64, 0, 0 }, .a_created);
        },
        .a_created => {
            if (answer() != 0) return fail("create A", answer());
            g_a = g_request.reply().arg1;
            return gfx(op.GFX_IPC_CREATE_WINDOW, .{ 48, 32, 0, 0 }, .b_created);
        },
        .b_created => {
            if (answer() != 0) return fail("create B", answer());
            g_b = g_request.reply().arg1;
            return gfx(op.GFX_IPC_SET_WINDOW_PARENT, .{ g_b, g_b, 0, 0 }, .self_refused);
        },
        .self_refused => {
            if (answer() != status.WASMOS_ERR_GFX_INVALID) return fail("B accepted itself as parent", answer());
            say("[test] window parent self refused", .{});
            return gfx(op.GFX_IPC_SET_WINDOW_PARENT, .{ g_b, g_a, 0, 0 }, .linked);
        },
        .linked => {
            if (answer() != 0) return fail("B transient for A", answer());
            say("[test] window parent linked", .{});
            return gfx(op.GFX_IPC_SET_WINDOW_PARENT, .{ g_a, g_b, 0, 0 }, .cycle_refused);
        },
        .cycle_refused => {
            if (answer() != status.WASMOS_ERR_GFX_INVALID) return fail("A accepted B as parent (a cycle)", answer());
            say("[test] window parent cycle refused", .{});
            armFocus();
            return gfx(op.GFX_IPC_FOCUS_WINDOW, .{ g_a, 0, 0, 0 }, .focus_child);
        },
        .focus_child => {
            if (answer() != 0) return fail("focus A", answer());
            g_wait = &g_focus_future;
            g_state = .child_focused;
            return co.TaskResult.yielded;
        },
        .child_focused => {
            if (g_focused != g_b) return fail("focusing A did not focus its child B", g_focused);
            say("[test] window parent child takes focus", .{});
            armFocus();
            return gfx(op.GFX_IPC_SET_WINDOW_FLAGS, .{ g_b, GFX_WINDOW_FLAG_INVISIBLE, 0, 0 }, .hidden);
        },
        .hidden => {
            if (answer() != 0) return fail("hide B", answer());
            g_wait = &g_focus_future;
            g_state = .parent_focused;
            return co.TaskResult.yielded;
        },
        .parent_focused => {
            if (g_focused != g_a) return fail("hiding the focused B did not focus A", g_focused);
            say("[test] window parent hidden child returns focus", .{});
            return gfx(op.GFX_IPC_LIST_WINDOWS, .{ 0, 0, 0, 0 }, .listed);
        },
        .listed => {
            // Look for a window of another process (the file chooser's is
            // always there).
            const r = g_request.reply();
            if (answer() != 0 or r.arg1 == 0) return fail("no window of another process", answer());
            if (r.arg1 != g_a and r.arg1 != g_b and r.arg2 != co.asyncReplyEndpoint()) {
                return gfx(op.GFX_IPC_SET_WINDOW_PARENT, .{ g_b, r.arg1, 0, 0 }, .foreign_refused);
            }
            g_list_index += 1;
            return gfx(op.GFX_IPC_LIST_WINDOWS, .{ g_list_index, 0, 0, 0 }, .listed);
        },
        .foreign_refused => {
            if (answer() != status.WASMOS_ERR_GFX_PERMISSION) return fail("B was made transient for a window of another process that never allowed it", answer());
            say("[test] window parent foreign refused", .{});
            say("[test] window parent done", .{});
            return co.TaskResult.complete;
        },
    }
}

pub fn main() u8 {
    const rc = co.runAsyncTask(task);
    if (rc < 0) g_status = 1;
    return g_status;
}
