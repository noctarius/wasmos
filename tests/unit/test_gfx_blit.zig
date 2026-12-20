//! Host unit suite for the compositor's surface copy
//! (src/services/gfx_compositor/blit.zig).
const std = @import("std");
const blit = @import("blit");

const STRIDE = 16;

fn backbuffer() [STRIDE * 8]u32 {
    return @splat(0x11111111);
}

test "a surface is copied opaque at the content rect's origin" {
    const src = [_]u32{ 0x00010203, 0x00040506, 0x00070809, 0x000A0B0C };
    var dst = backbuffer();
    blit.drawSurface(&src, 2, 2, &dst, STRIDE, .{ .x = 3, .y = 1, .w = 2, .h = 2 }, .{ .x = 0, .y = 0, .w = 16, .h = 8 }, false, false);
    try std.testing.expectEqual(@as(u32, 0xFF010203), dst[1 * STRIDE + 3]);
    try std.testing.expectEqual(@as(u32, 0xFF040506), dst[1 * STRIDE + 4]);
    try std.testing.expectEqual(@as(u32, 0xFF0A0B0C), dst[2 * STRIDE + 4]);
    try std.testing.expectEqual(@as(u32, 0x11111111), dst[1 * STRIDE + 5]);
}

test "an RGBX framebuffer gets red and blue swapped" {
    const src = [_]u32{0x00112233};
    var dst = backbuffer();
    blit.drawSurface(&src, 1, 1, &dst, STRIDE, .{ .x = 0, .y = 0, .w = 1, .h = 1 }, .{ .x = 0, .y = 0, .w = 1, .h = 1 }, true, false);
    try std.testing.expectEqual(@as(u32, 0xFF332211), dst[0]);
}

test "a surface narrower than its window is read only as far as it reaches" {
    // Regression: #479 -- after a resize grew a window, the compositor drew
    // the client's older, narrower surface across the window's new width,
    // reading past each row and, on the last rows, past the mapping: a
    // ring-0 page fault and a kernel panic. The surface here is exactly 2x2
    // pixels; the window content is 4x3.
    const src = [_]u32{ 0x00000001, 0x00000002, 0x00000003, 0x00000004 };
    var dst = backbuffer();
    blit.drawSurface(&src, 2, 2, &dst, STRIDE, .{ .x = 0, .y = 0, .w = 4, .h = 3 }, .{ .x = 0, .y = 0, .w = 16, .h = 8 }, false, false);
    try std.testing.expectEqual(@as(u32, 0xFF000001), dst[0]);
    try std.testing.expectEqual(@as(u32, 0xFF000002), dst[1]);
    try std.testing.expectEqual(@as(u32, 0xFF000003), dst[STRIDE]);
    try std.testing.expectEqual(@as(u32, 0xFF000004), dst[STRIDE + 1]);
    // Beyond the surface the backbuffer keeps what was under it.
    try std.testing.expectEqual(@as(u32, 0x11111111), dst[2]);
    try std.testing.expectEqual(@as(u32, 0x11111111), dst[STRIDE + 2]);
    try std.testing.expectEqual(@as(u32, 0x11111111), dst[2 * STRIDE]);
}

test "a clip that starts past the surface's right edge copies nothing" {
    const src = [_]u32{ 0x00000001, 0x00000002 };
    var dst = backbuffer();
    blit.drawSurface(&src, 2, 1, &dst, STRIDE, .{ .x = 0, .y = 0, .w = 6, .h = 1 }, .{ .x = 3, .y = 0, .w = 3, .h = 1 }, false, false);
    for (dst) |px| try std.testing.expectEqual(@as(u32, 0x11111111), px);
}

test "a window below the backbuffer's last row is drawn only down to it" {
    // Regression: #651 -- the compositor drew a window whose content ran
    // past the bottom of the screen-sized backbuffer, with a clip that ran as
    // far: the store one row past the last landed on the unmapped page after
    // the backbuffer, a ring-0 data abort and a kernel panic. The backbuffer
    // here is rows 0..7 of a larger array; rows 8 and 9 are what lies after it.
    var mem: [STRIDE * 10]u32 = @splat(0x11111111);
    const src: [4 * 4]u32 = @splat(0x00000007);
    blit.drawSurface(&src, 4, 4, mem[0 .. STRIDE * 8], STRIDE, .{ .x = 2, .y = 6, .w = 4, .h = 4 }, .{ .x = 0, .y = 0, .w = 16, .h = 10 }, false, false);
    try std.testing.expectEqual(@as(u32, 0xFF000007), mem[6 * STRIDE + 2]);
    try std.testing.expectEqual(@as(u32, 0xFF000007), mem[7 * STRIDE + 5]);
    for (mem[STRIDE * 8 ..]) |px| try std.testing.expectEqual(@as(u32, 0x11111111), px);
}

