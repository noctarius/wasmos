//! grid.zig — the cells the terminal's canvas paints: libterm's cell layout,
//! the 16-colour palette its indices name, and the cell arithmetic of the
//! canvas. No host calls, so the host unit suite tests it directly
//! (tests/unit/test_terminal_grid.zig).

const std = @import("std");

/// wasmos_term_cell_t (wasmos/libterm.h, libterm.zig Cell): a code point (0 =
/// blank), palette indices, attributes. terminal.zig checks the two layouts
/// agree.
pub const Cell = extern struct {
    ch: u32 = 0,
    fg: u8 = 15,
    bg: u8 = 0,
    attr: u8 = 0,
    _pad: u8 = 0,
};

/// The largest grid the canvas lays out: the cells the terminal keeps for a
/// paint.
pub const MAX_COLS: u16 = 160;
pub const MAX_ROWS: u16 = 64;
/// Cell.attr: bold (WASMOS_TERM_ATTR_BOLD).
pub const ATTR_BOLD: u8 = 0x1;

comptime {
    if (@sizeOf(Cell) != 8) @compileError("Cell must match wasmos_term_cell_t");
}

/// The palette the framebuffer console draws the same indices in
/// (src/drivers/gpu/framebuffer/render.c, cga_palette), opaque, 0xAARRGGBB.
pub const palette = [16]u32{
    0xFF000000, 0xFF0000AA, 0xFF00AA00, 0xFF00AAAA,
    0xFFAA0000, 0xFFAA00AA, 0xFFAA5500, 0xFFAAAAAA,
    0xFF555555, 0xFF5555FF, 0xFF55FF55, 0xFF55FFFF,
    0xFFFF5555, 0xFFFF55FF, 0xFFFFFF55, 0xFFFFFFFF,
};

/// The colour of a 4-bit palette index; the high bits are ignored.
pub fn color(index: u8) u32 {
    return palette[index & 0xF];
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

/// Number of cells from `start` in `row` that share its background, at least
/// 1 while `start` is inside the row, 0 past its end.
pub fn bgRun(row: []const Cell, start: usize) usize {
    if (start >= row.len) return 0;
    const bg = row[start].bg & 0xF;
    var end = start + 1;
    while (end < row.len and (row[end].bg & 0xF) == bg) end += 1;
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
