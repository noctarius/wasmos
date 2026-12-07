//! Zig binding tests for the libsys event loop (src/libc/zig/coroutine.zig,
//! `EventLoop`), run against the real C loop (src/libsys/wasm/ipc_future_wasm.c)
//! over a scripted transport (tests/unit/stubs_wasm_loop_ipc.c).
//!
//! `EventLoop` re-declares the C loop as an `extern struct` and passes it to
//! the C calls by pointer, so a binding whose layout or call signature drifted
//! shows up here as a handler that never runs or a garbled value: a handler
//! registered from Zig hears its message type, an intent sent from Zig carries
//! its arguments and resolves on the reply with its request id, and a
//! cancelled intent's reply reaches no callback.
//!
//! Regression: #413 -- EventLoop.init linked wasmos_sys_event_loop_init, which
//! libsys defines only as a static inline, so the first Zig program to call it
//! failed to link (undefined symbol); the export is
//! wasmos_sys_wasm_event_loop_init. Its intent/handler tables were [64]u32
//! blobs sized for wasm32's 4-byte pointers, so on a 64-bit target the C loop
//! wrote past the Zig struct and the first call crashed.
const std = @import("std");
const coroutine = @import("coroutine");

extern fn stub_ipc_queue(msg_type: i32, request_id: i32, arg0: i32) void;
extern fn stub_ipc_sent_type() i32;
extern fn stub_ipc_sent_request_id() i32;
extern fn stub_ipc_sent_arg(i: i32) i32;

const Probe = struct {
    handled: i32 = 0,
    resolved: i32 = 0,
};

fn onMessage(user: ?*anyopaque, msg: *const coroutine.IpcMessage) callconv(.c) void {
    const p: *Probe = @ptrCast(@alignCast(user.?));
    p.handled = msg.arg0;
}

fn onResolve(user: ?*anyopaque, msg: *const coroutine.IpcMessage) callconv(.c) void {
    const p: *Probe = @ptrCast(@alignCast(user.?));
    p.resolved = msg.arg0;
}

test "a handler registered from Zig hears its message type" {
    var loop: coroutine.EventLoop = .{};
    var probe: Probe = .{};
    loop.init(55, 900);
    try std.testing.expectEqual(@as(i32, 0), loop.register(0x7A1, onMessage, &probe));
    stub_ipc_queue(0x7A1, 0, 11);
    try std.testing.expectEqual(@as(i32, 1), loop.drain(1));
    try std.testing.expectEqual(@as(i32, 11), probe.handled);
}

test "an intent sent from Zig resolves on its reply" {
    var loop: coroutine.EventLoop = .{};
    var probe: Probe = .{};
    var request_id: i32 = 0;
    loop.init(55, 900);
    try std.testing.expectEqual(@as(i32, 0), loop.intentSend(44, 55, 0x123, .{ 1, 2, 3, 4 }, onResolve, &probe, &request_id));
    try std.testing.expectEqual(@as(i32, 900), request_id);
    try std.testing.expectEqual(@as(i32, 0x123), stub_ipc_sent_type());
    try std.testing.expectEqual(@as(i32, 900), stub_ipc_sent_request_id());
    try std.testing.expectEqual(@as(i32, 4), stub_ipc_sent_arg(3));
    stub_ipc_queue(0x280, request_id, 22);
    try std.testing.expectEqual(@as(i32, 1), loop.drain(1));
    try std.testing.expectEqual(@as(i32, 22), probe.resolved);
}

test "a cancelled intent's reply reaches no callback" {
    var loop: coroutine.EventLoop = .{};
    var probe: Probe = .{};
    var request_id: i32 = 0;
    loop.init(55, 900);
    try std.testing.expectEqual(@as(i32, 0), loop.intentSend(44, 55, 0x123, .{ 0, 0, 0, 0 }, onResolve, &probe, &request_id));
    loop.intentCancel(request_id);
    stub_ipc_queue(0x280, request_id, 33);
    _ = loop.drain(1);
    try std.testing.expectEqual(@as(i32, 0), probe.resolved);
}
