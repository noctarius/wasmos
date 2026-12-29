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

/// Cell.attr bits (WASMOS_TERM_ATTR_*). Inverse video is not a bit: an
/// inverse cell comes out with its colours swapped.
pub const attr_bold: u8 = 0x01;
pub const attr_underline: u8 = 0x02;
pub const attr_italic: u8 = 0x04;
pub const attr_blink: u8 = 0x08;

/// The palette indices of the default colours (SGR 39 and 49).
pub const default_fg: u8 = 15;
pub const default_bg: u8 = 0;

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

/// One cell (wasmos_term_cell_t): a code point (0 for an empty cell or a
/// space) and two indices into the 16-colour palette.
pub const Cell = extern struct {
    ch: u32,
    fg: u8,
    bg: u8,
    attr: u8,
    pad: u8,
};

/// The cursor (wasmos_term_cursor_t); `visible` is 0 when the program hid it
/// or it lies below the view.
pub const Cursor = extern struct {
    col: u16,
    row: u16,
    visible: u8,
};

comptime {
    if (@sizeOf(Cell) != 8) @compileError("Cell must match wasmos_term_cell_t");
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
pub extern fn wasmos_term_palette_index(code: i32, r: u8, g: u8, b: u8) callconv(.c) u8;
