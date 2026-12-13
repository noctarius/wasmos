//! The arithmetic of the compositor's spaces
//! (docs/architecture/20-graphics-framebuffer-and-compositor.md, "Spaces").
//!
//! Spaces are positions 0..count-1 in one ordered list. A space has no record
//! of its own: a window names the position of the space it is on, and a
//! space is a fullscreen space when a fullscreen window is on it. Inserting
//! or removing a space therefore renumbers the windows' positions, by the
//! rules below. Everything here is pure, so the host unit suite
//! (tests/unit/test_gfx_spaces.zig) covers it.

/// Axis-aligned rectangle in pixels, (x, y) the top-left corner.
pub const Rect = struct { x: i32, y: i32, w: i32, h: i32 };

/// The position of a window on space `space` once a space is inserted at
/// position `at`: the spaces from `at` on move one up.
pub fn afterInsert(space: u32, at: u32) u32 {
    return if (space >= at) space + 1 else space;
}

/// The space whose windows inherit those of the space at `removed`: the one
/// before it, or the one after it when it is the first. `removed` must not be
/// the only space.
pub fn heir(removed: u32) u32 {
    return if (removed > 0) removed - 1 else 1;
}

/// The position of a window on space `space` -- or of the active space --
/// once the space at `removed` goes and its windows move to the space at
/// `target` (a position before the removal, not `removed`): the spaces after
/// `removed` move one down.
pub fn afterRemove(space: u32, removed: u32, target: u32) u32 {
    const s = if (space == removed) target else space;
    return if (s > removed) s - 1 else s;
}

/// The space Ctrl+Left (`step` -1) or Ctrl+Right (`step` +1) switches to from
/// `active`, or null at either end: the list does not wrap.
pub fn neighbour(active: u32, count: u32, step: i32) ?u32 {
    if (step < 0) return if (active > 0) active - 1 else null;
    return if (active + 1 < count) active + 1 else null;
}

/// The plain space nearest before `pos`, else the nearest after it; null when
/// every other space is a fullscreen one (there is always one plain space,
/// so that only happens while `pos` is itself the plain one). `ctx` answers
/// `isFullscreen(position) bool`.
pub fn nearestPlain(pos: u32, count: u32, ctx: anytype) ?u32 {
    var p = pos;
    while (p > 0) {
        p -= 1;
        if (!ctx.isFullscreen(p)) return p;
    }
    p = pos + 1;
    while (p < count) : (p += 1) {
        if (!ctx.isFullscreen(p)) return p;
    }
    return null;
}

/// The part of a `fb_w` x `fb_h` display below a reserved top strip of
/// `strip` pixels: what a maximized window and a fullscreen-with-bar one fill.
/// The strip is clamped so at least one row is left.
pub fn workArea(fb_w: i32, fb_h: i32, strip: i32) Rect {
    const top = if (strip < 0) 0 else if (strip >= fb_h) (if (fb_h > 1) fb_h - 1 else 0) else strip;
    return .{ .x = 0, .y = top, .w = fb_w, .h = fb_h - top };
}
