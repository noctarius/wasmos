//! Zig binding tests for libui (src/libui/zig/libui.zig) over the real C shim
//! (src/libui/zig/libui_shim.c, libui compiled in) and the real libsys event
//! loop, with a scripted transport (stubs_wasm_loop_ipc.c, stubs_libui_zig.c).
//!
//! The binding re-declares libui's callback types and ui_rect_t in Zig and
//! hands the window's loop out as a coroutine.zig EventLoop, so a drifted
//! declaration shows up here as a callback that never runs or a garbled
//! value: an opened window answers on its own endpoint, a canvas's paint
//! callback receives its bounds and clip by value and its key callback the
//! packed key and its flags, blit copies both pixel layouts in the order the
//! binding names them, focus goes only to a kind that takes keys, faces are one per
//! (font, size), a handler registered on the window's loop from Zig hears its
//! message when the window is pumped, as does the app's hangup hook, a watched
//! service's bind reaches the app with its endpoint, and an app's close
//! request is seen as one.
//!
//! The open never completes (the service watches never report), so nothing
//! here draws; drawing is covered by tests/unit/test_libui_window.c.
const std = @import("std");
const libui = @import("libui");

extern fn libui_shim_arena_reset() void;
extern fn libui_shim_canvas_paint(ctx: *anyopaque, id: i32, bounds: libui.Rect, clip: libui.Rect) void;
extern fn libui_shim_canvas_key(ctx: *anyopaque, id: i32, key: u32, flags: u32) void;
extern fn libui_shim_slider_key(ctx: *anyopaque, id: i32, key: u32) void;
extern fn libui_shim_map_surface(ctx: *anyopaque, pixels: ?[*]u32, width: i32, height: i32) void;
extern fn stub_ipc_queue(msg_type: i32, request_id: i32, arg0: i32) void;
extern fn stub_ui_endpoint() i32;
extern fn stub_hangup_type() i32;
extern fn stub_svc_watched_name() [*:0]const u8;
extern fn stub_svc_bind(endpoint: i32) void;

const Seen = struct {
    painted: i32 = 0,
    bounds: libui.Rect = .{ .x = 0, .y = 0, .w = 0, .h = 0 },
    clip: libui.Rect = .{ .x = 0, .y = 0, .w = 0, .h = 0 },
    key: u32 = 0,
    key_flags: u32 = 0,
    key_id: i32 = 0,
    message: i32 = 0,
    bound: i32 = 0,
};

var g_hangup_endpoint: i32 = 0;

fn onPaint(ctx: *anyopaque, id: i32, bounds: libui.Rect, clip: libui.Rect, user: ?*anyopaque) callconv(.c) void {
    _ = ctx;
    _ = id;
    const s: *Seen = @ptrCast(@alignCast(user.?));
    s.painted += 1;
    s.bounds = bounds;
    s.clip = clip;
}

fn onKey(ctx: *anyopaque, id: i32, key: u32, flags: u32, user: ?*anyopaque) callconv(.c) void {
    _ = ctx;
    const s: *Seen = @ptrCast(@alignCast(user.?));
    s.key = key;
    s.key_flags = flags;
    s.key_id = id;
}

fn onMessage(user: ?*anyopaque, msg: *const libui.IpcMessage) callconv(.c) void {
    const s: *Seen = @ptrCast(@alignCast(user.?));
    s.message = msg.arg0;
}

fn onBound(user: ?*anyopaque, watch: *anyopaque, endpoint: i32) callconv(.c) void {
    _ = watch;
    const s: *Seen = @ptrCast(@alignCast(user.?));
    s.bound = endpoint;
}

fn onHangup(ctx: *anyopaque, msg: *const libui.IpcMessage) callconv(.c) void {
    _ = ctx;
    g_hangup_endpoint = msg.arg0;
}

const SliderSeen = struct { id: i32 = 0, value: i32 = -1, final: i32 = -1 };

fn onSlider(ctx: *anyopaque, id: i32, value: i32, final: i32, user: ?*anyopaque) callconv(.c) void {
    _ = ctx;
    const s: *SliderSeen = @ptrCast(@alignCast(user.?));
    s.* = .{ .id = id, .value = value, .final = final };
}

fn openWindow() !libui.Context {
    libui_shim_arena_reset();
    return libui.Context.open(5, 320, 200, null, null);
}

test "an opened window has a root and answers on its own endpoint" {
    var ui = try openWindow();
    defer ui.deinit();
    try std.testing.expect(ui.rootId() > 0);
    try std.testing.expectEqual(stub_ui_endpoint(), ui.eventEndpoint());
    try std.testing.expect(!ui.closeRequested());
}

