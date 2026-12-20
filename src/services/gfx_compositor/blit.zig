//! blit.zig — copying a client surface into the compositor's backbuffer.
//!
//! Pure functions over caller slices, so the host unit suite runs the code the
//! compositor runs (tests/unit/test_gfx_blit.zig). A surface is `buf_w` x
//! `buf_h` pixels, 0xAARRGGBB, rows `buf_w` pixels apart; the backbuffer rows
//! are `dst_stride` pixels apart.

pub const Rect = struct { x: i32, y: i32, w: i32, h: i32 };

/// Copy the part of a surface that `clip` exposes into the backbuffer. The
/// surface's top-left pixel lands at the window content rect's origin `cr`.
/// `swap_rb` converts to an RGBX framebuffer; `passthrough_zero` leaves the
/// backbuffer untouched where the surface pixel is 0. Every pixel is written
/// opaque.
///
/// Only the surface's own `buf_w` x `buf_h` pixels are read. A window can be
/// larger than the surface drawn into it -- a resize grows the window before
/// the client presents a surface of the new size -- and the part of the
/// window the surface does not reach keeps what is under it.
///
/// Only the backbuffer's own pixels are written: rows 0 up to
/// `dst.len / dst_stride`, columns 0 up to `dst_stride`. A window, and the clip
/// it is drawn with, can reach past any edge of the screen; the compositor runs
/// in ring 0, so a store past the backbuffer is a kernel data abort.
pub fn drawSurface(
    src: []const u32,
    buf_w: usize,
    buf_h: usize,
    dst: []u32,
    dst_stride: usize,
    cr: Rect,
    clip: Rect,
    swap_rb: bool,
    passthrough_zero: bool,
) void {
    if (cr.w <= 0 or cr.h <= 0 or dst_stride == 0) return;
    const dst_w: i64 = @intCast(dst_stride);
    const dst_h: i64 = @intCast(dst.len / dst_stride);
    const x0: i64 = @max(@max(clip.x, cr.x), 0);
    const y0: i64 = @max(@max(clip.y, cr.y), 0);
    const x1: i64 = @min(@min(@as(i64, clip.x) + clip.w, @as(i64, cr.x) + cr.w), dst_w);
    const y1: i64 = @min(@min(@as(i64, clip.y) + clip.h, @as(i64, cr.y) + cr.h), dst_h);
    if (x0 >= x1 or y0 >= y1) return;

    const sx0: usize = @intCast(x0 - cr.x);
    const sy0: usize = @intCast(y0 - cr.y);
    if (sx0 >= buf_w or sy0 >= buf_h) return;
    const w: usize = @min(@as(usize, @intCast(x1 - x0)), buf_w - sx0);
    const h: usize = @min(@as(usize, @intCast(y1 - y0)), buf_h - sy0);

    var row: usize = 0;
    while (row < h) : (row += 1) {
        const sy = sy0 + row;
        const src_row = src[sy * buf_w + sx0 ..];
        const dst_row = dst[(@as(usize, @intCast(y0)) + row) * dst_stride + @as(usize, @intCast(x0)) ..];
        var col: usize = 0;
        while (col < w) : (col += 1) {
            const px = src_row[col];
            if (passthrough_zero and px == 0) continue;
            if (swap_rb) {
                const b: u32 = px & 0xFF;
                const g: u32 = (px >> 8) & 0xFF;
                const r: u32 = (px >> 16) & 0xFF;
                dst_row[col] = 0xFF000000 | (b << 16) | (g << 8) | r;
            } else {
                dst_row[col] = px | 0xFF000000;
            }
        }
    }
}

// ---- rounded window corners ------------------------------------------------

/// The radius of a chromed window's rounded corners, in pixels.
pub const CORNER_R: usize = 8;

/// What lies under a window's four corner boxes (CORNER_R x CORNER_R each,
/// top-left, top-right, bottom-left, bottom-right), saved before the window is
/// painted over it; `valid` marks the pixels `saveCorners` read (those inside
/// the clip).
pub const Corners = struct {
    px: [4][CORNER_R * CORNER_R]u32 = undefined,
    valid: [4][CORNER_R * CORNER_R]bool = @splat(@splat(false)),
};

