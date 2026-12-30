//! libterm.zig - the terminal emulator of libterm.wlp (wasmos/libterm.h) for
//! a Zig fixed-layout main module that names libterm.wlp in its manifest's
//! [libraries] needed (docs/architecture/41-dynamic-libraries.md, "Consumers
//! in Other Languages"). The functions are `env` imports the link set binds to
//! the library; wasmos/libterm.h documents each. Every i32 result is 0 or a
//! negative packed code (wasmos_status.zig): WASMOS_INVAL for a geometry of 0
//! or past max_cols x max_rows, WASMOS_NOMEM when the screen cannot be had.
//!
//! The types mirror the header's field for field (`extern struct`), checked
//! by size below.

/// A terminal (wasmos_term_t).
pub const Term = opaque {};

/// The largest geometry a terminal takes (WASMOS_TERM_MAX_COLS / _ROWS).
pub const max_cols: u16 = 1024;
pub const max_rows: u16 = 1024;

/// Colour words (Cell.fg, Cell.bg; wasmos/term_cell.h): a tag in bits
/// 31..24 and its value. `color_default` is the field's default colour (value
/// 0), `color_palette` a base-16 palette index in ANSI order in bits 3..0,
/// `color_rgb` a direct colour 0xRRGGBB in bits 23..0.
pub const color_tag_mask: u32 = 0xFF000000;
pub const color_default: u32 = 0x00000000;
pub const color_palette: u32 = 0x01000000;
pub const color_rgb: u32 = 0x02000000;

/// Colours in the base palette, and the first bright one
/// (WASMOS_TERM_PALETTE_SIZE / _BRIGHT).
pub const palette_size: u32 = 16;
pub const palette_bright: u32 = 8;

/// Cell.attr bits (WASMOS_TERM_ATTR_*); wasmos/term_cell.h says how a
/// renderer draws each.
pub const attr_bold: u16 = 0x0001;
pub const attr_dim: u16 = 0x0002;
pub const attr_italic: u16 = 0x0004;
pub const attr_underline: u16 = 0x0008;
pub const attr_blink: u16 = 0x0010;
pub const attr_inverse: u16 = 0x0020;
pub const attr_strike: u16 = 0x0040;
pub const attr_wide_left: u16 = 0x0080;
pub const attr_wide_right: u16 = 0x0100;

/// Glyph styles (WASMOS_TERM_STYLE_*): the face a cell's glyph is drawn in,
/// from its bold and italic attributes (`style`).
pub const style_regular: u32 = 0;
pub const style_bold: u32 = 1;
pub const style_italic: u32 = 2;
pub const style_bold_italic: u32 = 3;
pub const style_count: u32 = 4;

/// The style of a cell's glyph (wasmos_term_cell_style).
pub fn style(attr: u16) u32 {
    return (if ((attr & attr_bold) != 0) style_bold else 0) |
        (if ((attr & attr_italic) != 0) style_italic else 0);
}

/// Keys `wasmos_term_key` encodes: their XKB keysym values. A printable key
/// is sent as its character, not through wasmos_term_key.
pub const key_home: u32 = 0xff50;
pub const key_left: u32 = 0xff51;
pub const key_up: u32 = 0xff52;
pub const key_right: u32 = 0xff53;
pub const key_down: u32 = 0xff54;
pub const key_page_up: u32 = 0xff55;
pub const key_page_down: u32 = 0xff56;
pub const key_end: u32 = 0xff57;
pub const key_insert: u32 = 0xff63;
pub const key_delete: u32 = 0xffff;
/// F2..F12 follow in order.
pub const key_f1: u32 = 0xffbe;

/// `wasmos_term_key` modifier bits (WASMOS_TERM_MOD_*).
pub const mod_shift: u32 = 0x01;
pub const mod_ctrl: u32 = 0x04;
pub const mod_alt: u32 = 0x08;

/// `wasmos_term_modes` bits (WASMOS_TERM_MODE_*).
pub const mode_cursor_keys: u32 = 0x01;
pub const mode_keypad: u32 = 0x02;
pub const mode_local_echo: u32 = 0x04;

/// One cell (wasmos_term_cell_t, wasmos/term_cell.h): a code point (0 for
/// an empty cell or a space), two colour words and the attributes.
pub const Cell = extern struct {
    ch: u32,
    fg: u32,
    bg: u32,
    attr: u16,
    pad: u16,
};

/// The cursor (wasmos_term_cursor_t); `visible` is 0 when the program hid it
/// or it lies below the view.
pub const Cursor = extern struct {
    col: u16,
    row: u16,
    visible: u8,
};

comptime {
    if (@sizeOf(Cell) != 16 or @offsetOf(Cell, "fg") != 4 or @offsetOf(Cell, "bg") != 8 or
        @offsetOf(Cell, "attr") != 12)
        @compileError("Cell must match wasmos_term_cell_t");
    if (@sizeOf(Cursor) != 6) @compileError("Cursor must match wasmos_term_cursor_t");
}

/// Bytes the terminal sends back to the program (wasmos_term_reply_fn):
/// answers to queries and the encodings of wasmos_term_key, called from inside
/// wasmos_term_input or wasmos_term_key.
pub const ReplyFn = *const fn (user: ?*anyopaque, bytes: [*]const u8, len: u32) callconv(.c) void;

pub extern fn wasmos_term_open(out: *?*Term, cols: u16, rows: u16, scrollback: u32, reply: ?ReplyFn, user: ?*anyopaque) callconv(.c) i32;
pub extern fn wasmos_term_close(term: ?*Term) callconv(.c) void;
pub extern fn wasmos_term_input(term: *Term, bytes: [*]const u8, len: u32) callconv(.c) void;
pub extern fn wasmos_term_resize(term: *Term, cols: u16, rows: u16) callconv(.c) i32;
pub extern fn wasmos_term_reset(term: *Term) callconv(.c) void;
pub extern fn wasmos_term_scrollback(term: *const Term) callconv(.c) u32;
pub extern fn wasmos_term_draw(term: *Term, view: u32, cells: [*]Cell, cursor: ?*Cursor) callconv(.c) u32;
pub extern fn wasmos_term_key(term: *Term, key: u32, mods: u32) callconv(.c) i32;
pub extern fn wasmos_term_modes(term: *const Term) callconv(.c) u32;
