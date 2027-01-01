//! system_modal — exercise GFX_WINDOW_FLAG_SYSTEM_MODAL
//! (docs/architecture/20-graphics-framebuffer-and-compositor.md).
//!
//! Packed twice from this source: `system_modal` holds system.control and
//! `system_modal_unprivileged` does not (examples/zig/BUILD.py).
//!
//! With system.control: opens window A and focuses it, then window M with a
//! visible transient window C, and makes M system-modal. M itself takes the
//! focus (C, which is neither painted nor hit under the modal state, does
//! not); focusing A is refused BUSY, and so is a second modal window. Clearing the flag gives the focus back to A.
//! Then M is made modal again and the process ends with it up, which must
//! lift it as well (the compositor logs "[gfx] system modal lifted").
//!
//! Without (argument `refused`): opens a window, which can be focused (no
//! modal window left behind), and making it modal is refused PERMISSION.
//!
//! With argument `hold`: stops once M is modal and keeps it up until the
//! process is killed, for looking at the screen beneath it.
//!
//! With argument `pair`: once M is modal, starts
//! `system_modal_unprivileged outside` itself and waits for it to exit
//! (PROC_IPC_SPAWN_PATH, PROC_IPC_WAIT), then ends with M still up.
//!
//! Without system.control and argument `outside`, while another process holds
//! a modal window: opens a window, and focusing it is refused BUSY -- the
//! modal window is no less in charge of a process that did not raise it.
//!
//! Each step prints a `[test] system modal` marker; the last is
//! `[test] system modal done`, or a `failed` line naming the step.
const std = @import("std");
const wasmos = @import("wasmos.zig");
const co = @import("coroutine.zig");
const driver = @import("driver.zig");
const op = @import("wasmos_opcodes.zig");
const status = @import("wasmos_status.zig");
const imports = @import("wasmos_imports.zig");

// Copies of gfx_ipc.h's event type and window flag (C macros and enums are
// not in the generated Zig constants).
const GFX_EVENT_FOCUS_GAINED: i32 = 1;
const GFX_WINDOW_FLAG_SYSTEM_MODAL: i32 = 1 << 7;

const State = enum {
    begin,
    found,
    a_created,
    a_focus_sent,
    a_focused,
    m_created,
    c_created,
    c_linked,
    modal_set,
    modal_focused,
    a_refused,
    second_refused,
    lift_sent,
    a_refocused,
    left_up,
    // unprivileged
    w_created,
    w_focused,
    w_refused,
    o_created,
    o_refused,
    // pair
    partner_spawned,
    partner_exited,
};

var g_state: State = .begin;
var g_wait: ?*co.Future = null;
var g_request: co.IpcFuture = .{};
var g_gfx: i32 = -1;
/// Pulls the windows' events from the compositor (co.GfxEvents).
var g_events: co.GfxEvents = .{};
var g_a: i32 = 0;
var g_m: i32 = 0;
var g_c: i32 = 0;
var g_refused_mode = false;
var g_hold = false;
var g_pair = false;
var g_outside_mode = false;
var g_partner_buffer: i32 = -1;

const PARTNER_PATH = "/examples/probes/system_modal_unprivileged.wap";
const PARTNER_ARGS = "outside\x00";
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
    say("[test] system modal failed: {s} ({d})", .{ step, code });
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