/// Coverage, 0..255, of each pixel of a top-left corner box by a disc of
/// radius `r` centred on the box's bottom-right corner (CORNER_R, CORNER_R),
/// sampled on a 4x4 grid per pixel. The other corners are its mirror images.
fn discCoverage(comptime r: usize) [CORNER_R * CORNER_R]u8 {
    @setEvalBranchQuota(100_000);
    var out: [CORNER_R * CORNER_R]u8 = undefined;
    // Positions in eighths of a pixel, so every sample centre is an integer.
    const c8: i32 = CORNER_R * 8;
    const r8: i32 = @intCast(r * 8);
    for (0..CORNER_R) |cy| {
        for (0..CORNER_R) |cx| {
            var inside: u32 = 0;
            for (0..4) |sy| {
                for (0..4) |sx| {
                    const dx: i32 = c8 - @as(i32, @intCast((cx * 4 + sx) * 2 + 1));
                    const dy: i32 = c8 - @as(i32, @intCast((cy * 4 + sy) * 2 + 1));
                    if (dx * dx + dy * dy <= r8 * r8) inside += 1;
                }
            }
            out[cy * CORNER_R + cx] = @intCast(if (inside >= 16) 255 else inside * 16);
        }
    }
    return out;
}

/// The window's outline (outer) and the inside of its one-pixel border
/// (inner): the border is what lies between them.
const OUTER = discCoverage(CORNER_R);
const INNER = discCoverage(CORNER_R - 1);

/// The framebuffer position of pixel (cx, cy) of corner `k` of `frame`, the
/// window's outer rect: (cx, cy) counts from the frame's own corner inwards.
fn cornerPixel(frame: Rect, k: usize, cx: usize, cy: usize) struct { x: i32, y: i32 } {
    const ix: i32 = @intCast(cx);
    const iy: i32 = @intCast(cy);
    return .{
        .x = if (k == 0 or k == 2) frame.x + ix else frame.x + frame.w - 1 - ix,
        .y = if (k < 2) frame.y + iy else frame.y + frame.h - 1 - iy,
    };
}

fn inClip(clip: Rect, x: i32, y: i32) bool {
    return x >= clip.x and y >= clip.y and x < clip.x + clip.w and y < clip.y + clip.h;
}

/// Whether `frame` is large enough to round: both sides at least two radii.
pub fn roundable(frame: Rect) bool {
    return frame.w >= 2 * CORNER_R and frame.h >= 2 * CORNER_R;
}

/// Save what lies under the corner boxes of `frame` and inside `clip` (which
/// must lie within the backbuffer), before the window is painted.
pub fn saveCorners(dst: []const u32, dst_stride: usize, frame: Rect, clip: Rect, out: *Corners) void {
    out.valid = @splat(@splat(false));
    if (!roundable(frame)) return;
    for (0..4) |k| {
        for (0..CORNER_R) |cy| {
            for (0..CORNER_R) |cx| {
                if (OUTER[cy * CORNER_R + cx] == 255 and INNER[cy * CORNER_R + cx] == 255) continue;
                const p = cornerPixel(frame, k, cx, cy);
                if (!inClip(clip, p.x, p.y)) continue;
                out.px[k][cy * CORNER_R + cx] = dst[@as(usize, @intCast(p.y)) * dst_stride + @as(usize, @intCast(p.x))];
                out.valid[k][cy * CORNER_R + cx] = true;
            }
        }
    }
}

/// Round the corners of the window just painted over `saved`: each corner
/// pixel becomes what was under it outside the outline, `border` on the
/// one-pixel border that follows the arc, and the painted window inside it,
/// blended by coverage so the curve is anti-aliased.
pub fn roundCorners(dst: []u32, dst_stride: usize, frame: Rect, saved: *const Corners, border: u32) void {
    if (!roundable(frame)) return;
    for (0..4) |k| {
        for (0..CORNER_R) |cy| {
            for (0..CORNER_R) |cx| {
                const i = cy * CORNER_R + cx;
                if (!saved.valid[k][i]) continue;
                const p = cornerPixel(frame, k, cx, cy);
                const at = @as(usize, @intCast(p.y)) * dst_stride + @as(usize, @intCast(p.x));
                dst[at] = mix3(saved.px[k][i], border, dst[at], OUTER[i], INNER[i]);
            }
        }
    }
}

