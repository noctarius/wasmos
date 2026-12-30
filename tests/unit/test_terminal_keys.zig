//! The graphical terminal's key mapping (src/utils/terminal/keys.zig): the
//! cursor and editing keys go to libterm as its keys (it encodes them as the
//! program's modes ask) with the event's Shift and Ctrl as its modifiers, and
//! send no bytes of their own; Ctrl+letter sends its control byte, anything
//! else the decoded character as UTF-8, and a key without one nothing;
//! Shift+Page Up/Down page the view of earlier output instead of typing. A
//! key code is libui's (ui_key_char): the code point in bits 0..23, the set-1
//! scancode in bits 24..31.
const std = @import("std");
const keys = @import("keys");

fn key(scancode: u32, code_point: u32) u32 {
    return code_point | (scancode << 24);
}

fn send(k: u32, flags: u32) []const u8 {
    const S = struct {
        var out: [4]u8 = undefined;
    };
    return keys.bytesFor(k, flags, &S.out);
}

test "a character key sends the character the vt decoded" {
    try std.testing.expectEqualStrings("a", send(key(0x1E, 'a'), 0));
    try std.testing.expectEqualStrings("A", send(key(0x1E, 'A'), 0));
    try std.testing.expectEqualStrings("\n", send(key(0x1C, '\n'), 0));
    try std.testing.expectEqualStrings("\x08", send(key(0x0E, 0x08), 0));
}

// Regression: #1227 -- the terminal sent the key code's low byte, so a
// German keyboard's "ö" (U+00F6) reached the shell as the single byte 0xF6
// and "€" (U+20AC) as 0xAC, neither of them UTF-8.
test "a character above U+007F is sent as UTF-8" {
    try std.testing.expectEqualStrings("\xc3\xb6", send(key(0x27, 0xF6), 0));
    try std.testing.expectEqualStrings("\xc3\x9f", send(key(0x0C, 0xDF), 0));
    try std.testing.expectEqualStrings("\xe2\x82\xac", send(key(0x12, 0x20AC), 0));
    try std.testing.expectEqualStrings("\xf0\x9f\x98\x80", send(key(0x10, 0x1F600), 0));
    // Ctrl does not turn a non-ASCII character into a control byte.
    try std.testing.expectEqualStrings("\xc3\xb6", send(key(0x27, 0xF6), keys.FLAG_CTRL));
    // A surrogate is no character.
    try std.testing.expectEqual(@as(usize, 0), send(key(0x10, 0xD800), 0).len);
}

test "Ctrl+letter sends its control byte" {
    try std.testing.expectEqualStrings("\x03", send(key(0x2E, 'c'), keys.FLAG_CTRL));
    try std.testing.expectEqualStrings("\x15", send(key(0x16, 'u'), keys.FLAG_CTRL));
    try std.testing.expectEqualStrings("\x10", send(key(0x19, 'P'), keys.FLAG_CTRL));
    try std.testing.expectEqualStrings("\x17", send(key(0x11, 'w'), keys.FLAG_CTRL));
}

// The terminal follows the vt's Ctrl rule for a text slot (vt_keymap_control:
// the control character of the key's plain-layer character when that is a
// letter or one of @ [ \ ] ^ _, else the key's character). The event carries
// the decoded character, which is the plain-layer one without Shift and AltGr,
// and the same letter with Shift.
test "Ctrl follows the vt's rule: letters and @[\\]^_ of the plain layer" {
    const ctrl = keys.FLAG_CTRL;
    const shift = keys.FLAG_SHIFT;
    const altgr = keys.FLAG_ALTGR;
    try std.testing.expectEqualStrings("\x1a", send(key(0x15, 'z'), ctrl));
    try std.testing.expectEqualStrings("\x01", send(key(0x1E, 'A'), ctrl | shift));
    try std.testing.expectEqualStrings("\x1b", send(key(0x1A, '['), ctrl));
    try std.testing.expectEqualStrings("\x1c", send(key(0x2B, '\\'), ctrl));
    // A character outside the set is typed as it is, as on a text slot.
    try std.testing.expectEqualStrings("`", send(key(0x29, '`'), ctrl));
    try std.testing.expectEqualStrings("{", send(key(0x1A, '{'), ctrl | shift));
    try std.testing.expectEqualStrings("1", send(key(0x02, '1'), ctrl));
    // Shift+2 types '@' on US; its plain-layer character is '2', no chord.
    try std.testing.expectEqualStrings("@", send(key(0x03, '@'), ctrl | shift));
    // AltGr+8 types '[' on German; its plain-layer character is '8'.
    try std.testing.expectEqualStrings("[", send(key(0x09, '['), ctrl | altgr));
}

