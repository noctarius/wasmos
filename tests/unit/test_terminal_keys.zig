//! The graphical terminal's key mapping (src/utils/terminal/keys.zig): the
//! cursor and editing keys go to libterm as its keys (it encodes them as the
//! program's modes ask) with the event's Shift and Ctrl as its modifiers, and
//! send no bytes of their own; Ctrl+letter sends its control byte, anything
//! else the decoded character, and a key without one nothing; Shift+Page
//! Up/Down page the view of earlier output instead of typing.
const std = @import("std");
const keys = @import("keys");

fn send(key: u32, flags: u32) []const u8 {
    const S = struct {
        var out: [4]u8 = undefined;
    };
    return keys.bytesFor(key, flags, &S.out);
}

test "a character key sends the character the vt decoded" {
    try std.testing.expectEqualStrings("a", send(0x1E61, 0));
    try std.testing.expectEqualStrings("A", send(0x1E41, 0));
    try std.testing.expectEqualStrings("\n", send(0x1C0A, 0));
    try std.testing.expectEqualStrings("\x08", send(0x0E08, 0));
}

test "Ctrl+letter sends its control byte" {
    try std.testing.expectEqualStrings("\x03", send(0x2E63, keys.FLAG_CTRL));
    try std.testing.expectEqualStrings("\x15", send(0x1675, keys.FLAG_CTRL));
    try std.testing.expectEqualStrings("\x10", send(0x1950, keys.FLAG_CTRL));
}

test "the cursor and editing keys are libterm's keys and send no bytes themselves" {
    const ext = keys.FLAG_EXTENDED;
    const cases = [_][2]u32{
        .{ 0x4800, keys.TERM_KEY_UP },      .{ 0x5000, keys.TERM_KEY_DOWN },
        .{ 0x4D00, keys.TERM_KEY_RIGHT },   .{ 0x4B00, keys.TERM_KEY_LEFT },
        .{ 0x4700, keys.TERM_KEY_HOME },    .{ 0x4F00, keys.TERM_KEY_END },
        .{ 0x4900, keys.TERM_KEY_PAGE_UP }, .{ 0x5100, keys.TERM_KEY_PAGE_DOWN },
        .{ 0x5200, keys.TERM_KEY_INSERT },  .{ 0x5300, keys.TERM_KEY_DELETE },
    };
    for (cases) |c| {
        try std.testing.expectEqual(c[1], keys.termKeyFor(c[0], ext));
        try std.testing.expectEqual(@as(usize, 0), send(c[0], ext).len);
    }
    // The main block's keys with the same scancodes type digits or nothing.
    try std.testing.expectEqual(@as(u32, 0), keys.termKeyFor(0x4800, 0));
    try std.testing.expectEqual(@as(u32, 0), keys.termKeyFor(0x1C00, ext));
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
    try std.testing.expectEqualStrings("\n", send(0x1C00, keys.FLAG_EXTENDED));
    try std.testing.expectEqualStrings("/", send(0x3500, keys.FLAG_EXTENDED));
}

test "a key without a character or a sequence sends nothing" {
    try std.testing.expectEqual(@as(usize, 0), send(0x3B00, 0).len);
    try std.testing.expectEqual(@as(usize, 0), send(0x4800, 0).len);
    try std.testing.expectEqual(@as(usize, 0), send(0x1D00, keys.FLAG_EXTENDED).len);
}

test "Shift+Page Up and Shift+Page Down page the view instead of typing" {
    const shifted = keys.FLAG_EXTENDED | keys.FLAG_SHIFT;
    try std.testing.expectEqual(@as(i32, 1), keys.pageFor(0x4900, shifted));
    try std.testing.expectEqual(@as(i32, -1), keys.pageFor(0x5100, shifted));
    try std.testing.expectEqual(@as(i32, 0), keys.pageFor(0x4900, keys.FLAG_EXTENDED));
    try std.testing.expectEqual(@as(i32, 0), keys.pageFor(0x4800, shifted));
    try std.testing.expectEqual(@as(i32, 0), keys.pageFor(0x4900, keys.FLAG_SHIFT));
}