test "a window past the backbuffer's right edge is drawn only up to it" {
    // The rest of each row would wrap onto the start of the next one.
    var dst = backbuffer();
    const src: [4 * 2]u32 = @splat(0x00000007);
    blit.drawSurface(&src, 4, 2, &dst, STRIDE, .{ .x = 14, .y = 0, .w = 4, .h = 2 }, .{ .x = 0, .y = 0, .w = 20, .h = 8 }, false, false);
    try std.testing.expectEqual(@as(u32, 0xFF000007), dst[14]);
    try std.testing.expectEqual(@as(u32, 0xFF000007), dst[15]);
    try std.testing.expectEqual(@as(u32, 0x11111111), dst[STRIDE]);
    try std.testing.expectEqual(@as(u32, 0x11111111), dst[STRIDE + 1]);
    try std.testing.expectEqual(@as(u32, 0xFF000007), dst[STRIDE + 14]);
    try std.testing.expectEqual(@as(u32, 0x11111111), dst[2 * STRIDE]);
}

test "a window above and left of the backbuffer is drawn from its origin on" {
    // Content rect and clip both start at negative coordinates; the visible
    // part is the surface's lower-right pixel, at the backbuffer's origin.
    var dst = backbuffer();
    const src = [_]u32{ 0x00000001, 0x00000002, 0x00000003, 0x00000004 };
    blit.drawSurface(&src, 2, 2, &dst, STRIDE, .{ .x = -1, .y = -1, .w = 2, .h = 2 }, .{ .x = -4, .y = -4, .w = 20, .h = 12 }, false, false);
    try std.testing.expectEqual(@as(u32, 0xFF000004), dst[0]);
    try std.testing.expectEqual(@as(u32, 0x11111111), dst[1]);
    try std.testing.expectEqual(@as(u32, 0x11111111), dst[STRIDE]);
}

test "zero pixels pass through when the window asks for it" {
    const src = [_]u32{ 0, 0x00000005 };
    var dst = backbuffer();
    blit.drawSurface(&src, 2, 1, &dst, STRIDE, .{ .x = 0, .y = 0, .w = 2, .h = 1 }, .{ .x = 0, .y = 0, .w = 2, .h = 1 }, false, true);
    try std.testing.expectEqual(@as(u32, 0x11111111), dst[0]);
    try std.testing.expectEqual(@as(u32, 0xFF000005), dst[1]);
}

// ---- rounded corners and title bar buttons ----------------------------------

const BELOW: u32 = 0xFF102030;
const PAINT: u32 = 0xFFC0C0C0;
const EDGE: u32 = 0xFF7EC8FF;
const W = 32;

fn scene() [W * W]u32 {
    return @splat(BELOW);
}

fn paintFrame(dst: []u32, f: blit.Rect) void {
    var y = f.y;
    while (y < f.y + f.h) : (y += 1) {
        var x = f.x;
        while (x < f.x + f.w) : (x += 1) dst[@as(usize, @intCast(y)) * W + @as(usize, @intCast(x))] = PAINT;
    }
}

test "a rounded window shows what lies under its corners, an arc of border, and itself inside" {
    var dst = scene();
    const f: blit.Rect = .{ .x = 4, .y = 2, .w = 24, .h = 20 };
    const all: blit.Rect = .{ .x = 0, .y = 0, .w = W, .h = W };
    var saved: blit.Corners = .{};
    blit.saveCorners(&dst, W, f, all, &saved);
    paintFrame(&dst, f);
    blit.roundCorners(&dst, W, f, &saved, EDGE);
    // Each outermost corner pixel is outside the arc: what was under it.
    try std.testing.expectEqual(BELOW, dst[2 * W + 4]);
    try std.testing.expectEqual(BELOW, dst[2 * W + 27]);
    try std.testing.expectEqual(BELOW, dst[21 * W + 4]);
    try std.testing.expectEqual(BELOW, dst[21 * W + 27]);
    // The middle of each edge and the inside are the window's.
    try std.testing.expectEqual(PAINT, dst[2 * W + 16]);
    try std.testing.expectEqual(PAINT, dst[12 * W + 4]);
    try std.testing.expectEqual(PAINT, dst[10 * W + 16]);
    // Inside a corner box, well within the arc: the window's.
    try std.testing.expectEqual(PAINT, dst[9 * W + 11]);
    // Two pixels in along the diagonal the arc's border crosses the pixel:
    // its blue is above what BELOW (0x30) and PAINT (0xC0) or any mix of them
    // has, so the border color is in it -- in every corner.
    for ([_]usize{ 4 * W + 6, 4 * W + 25, 19 * W + 6, 19 * W + 25 }) |at|
        try std.testing.expect((dst[at] & 0xFF) > 0xC0);
}

