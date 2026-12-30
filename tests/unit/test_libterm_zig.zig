//! libterm.zig, the Zig binding of libterm.wlp (wasmos/libterm.h), against
//! the C library itself (src/libterm/libterm.c over libtsm): Cell and Cursor
//! read what the C writes field for field -- a code point, colour words
//! tagged as the binding's constants say (default, palette, direct RGB), the
//! attribute bits, the cursor and its visibility -- a view of 1 shows the line
//! that scrolled off, a resize takes effect, and a cursor key comes back
//! through the reply callback encoded as DECCKM asks.
const std = @import("std");
const libterm = @import("libterm");

const COLS: u16 = 10;
const ROWS: u16 = 4;

var g_reply: [32]u8 = undefined;
var g_reply_len: usize = 0;

fn onReply(user: ?*anyopaque, bytes: [*]const u8, len: u32) callconv(.c) void {
    _ = user;
    const n = @min(len, g_reply.len - g_reply_len);
    @memcpy(g_reply[g_reply_len .. g_reply_len + n], bytes[0..n]);
    g_reply_len += n;
}

fn open(scrollback: u32) !*libterm.Term {
    var term: ?*libterm.Term = null;
    try std.testing.expectEqual(@as(i32, 0), libterm.wasmos_term_open(&term, COLS, ROWS, scrollback, onReply, null));
    return term orelse error.NoTerm;
}

fn feed(term: *libterm.Term, bytes: []const u8) void {
    libterm.wasmos_term_input(term, bytes.ptr, @intCast(bytes.len));
}

test "cells and the cursor read what the library wrote" {
    const term = try open(0);
    defer libterm.wasmos_term_close(term);
    feed(term, "a\x1b[1;31mB\x1b[0m\xc3\xa9");
    var cells: [@as(usize, COLS) * ROWS]libterm.Cell = undefined;
    var cursor: libterm.Cursor = undefined;
    try std.testing.expectEqual(@as(u32, 0), libterm.wasmos_term_draw(term, 0, &cells, &cursor));
    try std.testing.expectEqual(@as(u32, 'a'), cells[0].ch);
    try std.testing.expectEqual(libterm.color_default, cells[0].fg);
    try std.testing.expectEqual(libterm.color_default, cells[0].bg);
    try std.testing.expectEqual(@as(u16, 0), cells[0].attr);
    try std.testing.expectEqual(@as(u32, 'B'), cells[1].ch);
    try std.testing.expectEqual(libterm.attr_bold, cells[1].attr);
    // Red is palette colour 1 in ANSI order; bold is left to the renderer.
    try std.testing.expectEqual(libterm.color_palette | 1, cells[1].fg);
    try std.testing.expectEqual(libterm.style_bold, libterm.style(cells[1].attr));
    try std.testing.expectEqual(@as(u32, 0xE9), cells[2].ch);
    try std.testing.expectEqual(@as(u32, 0), cells[3].ch);
    try std.testing.expectEqual(@as(u16, 3), cursor.col);
    try std.testing.expectEqual(@as(u16, 0), cursor.row);
    try std.testing.expectEqual(@as(u8, 1), cursor.visible);
    feed(term, "\x1b[?25l");
    _ = libterm.wasmos_term_draw(term, 0, &cells, &cursor);
    try std.testing.expectEqual(@as(u8, 0), cursor.visible);
}

test "256-colour and truecolour SGRs come out as direct colours, attributes as bits" {
    const term = try open(0);
    defer libterm.wasmos_term_close(term);
    feed(term, "\x1b[38;5;202;48;2;1;2;3;4;7;3mx");
    var cells: [@as(usize, COLS) * ROWS]libterm.Cell = undefined;
    _ = libterm.wasmos_term_draw(term, 0, &cells, null);
    // 202 = 16 + 36*5 + 6*1 + 0: (255, 95, 0) on xterm's cube.
    try std.testing.expectEqual(libterm.color_rgb | 0xFF5F00, cells[0].fg);
    try std.testing.expectEqual(libterm.color_rgb | 0x010203, cells[0].bg);
    try std.testing.expectEqual(libterm.attr_underline | libterm.attr_inverse | libterm.attr_italic, cells[0].attr);
    try std.testing.expectEqual(libterm.style_italic, libterm.style(cells[0].attr));
}

test "a view back shows the line that scrolled off" {
    const term = try open(8);
    defer libterm.wasmos_term_close(term);
    feed(term, "one\r\ntwo\r\nthree\r\nfour\r\nfive");
    try std.testing.expectEqual(@as(u32, 1), libterm.wasmos_term_scrollback(term));
    var cells: [@as(usize, COLS) * ROWS]libterm.Cell = undefined;
    try std.testing.expectEqual(@as(u32, 1), libterm.wasmos_term_draw(term, 5, &cells, null));
    try std.testing.expectEqual(@as(u32, 'o'), cells[0].ch);
    try std.testing.expectEqual(@as(u32, 'n'), cells[1].ch);
    try std.testing.expectEqual(@as(u32, 'e'), cells[2].ch);
}

test "a resize takes effect and a geometry past the limits is refused" {
    const term = try open(0);
    defer libterm.wasmos_term_close(term);
    try std.testing.expectEqual(@as(i32, 0), libterm.wasmos_term_resize(term, 5, 2));
    feed(term, "\x1b[2;5Hx");
    var cells: [10]libterm.Cell = undefined;
    _ = libterm.wasmos_term_draw(term, 0, &cells, null);
    try std.testing.expectEqual(@as(u32, 'x'), cells[9].ch);
    try std.testing.expect(libterm.wasmos_term_resize(term, libterm.max_cols + 1, 2) < 0);
    try std.testing.expect(libterm.wasmos_term_resize(term, 0, 2) < 0);
}

test "a cursor key comes back encoded as DECCKM asks" {
    const term = try open(0);
    defer libterm.wasmos_term_close(term);
    g_reply_len = 0;
    try std.testing.expectEqual(@as(i32, 0), libterm.wasmos_term_key(term, libterm.key_up, 0));
    try std.testing.expectEqualStrings("\x1b[A", g_reply[0..g_reply_len]);
    feed(term, "\x1b[?1h");
    try std.testing.expect((libterm.wasmos_term_modes(term) & libterm.mode_cursor_keys) != 0);
    g_reply_len = 0;
    try std.testing.expectEqual(@as(i32, 0), libterm.wasmos_term_key(term, libterm.key_up, 0));
    try std.testing.expectEqualStrings("\x1bOA", g_reply[0..g_reply_len]);
    g_reply_len = 0;
    try std.testing.expectEqual(@as(i32, 0), libterm.wasmos_term_key(term, libterm.key_right, libterm.mod_ctrl));
    try std.testing.expectEqualStrings("\x1b[1;5C", g_reply[0..g_reply_len]);
}
