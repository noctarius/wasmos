//! Host tests for src/libc/zig/wasmos_io.zig: the console std.Io a WASMOS Zig
//! module installs as its std_options_debug_io, logFn and panic. The console is
//! replaced by a capture that records every write separately, because the
//! number of writes is part of the contract: a log line must reach
//! console_write as ONE call, or another process's output can land inside it.

const std = @import("std");
const wasmos_io = @import("wasmos_io");

const Capture = struct {
    var bytes: [4096]u8 = undefined;
    var len: usize = 0;
    var writes: usize = 0;
    var fail: bool = false;

    fn reset() void {
        len = 0;
        writes = 0;
        fail = false;
    }

    fn write(data: []const u8) bool {
        if (fail) return false;
        @memcpy(bytes[len .. len + data.len], data);
        len += data.len;
        writes += 1;
        return true;
    }

    fn text() []const u8 {
        return bytes[0..len];
    }
};

const Console = wasmos_io.ConsoleIo(Capture.write);
const io = Console.io;

test "an info line in a named scope is '[scope] text', written once" {
    Capture.reset();
    Console.logFn(.info, .@"volume-manager", "ready volumes={d}", .{3});
    try std.testing.expectEqualStrings("[volume-manager] ready volumes=3\n", Capture.text());
    try std.testing.expectEqual(@as(usize, 1), Capture.writes);
}

test "other levels carry their name; the default scope has no bracket" {
    Capture.reset();
    Console.logFn(.warn, .net, "slow", .{});
    Console.logFn(.err, .default, "bad {s}", .{"thing"});
    Console.logFn(.debug, .x, "v=0x{X:0>4}", .{@as(u16, 0xbe)});
    try std.testing.expectEqualStrings(
        "[net] warning: slow\nerror: bad thing\n[x] debug: v=0x00BE\n",
        Capture.text(),
    );
    try std.testing.expectEqual(@as(usize, 3), Capture.writes);
}

test "a line longer than LINE_MAX is cut to fit, still one write ending in a newline" {
    Capture.reset();
    const long: [600]u8 = @splat('a');
    Console.logFn(.info, .t, "{s}", .{long[0..]});
    try std.testing.expectEqual(@as(usize, 1), Capture.writes);
    try std.testing.expectEqual(@as(usize, wasmos_io.LINE_MAX), Capture.len);
    try std.testing.expectEqual(@as(u8, '\n'), Capture.text()[Capture.len - 1]);
    try std.testing.expect(std.mem.startsWith(u8, Capture.text(), "[t] aaaa"));
}

test "the console writer buffers until flush" {
    Capture.reset();
    var buf: [64]u8 = undefined;
    var w = Console.writer(&buf);
    try w.interface.print("n={d} ", .{42});
    try w.interface.writeAll("done\n");
    try std.testing.expectEqual(@as(usize, 0), Capture.writes);
    try w.interface.flush();
    try std.testing.expectEqualStrings("n=42 done\n", Capture.text());
}

test "a streaming write sends header, each slice, and the last one splat times" {
    Capture.reset();
    const parts = [_][]const u8{ "ab", "", "c", "-" };
    const n = try Console.console_file.writeStreaming(io, "<", &parts, 3);
    try std.testing.expectEqualStrings("<abc---", Capture.text());
    try std.testing.expectEqual(@as(usize, 7), n);
}

test "a failed console write is a WriteFailed, not a trap" {
    Capture.reset();
    Capture.fail = true;
    var w = Console.writer(&.{});
    try std.testing.expectError(error.WriteFailed, w.interface.writeAll("x"));
    try std.testing.expectEqual(error.InputOutput, w.err.?);
}

test "std.debug-style stderr locking flushes on unlock and re-enters" {
    Capture.reset();
    var outer_buf: [32]u8 = undefined;
    const outer = try io.lockStderr(&outer_buf, null);
    try outer.file_writer.interface.writeAll("outer ");
    try outer.file_writer.interface.flush();
    // The panic handler may lock while a holder is mid-line.
    const inner = try io.lockStderr(&.{}, null);
    try inner.file_writer.interface.writeAll("inner\n");
    io.unlockStderr();
    io.unlockStderr();
    try std.testing.expectEqualStrings("outer inner\n", Capture.text());
    try std.testing.expectEqual(@as(std.Io.CancelProtection, .unblocked), io.swapCancelProtection(.blocked));
}

test "a batch completes every submission in order; concurrency is refused" {
    Capture.reset();
    var storage: [2]std.Io.Operation.Storage = undefined;
    var batch: std.Io.Batch = .init(&storage);
    batch.addAt(0, .{ .file_write_streaming = .{ .file = Console.console_file, .data = &.{"one "} } });
    batch.addAt(1, .{ .file_write_streaming = .{ .file = Console.console_file, .data = &.{"two"} } });
    try batch.awaitAsync(io);
    const first = batch.next().?;
    try std.testing.expectEqual(@as(u32, 0), first.index);
    try std.testing.expectEqual(@as(usize, 4), try first.result.file_write_streaming);
    const second = batch.next().?;
    try std.testing.expectEqual(@as(u32, 1), second.index);
    try std.testing.expectEqual(@as(usize, 3), try second.result.file_write_streaming);
    try std.testing.expect(batch.next() == null);
    try std.testing.expectEqualStrings("one two", Capture.text());

    batch.addAt(0, .{ .file_write_streaming = .{ .file = Console.console_file, .data = &.{"x"} } });
    try std.testing.expectError(error.ConcurrencyUnavailable, batch.awaitConcurrent(io, .none));
}

test "operations without a WASMOS implementation fail with an error" {
    try std.testing.expectError(error.FileNotFound, std.Io.Dir.cwd().openFile(io, "/x", .{}));
    var read_buf: [4]u8 = undefined;
    try std.testing.expectError(
        error.InputOutput,
        Console.console_file.readStreaming(io, &.{read_buf[0..]}),
    );
}

test "the console answers terminal, close and device queries without trapping" {
    try std.testing.expect(!try Console.console_file.isTty(io));
    try std.testing.expectError(error.NotTerminalDevice, Console.console_file.enableAnsiEscapeCodes(io));
    const mode = try std.Io.Terminal.Mode.detect(io, Console.console_file, false, false);
    try std.testing.expect(mode == .no_color);
    Console.console_file.close(io);
    const result = try io.operate(.{ .device_io_control = .{ .file = Console.console_file, .code = 0, .arg = null } });
    try std.testing.expectEqual(@as(i32, -25), result.device_io_control);
}
