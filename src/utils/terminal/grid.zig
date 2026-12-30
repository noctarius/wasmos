//! grid.zig — the cells the terminal's canvas paints: libterm's cell layout
//! (wasmos/term_cell.h), the theme its colour words are drawn in, how a cell's
//! attributes become colours, a glyph style and decorations, and the cell
//! arithmetic of the canvas. No host calls, so the host unit suite tests it
//! directly (tests/unit/test_terminal_grid.zig).

const std = @import("std");

/// Colour words (wasmos/term_cell.h): a tag in bits 31..24 and its value. The
/// default colour of the field is value 0, a palette colour an index in ANSI
/// order in bits 3..0, a direct colour 0xRRGGBB in bits 23..0. terminal.zig
/// checks these and the bits below against libterm.zig.
pub const COLOR_TAG_MASK: u32 = 0xFF000000;
pub const COLOR_DEFAULT: u32 = 0x00000000;
pub const COLOR_PALETTE: u32 = 0x01000000;
pub const COLOR_RGB: u32 = 0x02000000;

/// Cell.attr bits (WASMOS_TERM_ATTR_*).
pub const ATTR_BOLD: u16 = 0x0001;
pub const ATTR_DIM: u16 = 0x0002;
pub const ATTR_ITALIC: u16 = 0x0004;
pub const ATTR_UNDERLINE: u16 = 0x0008;
pub const ATTR_BLINK: u16 = 0x0010;
pub const ATTR_INVERSE: u16 = 0x0020;
pub const ATTR_STRIKE: u16 = 0x0040;
pub const ATTR_WIDE_LEFT: u16 = 0x0080;
pub const ATTR_WIDE_RIGHT: u16 = 0x0100;

/// Glyph styles (WASMOS_TERM_STYLE_*): the index of the face a glyph is drawn
/// in.
pub const STYLE_REGULAR: u32 = 0;
pub const STYLE_BOLD: u32 = 1;
pub const STYLE_ITALIC: u32 = 2;
pub const STYLE_BOLD_ITALIC: u32 = 3;
pub const STYLE_COUNT: u32 = 4;

/// wasmos_term_cell_t (wasmos/term_cell.h, libterm.zig Cell): a code point
/// (0 = blank), two colour words, attributes. terminal.zig checks the two
/// layouts agree.
pub const Cell = extern struct {
    ch: u32 = 0,
    fg: u32 = COLOR_DEFAULT,
    bg: u32 = COLOR_DEFAULT,
    attr: u16 = 0,
    _pad: u16 = 0,
};

/// The largest grid the canvas lays out: the cells the terminal keeps for a
/// paint.
pub const MAX_COLS: u16 = 160;
pub const MAX_ROWS: u16 = 64;

comptime {
    if (@sizeOf(Cell) != 16 or @offsetOf(Cell, "fg") != 4 or @offsetOf(Cell, "bg") != 8 or
        @offsetOf(Cell, "attr") != 12)
        @compileError("Cell must match wasmos_term_cell_t");
}

/// The theme, opaque 0xAARRGGBB: the base-16 palette in ANSI order (the VGA
/// colours the framebuffer console draws, src/drivers/gpu/framebuffer/render.c)
/// and the default colours.
pub const palette = [16]u32{
    0xFF000000, 0xFFAA0000, 0xFF00AA00, 0xFFAA5500,
    0xFF0000AA, 0xFFAA00AA, 0xFF00AAAA, 0xFFAAAAAA,
    0xFF555555, 0xFFFF5555, 0xFF55FF55, 0xFFFFFF55,
    0xFF5555FF, 0xFFFF55FF, 0xFF55FFFF, 0xFFFFFFFF,
};
pub const DEFAULT_FG: u32 = 0xFFFFFFFF;
pub const DEFAULT_BG: u32 = 0xFF000000;

/// The opaque colour a colour word draws in: `field_default` for the field's
/// default and any unknown tag; `bright` draws palette colours 0..7 as 8..15.
pub fn resolve(word: u32, field_default: u32, bright: bool) u32 {
    return switch (word & COLOR_TAG_MASK) {
        COLOR_PALETTE => blk: {
            var index = word & 0xF;
            if (bright and index < 8) index += 8;
            break :blk palette[index];
        },
        COLOR_RGB => 0xFF000000 | (word & 0x00FFFFFF),
        else => field_default,
    };
}

/// The colours a cell is drawn in: its glyph and decorations (`ink`) on its
/// background (`paper`).
pub const Colors = struct {
    ink: u32,
    paper: u32,
};

/// The per-channel mean of two opaque colours.
fn mixHalf(a: u32, b: u32) u32 {
    return 0xFF000000 | (((a & 0x00FEFEFE) >> 1) + ((b & 0x00FEFEFE) >> 1) + (a & b & 0x00010101));
}

