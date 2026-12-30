//! The graphical terminal's grid helpers (src/utils/terminal/grid.zig): a
//! cell is libterm's 16-byte cell; its colours follow wasmos/term_cell.h --
//! direct colours as they are, palette colours (ANSI order) and the defaults
//! from the theme, bold as the bright palette colour, inverse, dim -- its
//! glyph style comes from bold and italic, decorations sit below the baseline
//! and through the lower case; a codepoint is drawn as its UTF-8 encoding
//! (nothing for one without an encoding), the cell width is the measured
//! advance once there is one, background fills merge cells of one drawn
//! colour, and a canvas is fitted with whole cells within the grid's limits.
const std = @import("std");
const grid = @import("grid");

const PAL = grid.COLOR_PALETTE;
const RGB = grid.COLOR_RGB;

test "a default cell is 16 bytes, blank, in the default colours" {
    const cell = grid.Cell{};
    try std.testing.expectEqual(@as(usize, 16), @sizeOf(grid.Cell));
    try std.testing.expectEqual(@as(u32, 0), cell.ch);
    const c = grid.colors(cell);
    try std.testing.expectEqual(grid.DEFAULT_FG, c.ink);
    try std.testing.expectEqual(grid.DEFAULT_BG, c.paper);
}

test "direct, palette and default colours resolve against the theme" {
    var c = grid.colors(.{ .fg = RGB | 0x123456, .bg = RGB | 0x654321 });
    try std.testing.expectEqual(@as(u32, 0xFF123456), c.ink);
    try std.testing.expectEqual(@as(u32, 0xFF654321), c.paper);
    // ANSI order: 1 is red, 4 is blue, the same VGA colours the framebuffer
    // console draws.
    c = grid.colors(.{ .fg = PAL | 1, .bg = PAL | 4 });
    try std.testing.expectEqual(@as(u32, 0xFFAA0000), c.ink);
    try std.testing.expectEqual(@as(u32, 0xFF0000AA), c.paper);
    try std.testing.expectEqual(@as(u32, 0xFFAA5500), grid.resolve(PAL | 3, 0, false));
    try std.testing.expectEqual(@as(u32, 0xFFFFFFFF), grid.resolve(PAL | 15, 0, false));
    // An unknown tag is the field's default.
    c = grid.colors(.{ .fg = 0x7F000001, .bg = 0x7F000001 });
    try std.testing.expectEqual(grid.DEFAULT_FG, c.ink);
    try std.testing.expectEqual(grid.DEFAULT_BG, c.paper);
}

test "bold is the bright palette colour and leaves other colours alone" {
    try std.testing.expectEqual(@as(u32, 0xFFFF5555), grid.colors(.{ .fg = PAL | 1, .attr = grid.ATTR_BOLD }).ink);
    try std.testing.expectEqual(@as(u32, 0xFFAA0000), grid.colors(.{ .fg = PAL | 1, .bg = PAL | 1, .attr = grid.ATTR_BOLD }).paper);
    try std.testing.expectEqual(@as(u32, 0xFFFF5555), grid.colors(.{ .fg = PAL | 9, .attr = grid.ATTR_BOLD }).ink);
    try std.testing.expectEqual(@as(u32, 0xFF112233), grid.colors(.{ .fg = RGB | 0x112233, .attr = grid.ATTR_BOLD }).ink);
    try std.testing.expectEqual(grid.DEFAULT_FG, grid.colors(.{ .attr = grid.ATTR_BOLD }).ink);
}

test "inverse swaps, then dim fades the glyph towards what is behind it" {
    var c = grid.colors(.{ .fg = PAL | 1, .bg = PAL | 4, .attr = grid.ATTR_INVERSE });
    try std.testing.expectEqual(@as(u32, 0xFF0000AA), c.ink);
    try std.testing.expectEqual(@as(u32, 0xFFAA0000), c.paper);
    c = grid.colors(.{ .fg = RGB | 0xFFFFFF, .bg = RGB | 0x000000, .attr = grid.ATTR_DIM });
    try std.testing.expectEqual(@as(u32, 0xFF7F7F7F), c.ink);
    c = grid.colors(.{ .fg = RGB | 0x204060, .bg = RGB | 0xA0C0E0, .attr = grid.ATTR_DIM | grid.ATTR_INVERSE });
    try std.testing.expectEqual(@as(u32, 0xFF6080A0), c.ink);
    try std.testing.expectEqual(@as(u32, 0xFF204060), c.paper);
    // Blink is drawn steady.
    try std.testing.expectEqual(grid.colors(.{ .fg = PAL | 2 }), grid.colors(.{ .fg = PAL | 2, .attr = grid.ATTR_BLINK }));
}

test "the glyph style comes from bold and italic only" {
    try std.testing.expectEqual(grid.STYLE_REGULAR, grid.style(grid.ATTR_UNDERLINE | grid.ATTR_DIM));
    try std.testing.expectEqual(grid.STYLE_BOLD, grid.style(grid.ATTR_BOLD));
    try std.testing.expectEqual(grid.STYLE_ITALIC, grid.style(grid.ATTR_ITALIC));
    try std.testing.expectEqual(grid.STYLE_BOLD_ITALIC, grid.style(grid.ATTR_BOLD | grid.ATTR_ITALIC));
}

test "decorations sit below the baseline and through the lower case" {
    // The framebuffer console's 16-pixel font: baseline 12, its '_' on row 13
    // and its '-' on row 7.
    const d = grid.decoration(16, 12);
    try std.testing.expectEqual(@as(i32, 13), d.underline_y);
    try std.testing.expectEqual(@as(i32, 7), d.strike_y);
    try std.testing.expectEqual(@as(i32, 1), d.thickness);
    // A line never leaves its cell.
    const low = grid.decoration(16, 16);
    try std.testing.expect(low.underline_y + low.thickness <= 16);
    try std.testing.expectEqual(@as(i32, 2), grid.decoration(32, 24).thickness);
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

test "background fills merge cells drawn in one colour" {
    const row = [_]grid.Cell{
        .{ .bg = PAL | 1 }, .{ .bg = RGB | 0xAA0000 }, .{ .fg = PAL | 1, .attr = grid.ATTR_INVERSE },
        .{ .bg = PAL | 2 }, .{ .bg = PAL | 1 },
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

test "a canvas past the grid's limits is clamped to them" {
    const g = grid.fit(4000, 4000, 9, 16);
    try std.testing.expectEqual(grid.MAX_COLS, g.cols);
    try std.testing.expectEqual(grid.MAX_ROWS, g.rows);
}

test "a geometry counts its cells and compares by size" {
    const g = grid.Geometry{ .cols = 80, .rows = 24 };
    try std.testing.expectEqual(@as(usize, 80 * 24), g.cells());
    try std.testing.expect(g.eql(.{ .cols = 80, .rows = 24 }));
    try std.testing.expect(!g.eql(.{ .cols = 81, .rows = 24 }));
}