test "a canvas paints with its bounds and the clip narrowed to them" {
    var ui = try openWindow();
    defer ui.deinit();
    var seen: Seen = .{};
    const canvas = try ui.createCanvas();
    try std.testing.expect(ui.setCanvas(canvas, onPaint, onKey, &seen));
    libui_shim_canvas_paint(ui.handle, canvas, .{ .x = 10, .y = 20, .w = 100, .h = 50 }, .{ .x = 0, .y = 30, .w = 400, .h = 400 });
    try std.testing.expectEqual(@as(i32, 1), seen.painted);
    try std.testing.expectEqual(libui.Rect{ .x = 10, .y = 20, .w = 100, .h = 50 }, seen.bounds);
    try std.testing.expectEqual(libui.Rect{ .x = 10, .y = 30, .w = 100, .h = 40 }, seen.clip);
}

test "a canvas's key callback gets the key code and its flags" {
    var ui = try openWindow();
    defer ui.deinit();
    var seen: Seen = .{};
    const canvas = try ui.createCanvas();
    try std.testing.expect(ui.setCanvas(canvas, null, onKey, &seen));
    libui_shim_canvas_key(ui.handle, canvas, 0x2E00_0063, libui.KeyFlag.down | libui.KeyFlag.ctrl);
    try std.testing.expectEqual(canvas, seen.key_id);
    try std.testing.expectEqual(@as(u32, 'c'), libui.keyChar(seen.key));
    try std.testing.expectEqual(@as(u32, 0x2E), libui.keyScancode(seen.key));
    try std.testing.expect((seen.key_flags & libui.KeyFlag.ctrl) != 0);
    // A code point above U+00FF (AltGr+E on a German keyboard) is whole.
    libui_shim_canvas_key(ui.handle, canvas, 0x1200_20AC, libui.KeyFlag.down | libui.KeyFlag.altgr);
    try std.testing.expectEqual(@as(u32, 0x20AC), libui.keyChar(seen.key));
    try std.testing.expectEqual(@as(u32, 0x12), libui.keyScancode(seen.key));
}

test "a slider keeps its range and value and reports a key with its id" {
    var ui = try openWindow();
    defer ui.deinit();
    var seen: SliderSeen = .{};
    const slider = try ui.createSlider();
    try std.testing.expect(ui.sliderSetRange(slider, 1000, 100));
    try std.testing.expect(ui.setSliderAction(slider, onSlider, &seen));
    try std.testing.expect(ui.sliderSetValue(slider, 2000));
    try std.testing.expectEqual(@as(i32, 1000), ui.sliderValue(slider));
    try std.testing.expectEqual(@as(i32, -1), seen.value);
    // Left (set-1 0x4B) steps down by the step.
    libui_shim_slider_key(ui.handle, slider, 0x4B00_0000);
    try std.testing.expectEqual(SliderSeen{ .id = slider, .value = 900, .final = 1 }, seen);
    const label = try ui.createLabel();
    try std.testing.expect(!ui.sliderSetRange(label, 10, 0));
    try std.testing.expect(!ui.setSliderAction(label, onSlider, &seen));
}

test "a list view appends, replaces and selects rows from code" {
    var ui = try openWindow();
    defer ui.deinit();
    const list = try ui.createListView();
    try std.testing.expect(ui.listStyleModern(list, 24, true));
    try std.testing.expectEqual(@as(?i32, 0), ui.listAppend(list, "one"));
    try std.testing.expectEqual(@as(?i32, 1), ui.listAppend(list, "two"));
    try std.testing.expect(ui.listSetItem(list, 1, "zwei"));
    try std.testing.expect(ui.listSelect(list, 1));
    try std.testing.expect(ui.listSelect(list, -1));
    try std.testing.expect(!ui.listSelect(list, 2));
    ui.listClear(list);
    try std.testing.expect(!ui.listSelect(list, 0));
    const label = try ui.createLabel();
    try std.testing.expect(!ui.listStyleModern(label, 0, false));
    try std.testing.expectEqual(@as(?i32, null), ui.listAppend(label, "x"));
}

