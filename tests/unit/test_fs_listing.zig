//! The Zig driver runtime's READDIR listing (src/libc/zig/driver.zig,
//! FsListing) into an inline sink, the form a channel's INLINE result target
//! takes (docs/architecture/33-completion-ports.md, "Completion encoding"),
//! run on the build host. The same contract as
//! src/drivers/include/wasmos/fs_listing.h (tests/unit/test_fs_listing.c):
//! whole lines only, entries before the cursor skipped, and the cursor to
//! continue from once the chunk is full. The buffer form writes through the
//! kernel and is covered by the boot battery (tests/test_fs_backend_channel.py).
const std = @import("std");
const driver = @import("driver");

/// The kernel's transfer-buffer write (abi/hostcalls.yaml), which the buffer
/// form calls and an inline listing never reaches. It counts its calls and
/// fails, so a listing that wrote through it would report FS_BUFFER.
var g_buffer_writes: u32 = 0;
export fn xfer_buffer_write(buffer: i32, src: i32, len: i32, offset: i32) i32 {
    _ = buffer;
    _ = src;
    _ = len;
    _ = offset;
    g_buffer_writes += 1;
    return -1;
}

test "an inline listing writes whole lines into its sink" {
    var sink: [64]u8 = @splat(0xEE);
    var l: driver.FsListing = .{};
    l.initInline(sink[0..32], 0);
    try std.testing.expect(l.add("readme.txt", .file));
    try std.testing.expect(l.add("apps", .dir));
    try std.testing.expect(l.add("boot", .link));
    try std.testing.expectEqual(@as(i32, 0), l.failure());
    const r = l.reply();
    try std.testing.expectEqualStrings("readme.txt\napps/\nboot/@\n", sink[0..@intCast(r[0])]);
    try std.testing.expectEqual(@as(i32, 3), r[1]);
    try std.testing.expectEqual(@as(i32, 0), r[2]);
    // Nothing past the bytes written is touched, and no buffer.
    for (sink[@intCast(r[0])..]) |c| try std.testing.expectEqual(@as(u8, 0xEE), c);
    try std.testing.expectEqual(@as(u32, 0), g_buffer_writes);
}

test "an inline listing skips to its cursor and stops at a whole line" {
    var sink: [16]u8 = @splat(0);
    var l: driver.FsListing = .{};
    l.initInline(sink[0..], 1);
    try std.testing.expect(l.add("readme.txt", .file)); // before the cursor: skipped
    try std.testing.expect(l.add("calculator", .file)); // 11 bytes
    try std.testing.expect(!l.add("notes.txt", .file)); // 10 more do not fit
    try std.testing.expectEqual(@as(i32, 0), l.failure());
    const r = l.reply();
    try std.testing.expectEqualStrings("calculator\n", sink[0..@intCast(r[0])]);
    try std.testing.expectEqual(@as(i32, 1), r[1]);
    // The next chunk starts at the entry that did not fit.
    try std.testing.expectEqual(@as(i32, 2), r[2]);
}

test "an inline sink too small for one line is SPAN_TOO_SMALL" {
    var sink: [4]u8 = undefined;
    var l: driver.FsListing = .{};
    l.initInline(sink[0..], 0);
    try std.testing.expect(!l.add("readme.txt", .file));
    try std.testing.expect(l.failure() < 0);
}
