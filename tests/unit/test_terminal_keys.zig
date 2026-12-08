//! The graphical terminal's key mapping (src/utils/terminal/keys.zig): a key
//! sends what the vt's keyboard path queues for a raw-mode slot -- cursor and
//! editing keys as ANSI escape sequences, Ctrl+letter as its control byte,
//! anything else as the decoded character, and a key without one nothing;
//! Shift+Page Up/Down page the view of earlier output instead of typing.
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

test "the cursor and editing keys send ANSI escape sequences" {
    const ext = keys.FLAG_EXTENDED;
    try std.testing.expectEqualStrings("\x1b[A", send(0x4800, ext));
    try std.testing.expectEqualStrings("\x1b[B", send(0x5000, ext));
    try std.testing.expectEqualStrings("\x1b[C", send(0x4D00, ext));
    try std.testing.expectEqualStrings("\x1b[D", send(0x4B00, ext));
    try std.testing.expectEqualStrings("\x1b[H", send(0x4700, ext));
    try std.testing.expectEqualStrings("\x1b[F", send(0x4F00, ext));
    try std.testing.expectEqualStrings("\x1b[5~", send(0x4900, ext));
    try std.testing.expectEqualStrings("\x1b[6~", send(0x5100, ext));
    try std.testing.expectEqualStrings("\x1b[2~", send(0x5200, ext));
    try std.testing.expectEqualStrings("\x1b[3~", send(0x5300, ext));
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