test "a window partly off the backbuffer rounds only the corners on it" {
    var dst = scene();
    // The frame starts left of and above the backbuffer; the clip is the
    // backbuffer, as the compositor cuts it.
    const f: blit.Rect = .{ .x = -10, .y = -5, .w = 24, .h = 20 };
    const all: blit.Rect = .{ .x = 0, .y = 0, .w = W, .h = W };
    var saved: blit.Corners = .{};
    blit.saveCorners(&dst, W, f, all, &saved);
    paintFrame(&dst, .{ .x = 0, .y = 0, .w = 14, .h = 15 });
    blit.roundCorners(&dst, W, f, &saved, EDGE);
    // The bottom-right corner (13, 14) is on the backbuffer and rounded.
    try std.testing.expectEqual(BELOW, dst[14 * W + 13]);
    try std.testing.expect((dst[12 * W + 11] & 0xFF) > 0xC0);
    // Away from it, the window.
    try std.testing.expectEqual(PAINT, dst[0]);
    blit.drawGlyph(&dst, W, .disc, -8, -8, EDGE, all);
}

test "corners outside the clip are left as they are" {
    var dst = scene();
    const f: blit.Rect = .{ .x = 4, .y = 2, .w = 24, .h = 20 };
    // Only the right half is repainted.
    const clip: blit.Rect = .{ .x = 16, .y = 0, .w = 16, .h = W };
    var saved: blit.Corners = .{};
    blit.saveCorners(&dst, W, f, clip, &saved);
    // The left part of the window was painted by an earlier pass.
    dst[2 * W + 4] = PAINT;
    paintFrame(&dst, .{ .x = 16, .y = 2, .w = 12, .h = 20 });
    blit.roundCorners(&dst, W, f, &saved, EDGE);
    try std.testing.expectEqual(PAINT, dst[2 * W + 4]);
    try std.testing.expectEqual(BELOW, dst[2 * W + 27]);
}

test "a window smaller than two radii keeps square corners" {
    var dst = scene();
    const f: blit.Rect = .{ .x = 0, .y = 0, .w = 12, .h = 30 };
    var saved: blit.Corners = .{};
    blit.saveCorners(&dst, W, f, .{ .x = 0, .y = 0, .w = W, .h = W }, &saved);
    paintFrame(&dst, f);
    blit.roundCorners(&dst, W, f, &saved, EDGE);
    try std.testing.expectEqual(PAINT, dst[0]);
}

test "a button disc is solid at its centre and leaves its square's corners alone" {
    var dst = scene();
    const red: u32 = 0xFFE05252;
    blit.drawGlyph(&dst, W, .disc, 2, 2, red, .{ .x = 0, .y = 0, .w = W, .h = W });
    const c = 2 + blit.BUTTON_PX / 2;
    try std.testing.expectEqual(red, dst[c * W + c]);
    try std.testing.expectEqual(BELOW, dst[2 * W + 2]);
    try std.testing.expectEqual(BELOW, dst[(2 + blit.BUTTON_PX - 1) * W + 2 + blit.BUTTON_PX - 1]);
}

test "a glyph is drawn only inside its clip" {
    var dst = scene();
    blit.drawGlyph(&dst, W, .disc, 2, 2, PAINT, .{ .x = 0, .y = 0, .w = 9, .h = W });
    const c = 2 + blit.BUTTON_PX / 2;
    try std.testing.expectEqual(BELOW, dst[c * W + c]);
    try std.testing.expectEqual(PAINT, dst[c * W + 8]);
}