/// Park the task until the next FOCUS_GAINED, then continue at `next`.
fn awaitFocus(next: State) i32 {
    g_wait = &g_focus_future;
    g_state = next;
    return co.TaskResult.yielded;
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
            const next: State = if (g_outside_mode) .o_created else if (g_refused_mode) .w_created else .a_created;
            return gfx(op.GFX_IPC_CREATE_WINDOW, .{ 96, 64, 0, 0 }, next);
        },
        // ---- with system.control
        .a_created => {
            if (answer() != 0) return fail("create A", answer());
            g_a = g_request.reply().arg1;
            armFocus();
            return gfx(op.GFX_IPC_FOCUS_WINDOW, .{ g_a, 0, 0, 0 }, .a_focus_sent);
        },
        .a_focus_sent => {
            if (answer() != 0) return fail("focus A", answer());
            return awaitFocus(.a_focused);
        },
        .a_focused => {
            if (g_focused != g_a) return fail("A did not take the focus", g_focused);
            return gfx(op.GFX_IPC_CREATE_WINDOW, .{ 160, 80, 0, 0 }, .m_created);
        },
        .m_created => {
            if (answer() != 0) return fail("create M", answer());
            g_m = g_request.reply().arg1;
            return gfx(op.GFX_IPC_CREATE_WINDOW, .{ 48, 32, 0, 0 }, .c_created);
        },
        .c_created => {
            if (answer() != 0) return fail("create C", answer());
            g_c = g_request.reply().arg1;
            return gfx(op.GFX_IPC_SET_WINDOW_PARENT, .{ g_c, g_m, 0, 0 }, .c_linked);
        },
        .c_linked => {
            if (answer() != 0) return fail("C transient for M", answer());
            armFocus();
            return gfx(op.GFX_IPC_SET_WINDOW_FLAGS, .{ g_m, GFX_WINDOW_FLAG_SYSTEM_MODAL, 0, 0 }, .modal_set);
        },
        .modal_set => {
            if (answer() != 0) return fail("make M system-modal", answer());
            return awaitFocus(.modal_focused);
        },
        .modal_focused => {
            if (g_focused != g_m) return fail("the modal window did not take the focus", g_focused);
            say("[test] system modal takes focus", .{});
            if (g_pair) {
                // The path, its NUL, then the argument list, in a buffer this
                // process owns (PROC_IPC_SPAWN_PATH, abi/opcodes.yaml).
                say("[test] system modal holding", .{});
                const total: i32 = PARTNER_PATH.len + 1 + PARTNER_ARGS.len;
                g_partner_buffer = imports.xfer_buffer_acquire(total);
                if (g_partner_buffer <= 0) return fail("stage the partner's path", g_partner_buffer);
                var staged: [PARTNER_PATH.len + 1 + PARTNER_ARGS.len]u8 = undefined;
                @memcpy(staged[0..PARTNER_PATH.len], PARTNER_PATH);
                staged[PARTNER_PATH.len] = 0;
                @memcpy(staged[PARTNER_PATH.len + 1 ..], PARTNER_ARGS);
                const wrc = imports.xfer_buffer_write(g_partner_buffer, @intCast(@intFromPtr(&staged)), total, 0);
                if (wrc != 0) return fail("write the partner's path", wrc);
                const packed_path: i32 = @bitCast((@as(u32, @bitCast(g_partner_buffer)) << 12) | @as(u32, PARTNER_PATH.len));
                return send(wasmos.startup.procEndpoint(), op.PROC_IPC_SPAWN_PATH, .{ 0, packed_path, PARTNER_ARGS.len, 0 }, .partner_spawned);
            }
            if (g_hold) {
                say("[test] system modal holding", .{});
                // Never resolved: the task parks until the process is killed.
                armFocus();
                g_focus_armed = false;
                return awaitFocus(.modal_focused);
            }
            return gfx(op.GFX_IPC_FOCUS_WINDOW, .{ g_a, 0, 0, 0 }, .a_refused);
        },
        .a_refused => {
            if (answer() != status.WASMOS_ERR_GFX_BUSY) return fail("A was focused under the modal window", answer());
            say("[test] system modal holds focus", .{});
            return gfx(op.GFX_IPC_SET_WINDOW_FLAGS, .{ g_a, GFX_WINDOW_FLAG_SYSTEM_MODAL, 0, 0 }, .second_refused);
        },
        .second_refused => {
            if (answer() != status.WASMOS_ERR_GFX_BUSY) return fail("a second modal window was allowed", answer());
            say("[test] system modal is alone", .{});
            armFocus();
            return gfx(op.GFX_IPC_SET_WINDOW_FLAGS, .{ g_m, 0, 0, 0 }, .lift_sent);
        },
        .lift_sent => {
            if (answer() != 0) return fail("clear the modal flag", answer());
            return awaitFocus(.a_refocused);
        },
        .a_refocused => {
            if (g_focused != g_a) return fail("the focus did not return to A", g_focused);
            say("[test] system modal lifted", .{});
            return gfx(op.GFX_IPC_SET_WINDOW_FLAGS, .{ g_m, GFX_WINDOW_FLAG_SYSTEM_MODAL, 0, 0 }, .left_up);
        },
        .left_up => {
            if (answer() != 0) return fail("make M system-modal again", answer());
            // Ending now, with M up: the compositor must lift it.
            say("[test] system modal done", .{});
            return co.TaskResult.complete;
        },
        // ---- pair: the partner runs while M is modal
        .partner_spawned => {
            _ = imports.xfer_buffer_release(g_partner_buffer);
            const r = g_request.reply();
            if (r.type != op.PROC_IPC_RESP or r.arg0 <= 0) return fail("start the partner", r.arg1);
            return send(wasmos.startup.procEndpoint(), op.PROC_IPC_WAIT, .{ r.arg0, 0, 0, 0 }, .partner_exited);
        },
        .partner_exited => {
            const r = g_request.reply();
            if (r.type != op.PROC_IPC_RESP or r.arg1 != 0) return fail("the partner failed", r.arg1);
            // Ending now, with M up: the compositor must lift it.
            say("[test] system modal done", .{});
            return co.TaskResult.complete;
        },
        // ---- without system.control
        .w_created => {
            if (answer() != 0) return fail("create window", answer());
            g_a = g_request.reply().arg1;
            return gfx(op.GFX_IPC_FOCUS_WINDOW, .{ g_a, 0, 0, 0 }, .w_focused);
        },
        .w_focused => {
            if (answer() != 0) return fail("a window could not be focused: a modal window was left behind", answer());
            return gfx(op.GFX_IPC_SET_WINDOW_FLAGS, .{ g_a, GFX_WINDOW_FLAG_SYSTEM_MODAL, 0, 0 }, .w_refused);
        },
        // ---- while another process holds a modal window
        .o_created => {
            if (answer() != 0) return fail("create window", answer());
            g_a = g_request.reply().arg1;
            return gfx(op.GFX_IPC_FOCUS_WINDOW, .{ g_a, 0, 0, 0 }, .o_refused);
        },
        .o_refused => {
            if (answer() != status.WASMOS_ERR_GFX_BUSY) return fail("another process's window was focused under a modal window", answer());
            say("[test] system modal outside refused", .{});
            say("[test] system modal done", .{});
            return co.TaskResult.complete;
        },
        .w_refused => {
            if (answer() != status.WASMOS_ERR_GFX_PERMISSION) return fail("system-modal granted without system.control", answer());
            say("[test] system modal refused", .{});
            say("[test] system modal done", .{});
            return co.TaskResult.complete;
        },
    }
}

pub fn main() u8 {
    const args = wasmos.cliArgs();
    for (args) |a| {
        if (std.mem.eql(u8, a, "refused")) g_refused_mode = true;
        if (std.mem.eql(u8, a, "outside")) g_outside_mode = true;
        if (std.mem.eql(u8, a, "hold")) g_hold = true;
        if (std.mem.eql(u8, a, "pair")) g_pair = true;
    }
    const rc = co.runAsyncTask(task);
    if (rc < 0) g_status = 1;
    return g_status;
}
