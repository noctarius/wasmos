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
    if (cr.w <= 0 or cr.h <= 0) return;
    const x0 = @max(clip.x, cr.x);
    const y0 = @max(clip.y, cr.y);
    const x1 = @min(clip.x + clip.w, cr.x + cr.w);
    const y1 = @min(clip.y + clip.h, cr.y + cr.h);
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