/// The colours of `cell` (wasmos/term_cell.h, "Drawing"): bold brightens a
/// palette foreground 0..7, inverse swaps the two, dim draws the ink halfway
/// to the paper. Blink is drawn steady.
pub fn colors(cell: Cell) Colors {
    var ink = resolve(cell.fg, DEFAULT_FG, (cell.attr & ATTR_BOLD) != 0);
    var paper = resolve(cell.bg, DEFAULT_BG, false);
    if ((cell.attr & ATTR_INVERSE) != 0) std.mem.swap(u32, &ink, &paper);
    if ((cell.attr & ATTR_DIM) != 0) ink = mixHalf(ink, paper);
    return .{ .ink = ink, .paper = paper };
}

/// The style of a cell's glyph (wasmos_term_cell_style).
pub fn style(attr: u16) u32 {
    return (if ((attr & ATTR_BOLD) != 0) STYLE_BOLD else 0) |
        (if ((attr & ATTR_ITALIC) != 0) STYLE_ITALIC else 0);
}

/// Where the decorations of a cell `px` pixels tall are drawn, as offsets
/// from its top, in a face whose baseline is `ascent` pixels down: the
/// underline just below the baseline, the strike through the middle of the
/// lower-case letters, each `thickness` pixels. The framebuffer console's
/// font puts them on the rows of its '_' and '-' by the same rule
/// (src/drivers/gpu/framebuffer/fbtext_internal.h).
pub const Decoration = struct {
    underline_y: i32,
    strike_y: i32,
    thickness: i32,
};

pub fn decoration(px: i32, ascent: i32) Decoration {
    const t = @max(1, @divTrunc(px, 16));
    return .{
        .underline_y = std.math.clamp(ascent + t, 0, @max(px - t, 0)),
        .strike_y = std.math.clamp(ascent - @divTrunc(px * 5, 16), 0, @max(px - t, 0)),
        .thickness = t,
    };
}

/// Whether a cell draws no glyph: a blank (0) or a space.
pub fn isBlank(ch: u32) bool {
    return ch == 0 or ch == ' ';
}

/// Encode `cp` as UTF-8 followed by a NUL into `out` and return the encoded
/// bytes without the NUL; empty for a surrogate (U+D800..U+DFFF) or a value
/// past U+10FFFF, which have no encoding.
pub fn encodeUtf8(cp: u32, out: *[5]u8) [:0]const u8 {
    var n: usize = 0;
    if (cp < 0x80) {
        out[0] = @intCast(cp);
        n = 1;
    } else if (cp < 0x800) {
        out[0] = @intCast(0xC0 | (cp >> 6));
        out[1] = @intCast(0x80 | (cp & 0x3F));
        n = 2;
    } else if (cp >= 0xD800 and cp <= 0xDFFF) {
        n = 0;
    } else if (cp < 0x10000) {
        out[0] = @intCast(0xE0 | (cp >> 12));
        out[1] = @intCast(0x80 | ((cp >> 6) & 0x3F));
        out[2] = @intCast(0x80 | (cp & 0x3F));
        n = 3;
    } else if (cp <= 0x10FFFF) {
        out[0] = @intCast(0xF0 | (cp >> 18));
        out[1] = @intCast(0x80 | ((cp >> 12) & 0x3F));
        out[2] = @intCast(0x80 | ((cp >> 6) & 0x3F));
        out[3] = @intCast(0x80 | (cp & 0x3F));
        n = 4;
    }
    out[n] = 0;
    return out[0..n :0];
}

/// Cell width in pixels for a face of `px` pixels: the measured advance of
/// one glyph once the face is open (`measured` > 0; every glyph of a
/// monospaced face shares it), else 0.6 em rounded up, Roboto Mono's advance.
pub fn cellWidth(measured: i32, px: i32) i32 {
    if (measured > 0) return measured;
    return @divTrunc(px * 3 + 4, 5);
}

/// Number of cells from `start` in `row` drawn on the same background colour
/// (`colors`' paper), at least 1 while `start` is inside the row, 0 past its
/// end.
pub fn bgRun(row: []const Cell, start: usize) usize {
    if (start >= row.len) return 0;
    const paper = colors(row[start]).paper;
    var end = start + 1;
    while (end < row.len and colors(row[end]).paper == paper) end += 1;
    return end - start;
}

/// A grid's size in cells.
pub const Geometry = struct {
    cols: u16,
    rows: u16,

    pub fn eql(a: Geometry, b: Geometry) bool {
        return a.cols == b.cols and a.rows == b.rows;
    }

    pub fn cells(g: Geometry) usize {
        return @as(usize, g.cols) * g.rows;
    }
};

/// The grid that fills `w` x `h` pixels with cells of `cell_w` x `cell_h`:
/// whole cells only, at least one each way, at most MAX_COLS x MAX_ROWS.
pub fn fit(w: i32, h: i32, cell_w: i32, cell_h: i32) Geometry {
    const cols = if (cell_w > 0) @divTrunc(@max(w, 0), cell_w) else 1;
    const rows = if (cell_h > 0) @divTrunc(@max(h, 0), cell_h) else 1;
    return .{
        .cols = @intCast(std.math.clamp(cols, 1, MAX_COLS)),
        .rows = @intCast(std.math.clamp(rows, 1, MAX_ROWS)),
    };
}