/// below * (255 - outer) + edge * (outer - inner) + top * inner, per channel,
/// over 255; written opaque.
fn mix3(below: u32, edge: u32, top: u32, outer: u8, inner: u8) u32 {
    const wo: u32 = outer;
    const wi: u32 = @min(inner, outer);
    var out: u32 = 0xFF000000;
    var shift: u5 = 0;
    while (shift <= 16) : (shift += 8) {
        const b = (below >> shift) & 0xFF;
        const e = (edge >> shift) & 0xFF;
        const t = (top >> shift) & 0xFF;
        const v = (b * (255 - wo) + e * (wo - wi) + t * wi + 127) / 255;
        out |= v << shift;
    }
    return out;
}

// ---- title bar buttons -----------------------------------------------------

/// The side of a title bar button's square, in pixels.
pub const BUTTON_PX: usize = 14;

/// A button's shapes as coverage masks (0..255 per pixel, BUTTON_PX square):
/// the round button, and the symbols drawn on it.
pub const Glyph = enum { disc, close, maximize, restore };

fn glyphHit(comptime g: Glyph, x: f32, y: f32) bool {
    const c: f32 = @as(f32, BUTTON_PX) / 2.0;
    return switch (g) {
        .disc => (x - c) * (x - c) + (y - c) * (y - c) <= c * c,
        // Two strokes 1.4 px wide along the diagonals of the middle 6 px.
        .close => blk: {
            const dx = x - c;
            const dy = y - c;
            if (@abs(dx) > 3.4 or @abs(dy) > 3.4) break :blk false;
            break :blk @abs(dx - dy) <= 1.0 or @abs(dx + dy) <= 1.0;
        },
        // A square outline, 7 px across, 1.3 px wide.
        .maximize => squareOutline(x, y, c - 3.5, c - 3.5, 7.0),
        // Two overlapping square outlines, 6 px across.
        .restore => squareOutline(x, y, c - 2.0, c - 4.0, 6.0) or squareOutline(x, y, c - 4.0, c - 2.0, 6.0),
    };
}

fn squareOutline(x: f32, y: f32, x0: f32, y0: f32, side: f32) bool {
    const t: f32 = 1.3;
    if (x < x0 or y < y0 or x > x0 + side or y > y0 + side) return false;
    return x < x0 + t or y < y0 + t or x > x0 + side - t or y > y0 + side - t;
}

fn glyphMask(comptime g: Glyph) [BUTTON_PX * BUTTON_PX]u8 {
    @setEvalBranchQuota(200_000);
    var out: [BUTTON_PX * BUTTON_PX]u8 = undefined;
    for (0..BUTTON_PX) |py| {
        for (0..BUTTON_PX) |px| {
            var inside: u32 = 0;
            for (0..4) |sy| {
                for (0..4) |sx| {
                    const x = @as(f32, @floatFromInt(px)) + (@as(f32, @floatFromInt(sx)) + 0.5) / 4.0;
                    const y = @as(f32, @floatFromInt(py)) + (@as(f32, @floatFromInt(sy)) + 0.5) / 4.0;
                    if (glyphHit(g, x, y)) inside += 1;
                }
            }
            out[py * BUTTON_PX + px] = @intCast(if (inside >= 16) 255 else inside * 16);
        }
    }
    return out;
}

const MASKS = [_][BUTTON_PX * BUTTON_PX]u8{
    glyphMask(.disc),
    glyphMask(.close),
    glyphMask(.maximize),
    glyphMask(.restore),
};

/// Blend `color` over the backbuffer by glyph `g`'s coverage, its top-left at
/// (x, y), inside `clip` (which must lie within the backbuffer).
pub fn drawGlyph(dst: []u32, dst_stride: usize, g: Glyph, x: i32, y: i32, color: u32, clip: Rect) void {
    const mask = &MASKS[@backingInt(g)];
    for (0..BUTTON_PX) |py| {
        for (0..BUTTON_PX) |px| {
            const a = mask[py * BUTTON_PX + px];
            if (a == 0) continue;
            const fx = x + @as(i32, @intCast(px));
            const fy = y + @as(i32, @intCast(py));
            if (!inClip(clip, fx, fy)) continue;
            const at = @as(usize, @intCast(fy)) * dst_stride + @as(usize, @intCast(fx));
            dst[at] = mix3(dst[at], color, color, a, 0);
        }
    }
}
