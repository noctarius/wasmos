//! keys.zig — the bytes a key press sends into a pseudo slot.
//!
//! A pseudo slot's input enters the vt's line discipline exactly as serial
//! input does, so the terminal sends what a serial terminal would, and what
//! the vt's own keyboard path queues for a raw-mode slot (vt_main.c,
//! vt_handle_key_notify): the cursor and editing keys as ANSI escape
//! sequences, Ctrl+key as its control byte, anything else as the character
//! the vt decoded. The vt forwards an extended key without a character, so
//! the two extended keys that type one -- keypad Enter and keypad '/' -- are
//! decoded here, as the vt's own keyboard path decodes them for a text slot. No host calls, so the host unit suite tests it directly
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

/// Write the bytes for the packed key `key` (character in the low byte, set-1
/// scancode in the next) with `flags` into `out` and return them; empty for a
/// key that sends nothing (a bare function key, a character-less key).
pub fn bytesFor(key: u32, flags: u32, out: *[4]u8) []const u8 {
    const ch: u8 = @intCast(key & 0xFF);
    const scancode: u8 = @intCast((key >> 8) & 0xFF);
    if ((flags & FLAG_EXTENDED) != 0) {
        const seq: []const u8 = switch (scancode) {
            0x48 => "\x1b[A", // Up
            0x50 => "\x1b[B", // Down
            0x4D => "\x1b[C", // Right
            0x4B => "\x1b[D", // Left
            0x47 => "\x1b[H", // Home
            0x4F => "\x1b[F", // End
            0x49 => "\x1b[5~", // Page Up
            0x51 => "\x1b[6~", // Page Down
            0x52 => "\x1b[2~", // Insert
            0x53 => "\x1b[3~", // Delete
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