test "blit copies both pixel layouts to the surface, cut to the clip" {
    var ui = try openWindow();
    defer ui.deinit();
    var surface: [8]u32 = @splat(0); // 4 x 2
    libui_shim_map_surface(ui.handle, &surface, 4, 2);
    defer libui_shim_map_surface(ui.handle, null, 0, 0);
    const all: libui.Rect = .{ .x = 0, .y = 0, .w = 4, .h = 2 };
    // Two pixels R, G, B, A: opaque red, then half-transparent blue.
    const rgba = [_]u8{ 0xFF, 0x00, 0x00, 0xFF, 0x00, 0x00, 0x80, 0x80 };
    ui.blit(1, 0, 2, 1, &rgba, 8, .rgba8_premul, all);
    try std.testing.expectEqual(@as(u32, 0xFFFF0000), surface[1]);
    try std.testing.expectEqual(@as(u32, 0x80000080), surface[2]);
    // The surface's own layout copies as it is (a little-endian word per
    // pixel); the clip keeps row 0 as it was.
    const bgra = [_]u8{
        0x11, 0x22, 0x33, 0x44, 0x55, 0x66, 0x77, 0x88,
        0x99, 0xAA, 0xBB, 0xCC, 0xDD, 0xEE, 0xF0, 0x01,
    };
    ui.blit(0, 0, 2, 2, &bgra, 8, .bgra8_premul, .{ .x = 0, .y = 1, .w = 4, .h = 1 });
    try std.testing.expectEqual(@as(u32, 0), surface[0]);
    try std.testing.expectEqual(@as(u32, 0xFFFF0000), surface[1]);
    try std.testing.expectEqual(@as(u32, 0xCCBBAA99), surface[4]);
    try std.testing.expectEqual(@as(u32, 0x01F0EEDD), surface[5]);
    try std.testing.expectEqual(@as(u32, 0), surface[6]);
}

test "setCanvas refuses a component that is not a canvas" {
    var ui = try openWindow();
    defer ui.deinit();
    const label = try ui.createLabel();
    try std.testing.expect(!ui.setCanvas(label, onPaint, null, null));
}

test "focus goes to a canvas and can be cleared, never to a label" {
    var ui = try openWindow();
    defer ui.deinit();
    const canvas = try ui.createCanvas();
    const label = try ui.createLabel();
    try std.testing.expect(ui.focus(canvas));
    try std.testing.expect(!ui.focus(label));
    try std.testing.expect(ui.focus(0));
}

test "one face per font and size, measured before it opens" {
    var ui = try openWindow();
    defer ui.deinit();
    const mono = ui.fontFace(2, 16) orelse return error.NoFace;
    try std.testing.expectEqual(mono, ui.fontFace(2, 16).?);
    try std.testing.expect(ui.fontFace(2, 18).? != mono);
    try std.testing.expect(ui.fontFace(0, 16) == null);
    try std.testing.expectEqual(@as(i32, 16), ui.facePx(mono));
    try std.testing.expectEqual(@as(i32, 12), ui.faceAscent(mono));
    try std.testing.expectEqual(@as(i32, 14), ui.facePx(null));
    try std.testing.expect(ui.setFont(ui.rootId(), 2, 16));
    try std.testing.expect(!ui.setFont(9999, 2, 16));
}

test "a handler registered on the window's loop hears its message on pump" {
    var ui = try openWindow();
    defer ui.deinit();
    var seen: Seen = .{};
    try std.testing.expectEqual(@as(i32, 0), ui.eventLoop().register(0x7A2, onMessage, &seen));
    stub_ipc_queue(0x7A2, 0, 41);
    _ = ui.pump();
    try std.testing.expectEqual(@as(i32, 41), seen.message);
}

test "a hangup of the app's own peer reaches the hangup hook" {
    var ui = try openWindow();
    defer ui.deinit();
    g_hangup_endpoint = 0;
    ui.setHangupCallback(onHangup);
    stub_ipc_queue(stub_hangup_type(), 0, 63);
    _ = ui.pump();
    try std.testing.expectEqual(@as(i32, 63), g_hangup_endpoint);
}

test "a watched service's bind reaches the app with its endpoint" {
    var ui = try openWindow();
    defer ui.deinit();
    var seen: Seen = .{};
    try std.testing.expect(ui.watchService("vt", onBound, null, &seen));
    try std.testing.expectEqualStrings("vt", std.mem.span(stub_svc_watched_name()));
    stub_svc_bind(31);
    try std.testing.expectEqual(@as(i32, 31), seen.bound);
}

test "an app's close request is seen as one" {
    var ui = try openWindow();
    defer ui.deinit();
    try std.testing.expect(!ui.closeRequested());
    ui.requestClose();
    try std.testing.expect(ui.closeRequested());
}
