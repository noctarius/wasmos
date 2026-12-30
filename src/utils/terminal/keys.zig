//! keys.zig — what a key press in the terminal window does.
//!
//! A key types into the slot through the terminal's own emulator: the cursor
//! and editing keys are handed to libterm (wasmos_term_key), which encodes
//! them as the program's modes ask -- `ESC O A` for Up once a program set
//! DECCKM, `ESC [ A` otherwise, the xterm modified forms with Shift or Ctrl.
//! Any other key sends bytes: Ctrl+key its control byte by the vt's rule
//! (controlKey), anything else the character the vt decoded, encoded as UTF-8. A key code is libui's
//! (ui_key_char, libui.zig keyChar): the Unicode code point in bits 0..23,
//! the set-1 scancode in bits 24..31. The vt forwards an extended key without a
//! character, so the two extended keys that type one -- keypad Enter and
//! keypad '/' -- are decoded here, as the vt's own keyboard path decodes them
//! for a text slot. Shift+Page Up/Down page the view instead of typing. No
//! host calls, so the host unit suite tests it directly
//! (tests/unit/test_terminal_keys.zig).

/// Whether Ctrl turns the key typing `cp` with `flags` into a control byte
/// (its low five bits), by the vt's rule for a text slot (vt_keymap_control):
/// the key's plain-layer character is a letter or one of @ [ \ ] ^ _. The
/// event carries the decoded character: a letter is the plain layer's letter
/// with or without Shift; any other character is the plain layer's only
/// without Shift and AltGr. A key whose plain-layer character is a letter but
/// that types something else with AltGr (AltGr+Q is '@' on German) is typed
/// as that character, where a text slot sends the letter's control byte
/// (doc 19, "Ctrl Chord Mapping").
pub fn controlKey(cp: u32, flags: u32) bool {
    if ((cp >= 'a' and cp <= 'z') or (cp >= 'A' and cp <= 'Z')) return true;
    if ((flags & (FLAG_SHIFT | FLAG_ALTGR)) != 0) return false;
    return cp >= '@' and cp <= '_';
}

/// Key-event flag bits (libui's UI_KEY_FLAG_*, as libui.zig KeyFlag).
pub const FLAG_EXTENDED: u32 = 0x02;
pub const FLAG_SHIFT: u32 = 0x04;
pub const FLAG_CTRL: u32 = 0x08;
pub const FLAG_ALTGR: u32 = 0x10;

/// What a key does to the view of earlier output instead of typing: Shift+
/// Page Up pages back (+1), Shift+Page Down pages forward (-1), as on a
/// Linux console. 0 for any other key, which types as usual.
pub fn pageFor(key: u32, flags: u32) i32 {
    if ((flags & FLAG_EXTENDED) == 0 or (flags & FLAG_SHIFT) == 0) return 0;
    return switch (scancodeOf(key)) {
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

/// The libterm key for the key code `key` with `flags`: a cursor or editing
/// key of the extended set, else 0 (the key sends bytesFor's bytes).
pub fn termKeyFor(key: u32, flags: u32) u32 {
    if ((flags & FLAG_EXTENDED) == 0) return 0;
    return switch (scancodeOf(key)) {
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

/// The code point of a key code, 0 for none.
fn codePointOf(key: u32) u32 {
    return key & 0x00FF_FFFF;
}

/// The set-1 scancode of a key code.
fn scancodeOf(key: u32) u32 {
    return key >> 24;
}

/// Write the bytes for the key code `key` with `flags` into `out` and return
/// them: a control byte, or the character as UTF-8 (at most 4 bytes); empty
/// for a key that sends nothing (a bare function key, a character-less key, a
/// key termKeyFor encodes, a value that is no Unicode scalar value).
pub fn bytesFor(key: u32, flags: u32, out: *[4]u8) []const u8 {
    const cp = codePointOf(key);
    if ((flags & FLAG_EXTENDED) != 0) {
        const seq: []const u8 = switch (scancodeOf(key)) {
            0x1C => "\n", // keypad Enter
            0x35 => "/", // keypad '/'
            else => "",
        };
        if (seq.len != 0) {
            @memcpy(out[0..seq.len], seq);
            return out[0..seq.len];
        }
    }
    if (cp == 0) return out[0..0];
    if ((flags & FLAG_CTRL) != 0 and controlKey(cp, flags)) {
        out[0] = @intCast(cp & 0x1F);
        return out[0..1];
    }
    if (cp > 0x10FFFF or (cp >= 0xD800 and cp <= 0xDFFF)) return out[0..0];
    if (cp < 0x80) {
        out[0] = @intCast(cp);
        return out[0..1];
    }
    if (cp < 0x800) {
        out[0] = @intCast(0xC0 | (cp >> 6));
        out[1] = @intCast(0x80 | (cp & 0x3F));
        return out[0..2];
    }
    if (cp < 0x10000) {
        out[0] = @intCast(0xE0 | (cp >> 12));
        out[1] = @intCast(0x80 | ((cp >> 6) & 0x3F));
        out[2] = @intCast(0x80 | (cp & 0x3F));
        return out[0..3];
    }
    out[0] = @intCast(0xF0 | (cp >> 18));
    out[1] = @intCast(0x80 | ((cp >> 12) & 0x3F));
    out[2] = @intCast(0x80 | ((cp >> 6) & 0x3F));
    out[3] = @intCast(0x80 | (cp & 0x3F));
    return out[0..4];
}
