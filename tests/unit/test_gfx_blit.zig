//! Host unit suite for the compositor's surface copy
//! (src/services/gfx_compositor/blit.zig).
const std = @import("std");
const blit = @import("blit");

const STRIDE = 16;

fn backbuffer() [STRIDE * 8]u32 {
    return [_]u32{0x11111111} ** (STRIDE * 8);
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

test "zero pixels pass through when the window asks for it" {
    const src = [_]u32{ 0, 0x00000005 };
    var dst = backbuffer();
    blit.drawSurface(&src, 2, 1, &dst, STRIDE, .{ .x = 0, .y = 0, .w = 2, .h = 1 }, .{ .x = 0, .y = 0, .w = 2, .h = 1 }, false, true);
    try std.testing.expectEqual(@as(u32, 0x11111111), dst[0]);
    try std.testing.expectEqual(@as(u32, 0xFF000005), dst[1]);
}
