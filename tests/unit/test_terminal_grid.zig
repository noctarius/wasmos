//! The graphical terminal's grid helpers (src/utils/terminal/grid.zig): the
//! palette matches the framebuffer console's, a codepoint is drawn as its
//! UTF-8 encoding (nothing for one without an encoding), the cell width is the
//! measured advance once there is one, background fills merge cells of one
//! colour, and a canvas is fitted with whole cells within the vt's limits.
const std = @import("std");
const grid = @import("grid");

test "the palette is the framebuffer console's CGA palette, opaque" {
    try std.testing.expectEqual(@as(u32, 0xFF000000), grid.color(0));
    try std.testing.expectEqual(@as(u32, 0xFFAA5500), grid.color(6));
    try std.testing.expectEqual(@as(u32, 0xFFAAAAAA), grid.color(7));
    try std.testing.expectEqual(@as(u32, 0xFFFFFFFF), grid.color(15));
    try std.testing.expectEqual(grid.color(4), grid.color(0x14));
}

test "a codepoint is drawn as its UTF-8 bytes, NUL-terminated" {
    var buf: [5]u8 = undefined;
    try std.testing.expectEqualStrings("A", grid.encodeUtf8('A', &buf));
    try std.testing.expectEqualStrings("\u{E9}", grid.encodeUtf8(0xE9, &buf));
    try std.testing.expectEqualStrings("\u{20AC}", grid.encodeUtf8(0x20AC, &buf));
    try std.testing.expectEqualStrings("\u{1F600}", grid.encodeUtf8(0x1F600, &buf));
    try std.testing.expectEqual(@as(u8, 0), grid.encodeUtf8(0x1F600, &buf).ptr[4]);
}

test "a codepoint with no UTF-8 encoding draws nothing" {
    var buf: [5]u8 = undefined;
    try std.testing.expectEqual(@as(usize, 0), grid.encodeUtf8(0xD800, &buf).len);
    try std.testing.expectEqual(@as(usize, 0), grid.encodeUtf8(0x110000, &buf).len);
}

test "blank and space cells draw no glyph" {
    try std.testing.expect(grid.isBlank(0));
    try std.testing.expect(grid.isBlank(' '));
    try std.testing.expect(!grid.isBlank('x'));
}

test "the cell width is the measured advance, estimated until there is one" {
    try std.testing.expectEqual(@as(i32, 9), grid.cellWidth(9, 16));
    try std.testing.expectEqual(@as(i32, 10), grid.cellWidth(0, 16));
    try std.testing.expectEqual(@as(i32, 9), grid.cellWidth(0, 14));
}

test "background fills merge cells of one colour" {
    const row = [_]grid.Cell{
        .{ .bg = 1 }, .{ .bg = 1 }, .{ .bg = 0x11 }, .{ .bg = 2 }, .{ .bg = 1 },
    };
    try std.testing.expectEqual(@as(usize, 3), grid.bgRun(&row, 0));
    try std.testing.expectEqual(@as(usize, 1), grid.bgRun(&row, 3));
    try std.testing.expectEqual(@as(usize, 1), grid.bgRun(&row, 4));
    try std.testing.expectEqual(@as(usize, 0), grid.bgRun(&row, 5));
}

test "a canvas holds whole cells only" {
    const g = grid.fit(725, 390, 9, 16);
    try std.testing.expectEqual(@as(u16, 80), g.cols);
    try std.testing.expectEqual(@as(u16, 24), g.rows);
}

test "a canvas smaller than one cell still gets one" {
    const g = grid.fit(3, -5, 9, 16);
    try std.testing.expectEqual(@as(u16, 1), g.cols);
    try std.testing.expectEqual(@as(u16, 1), g.rows);
}

test "a canvas past the vt's limits is clamped to them" {
    const g = grid.fit(4000, 4000, 9, 16);
    try std.testing.expectEqual(grid.MAX_COLS, g.cols);
    try std.testing.expectEqual(grid.MAX_ROWS, g.rows);
}

test "a grid buffer is the header followed by the cells" {
    const g = grid.Geometry{ .cols = 80, .rows = 24 };
    try std.testing.expectEqual(@as(i32, 28 + 80 * 24 * 8), g.bufferSize());
    try std.testing.expect(g.eql(.{ .cols = 80, .rows = 24 }));
    try std.testing.expect(!g.eql(.{ .cols = 81, .rows = 24 }));
}
