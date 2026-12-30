//! keys.zig — what a key press in the terminal window does.
//!
//! A key types into the slot through the terminal's own emulator: the cursor
//! and editing keys are handed to libterm (wasmos_term_key), which encodes
//! them as the program's modes ask -- `ESC O A` for Up once a program set
//! DECCKM, `ESC [ A` otherwise, the xterm modified forms with Shift or Ctrl.
//! Any other key sends bytes: Ctrl+key its control byte, anything else the
//! character the vt decoded. The vt forwards an extended key without a
//! character, so the two extended keys that type one -- keypad Enter and
//! keypad '/' -- are decoded here, as the vt's own keyboard path decodes them
//! for a text slot. Shift+Page Up/Down page the view instead of typing. No
//! host calls, so the host unit suite tests it directly
//! (tests/unit/test_terminal_keys.zig).

/// Key-event flag bits (libui's UI_KEY_FLAG_*, as libui.zig KeyFlag).
pub const FLAG_EXTENDED: u32 = 0x02;
pub const FLAG_SHIFT: u32 = 0x04;
pub const FLAG_CTRL: u32 = 0x08;

/// What a key does to the view of earlier output instead of typing: Shift+
/// Page Up pages back (+1), Shift+Page Down pages forward (-1), as on a
/// Linux console. 0 for any other key, which types as usual.
pub fn pageFor(key: u32, flags: u32) i32 {
    if ((flags & FLAG_EXTENDED) == 0 or (flags & FLAG_SHIFT) == 0) return 0;
    return switch ((key >> 8) & 0xFF) {
        0x49 => 1,
        0x51 => -1,
        else => 0,
    };
}

/// The keys termKeyFor answers with: libterm's (WASMOS_TERM_KEY_*,
/// libterm.zig key_*), the XKB keysym values.
pub const TERM_KEY_HOME: u32 = 0xff50;
pub const TERM_KEY_LEFT: u32 = 0xff51;
pub const TERM_KEY_UP: u32 = 0xff52;
pub const TERM_KEY_RIGHT: u32 = 0xff53;
pub const TERM_KEY_DOWN: u32 = 0xff54;
pub const TERM_KEY_PAGE_UP: u32 = 0xff55;
pub const TERM_KEY_PAGE_DOWN: u32 = 0xff56;
pub const TERM_KEY_END: u32 = 0xff57;
pub const TERM_KEY_INSERT: u32 = 0xff63;
pub const TERM_KEY_DELETE: u32 = 0xffff;

/// libterm's modifier bits (WASMOS_TERM_MOD_*).
pub const TERM_MOD_SHIFT: u32 = 0x01;
pub const TERM_MOD_CTRL: u32 = 0x04;

/// The libterm key for the packed key `key` with `flags`: a cursor or editing
/// key of the extended set, else 0 (the key sends bytesFor's bytes).
pub fn termKeyFor(key: u32, flags: u32) u32 {
    if ((flags & FLAG_EXTENDED) == 0) return 0;
    return switch ((key >> 8) & 0xFF) {
        0x48 => TERM_KEY_UP,
        0x50 => TERM_KEY_DOWN,
        0x4D => TERM_KEY_RIGHT,
        0x4B => TERM_KEY_LEFT,
        0x47 => TERM_KEY_HOME,
        0x4F => TERM_KEY_END,
        0x49 => TERM_KEY_PAGE_UP,
        0x51 => TERM_KEY_PAGE_DOWN,
        0x52 => TERM_KEY_INSERT,
        0x53 => TERM_KEY_DELETE,
        else => 0,
    };
}

/// libterm's modifier bits for a key event's `flags`.
pub fn termModsFor(flags: u32) u32 {
    var mods: u32 = 0;
    if ((flags & FLAG_SHIFT) != 0) mods |= TERM_MOD_SHIFT;
    if ((flags & FLAG_CTRL) != 0) mods |= TERM_MOD_CTRL;
    return mods;
}

/// Write the bytes for the packed key `key` (character in the low byte, set-1
/// scancode in the next) with `flags` into `out` and return them; empty for a
/// key that sends nothing (a bare function key, a character-less key, a key
/// termKeyFor encodes).
pub fn bytesFor(key: u32, flags: u32, out: *[4]u8) []const u8 {
    const ch: u8 = @intCast(key & 0xFF);
    const scancode: u8 = @intCast((key >> 8) & 0xFF);
    if ((flags & FLAG_EXTENDED) != 0) {
        const seq: []const u8 = switch (scancode) {
            0x1C => "\n", // keypad Enter
            0x35 => "/", // keypad '/'
            else => "",
        };
        if (seq.len != 0) {
            @memcpy(out[0..seq.len], seq);
            return out[0..seq.len];
        }
    }
    if (ch == 0) return out[0..0];
    if ((flags & FLAG_CTRL) != 0 and ch >= 0x40 and ch <= 0x7E) {
        // Ctrl+@ .. Ctrl+_ and their lower-case forms: the low five bits.
        out[0] = ch & 0x1F;
        return out[0..1];
    }
    out[0] = ch;
    return out[0..1];
}
