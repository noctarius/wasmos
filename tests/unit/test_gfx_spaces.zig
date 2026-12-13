//! Host unit suite for the compositor's space arithmetic
//! (src/services/gfx_compositor/spaces.zig).
const std = @import("std");
const spaces = @import("spaces");

const expectEqual = std.testing.expectEqual;

/// Spaces given as a list of "is fullscreen" answers.
const Kinds = struct {
    fullscreen: []const bool,
    pub fn isFullscreen(self: Kinds, pos: u32) bool {
        return self.fullscreen[pos];
    }
};

test "an inserted space moves the spaces from its position up" {
    // A fullscreen space goes in right after its window's space (1 -> 2):
    // windows on 0 and 1 stay, windows on 2 and later move up.
    try expectEqual(@as(u32, 0), spaces.afterInsert(0, 2));
    try expectEqual(@as(u32, 1), spaces.afterInsert(1, 2));
    try expectEqual(@as(u32, 3), spaces.afterInsert(2, 2));
    try expectEqual(@as(u32, 5), spaces.afterInsert(4, 2));
}

test "a removed space's windows go to the space before it, the first's to the next" {
    try expectEqual(@as(u32, 2), spaces.heir(3));
    try expectEqual(@as(u32, 1), spaces.heir(0));
    // Removing 2 of 0..3 with its heir 1: 2 -> 1, 3 -> 2, the rest stay.
    try expectEqual(@as(u32, 0), spaces.afterRemove(0, 2, spaces.heir(2)));
    try expectEqual(@as(u32, 1), spaces.afterRemove(1, 2, spaces.heir(2)));
    try expectEqual(@as(u32, 1), spaces.afterRemove(2, 2, spaces.heir(2)));
    try expectEqual(@as(u32, 2), spaces.afterRemove(3, 2, spaces.heir(2)));
    // Removing the first: its windows land on the next, which becomes 0.
    try expectEqual(@as(u32, 0), spaces.afterRemove(0, 0, spaces.heir(0)));
    try expectEqual(@as(u32, 0), spaces.afterRemove(1, 0, spaces.heir(0)));
    try expectEqual(@as(u32, 1), spaces.afterRemove(2, 0, spaces.heir(0)));
}

test "leaving fullscreen returns to the nearest plain space before the fullscreen one" {
    // plain A, fullscreen F2 (entered from A later), fullscreen F1 (from A first):
    // F1's window goes back past F2 to A, not to F2.
    const k = Kinds{ .fullscreen = &.{ false, true, true } };
    try expectEqual(@as(?u32, 0), spaces.nearestPlain(2, 3, k));
    // With A removed meanwhile, a fullscreen space at 0 finds the plain one after it.
    const k2 = Kinds{ .fullscreen = &.{ true, false } };
    try expectEqual(@as(?u32, 1), spaces.nearestPlain(0, 2, k2));
    // The window and the space land where afterRemove puts them.
    try expectEqual(@as(u32, 0), spaces.afterRemove(2, 2, 0));
    try expectEqual(@as(u32, 1), spaces.afterRemove(1, 2, 0));
}

test "a removed plain space's windows skip a fullscreen space next to it" {
    // plain 0, fullscreen 1, plain 2: removing 2 sends its windows to 0, not
    // onto the fullscreen space before it; removing 0 sends them to 2.
    const k = Kinds{ .fullscreen = &.{ false, true, false } };
    try expectEqual(@as(?u32, 0), spaces.nearestPlain(2, 3, k));
    try expectEqual(@as(?u32, 2), spaces.nearestPlain(0, 3, k));
    try expectEqual(@as(u32, 0), spaces.afterRemove(2, 2, 0));
    try expectEqual(@as(u32, 1), spaces.afterRemove(0, 0, 2));
}

test "Ctrl+Left and Ctrl+Right stop at the ends" {
    try expectEqual(@as(?u32, null), spaces.neighbour(0, 3, -1));
    try expectEqual(@as(?u32, 1), spaces.neighbour(0, 3, 1));
    try expectEqual(@as(?u32, 1), spaces.neighbour(2, 3, -1));
    try expectEqual(@as(?u32, null), spaces.neighbour(2, 3, 1));
    try expectEqual(@as(?u32, null), spaces.neighbour(0, 1, 1));
}

test "the work area lies below the reserved strip and keeps a row" {
    try expectEqual(spaces.Rect{ .x = 0, .y = 28, .w = 1280, .h = 772 }, spaces.workArea(1280, 800, 28));
    try expectEqual(spaces.Rect{ .x = 0, .y = 0, .w = 1280, .h = 800 }, spaces.workArea(1280, 800, 0));
    try expectEqual(spaces.Rect{ .x = 0, .y = 799, .w = 1280, .h = 1 }, spaces.workArea(1280, 800, 900));
}