test "the cursor and editing keys are libterm's keys and send no bytes themselves" {
    const ext = keys.FLAG_EXTENDED;
    const cases = [_][2]u32{
        .{ key(0x48, 0), keys.TERM_KEY_UP },      .{ key(0x50, 0), keys.TERM_KEY_DOWN },
        .{ key(0x4D, 0), keys.TERM_KEY_RIGHT },   .{ key(0x4B, 0), keys.TERM_KEY_LEFT },
        .{ key(0x47, 0), keys.TERM_KEY_HOME },    .{ key(0x4F, 0), keys.TERM_KEY_END },
        .{ key(0x49, 0), keys.TERM_KEY_PAGE_UP }, .{ key(0x51, 0), keys.TERM_KEY_PAGE_DOWN },
        .{ key(0x52, 0), keys.TERM_KEY_INSERT },  .{ key(0x53, 0), keys.TERM_KEY_DELETE },
    };
    for (cases) |c| {
        try std.testing.expectEqual(c[1], keys.termKeyFor(c[0], ext));
        try std.testing.expectEqual(@as(usize, 0), send(c[0], ext).len);
    }
    // The main block's keys with the same scancodes type digits or nothing.
    try std.testing.expectEqual(@as(u32, 0), keys.termKeyFor(key(0x48, 0), 0));
    try std.testing.expectEqual(@as(u32, 0), keys.termKeyFor(key(0x1C, 0), ext));
}

test "Shift and Ctrl become libterm's modifiers" {
    try std.testing.expectEqual(@as(u32, 0), keys.termModsFor(keys.FLAG_EXTENDED));
    try std.testing.expectEqual(keys.TERM_MOD_SHIFT, keys.termModsFor(keys.FLAG_SHIFT));
    try std.testing.expectEqual(keys.TERM_MOD_CTRL, keys.termModsFor(keys.FLAG_CTRL));
    try std.testing.expectEqual(
        keys.TERM_MOD_SHIFT | keys.TERM_MOD_CTRL,
        keys.termModsFor(keys.FLAG_SHIFT | keys.FLAG_CTRL | keys.FLAG_EXTENDED),
    );
}

test "keypad Enter and keypad '/' send what their main keys send" {
    try std.testing.expectEqualStrings("\n", send(key(0x1C, 0), keys.FLAG_EXTENDED));
    try std.testing.expectEqualStrings("/", send(key(0x35, 0), keys.FLAG_EXTENDED));
}

test "a key without a character or a sequence sends nothing" {
    try std.testing.expectEqual(@as(usize, 0), send(key(0x3B, 0), 0).len);
    try std.testing.expectEqual(@as(usize, 0), send(key(0x48, 0), 0).len);
    try std.testing.expectEqual(@as(usize, 0), send(key(0x1D, 0), keys.FLAG_EXTENDED).len);
}

test "Shift+Page Up and Shift+Page Down page the view instead of typing" {
    const shifted = keys.FLAG_EXTENDED | keys.FLAG_SHIFT;
    try std.testing.expectEqual(@as(i32, 1), keys.pageFor(key(0x49, 0), shifted));
    try std.testing.expectEqual(@as(i32, -1), keys.pageFor(key(0x51, 0), shifted));
    try std.testing.expectEqual(@as(i32, 0), keys.pageFor(key(0x49, 0), keys.FLAG_EXTENDED));
    try std.testing.expectEqual(@as(i32, 0), keys.pageFor(key(0x48, 0), shifted));
    try std.testing.expectEqual(@as(i32, 0), keys.pageFor(key(0x49, 0), keys.FLAG_SHIFT));
}
