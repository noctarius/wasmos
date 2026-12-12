//! `std.Io` for WASMOS Zig modules: the console, `std.log` and the panic
//! handler.
//!
//! A Zig module is built for `*-freestanding`, where the standard library has
//! no operating system: `std.debug.print` and `std.log` have no stderr, and the
//! default panic handler traps without a word. `std.Io` is the interface an OS
//! plugs into, and this file is WASMOS's implementation of it.
//!
//! What it implements: one console file (`console_file`, which is also what
//! `std.debug.lockStderr` hands out), written through streaming writes;
//! `std.Io.Batch` over those writes; and cancel protection as a no-op, since
//! nothing here is a cancelation point. Every other operation is
//! `std.Io.failing`'s: it returns that operation's error (an empty, full
//! filesystem; no clock; no network) and never traps. Clocks and files are
//! tracked in #563.
//!
//! The core is generic over one function, the console write, so a WASM guest
//! (the `console_write` host call, `guest` below) and a native ring-3 service
//! (the driver api table's `console_write`) share one implementation.
//!
//! A module opts in from its ROOT source file; std reads these declarations
//! from the root module only:
//!
//! ```zig
//! const wasmos_io = @import("wasmos_io.zig");
//! pub const std_options = wasmos_io.guest.std_options;
//! pub const std_options_debug_io = wasmos_io.guest.io;
//! pub const panic = wasmos_io.guest.panic;
//! ```
//!
//! Threading: a WASMOS process runs one thread per instance (WASM guests have
//! no thread host calls; native services run one cooperative worker, see
//! docs/architecture/32-coroutines-futures-promises.md §50 and §52.2), so
//! locking stderr excludes nobody and is a no-op. It is re-entrant as std
//! requires: the panic handler can lock while a log line holds the lock.

const std = @import("std");
const Io = std.Io;

/// Bytes of one formatted log or panic line, newline included. Equal to one
/// console record's 255 bytes plus the newline: `console_write` emits at most
/// one record per line, so a line of this size reaches the console uncut by
/// other processes' output (abi/hostcalls.yaml, `console_write`). Content
/// beyond it is dropped.
pub const LINE_MAX = 256;

/// The `std.Io` implementation whose console writes go to `consoleWrite`.
///
/// `consoleWrite` writes every byte of its argument or reports failure; it is
/// called with whole log lines where this module controls the chunking, and
/// must not itself log or panic.
pub fn ConsoleIo(comptime consoleWrite: fn (bytes: []const u8) bool) type {
    return struct {
        /// The `std.Io` value. Comptime-known, so it can be the root's
        /// `std_options_debug_io`.
        pub const io: Io = .{ .userdata = null, .vtable = &vtable };

        /// The one console file: stdout and stderr are the same stream on
        /// WASMOS. Its handle is meaningless (on freestanding targets
        /// `File.Handle` is `void`); every write to any file reaches the
        /// console.
        pub const console_file: Io.File = .{
            .handle = if (Io.File.Handle == void) {} else 2,
            .flags = .{ .nonblocking = false },
        };

        /// A streaming console writer over `buffer`. Bytes reach the console
        /// when the buffer fills and on `flush`; an empty buffer writes
        /// through on every call.
        pub fn writer(buffer: []u8) Io.File.Writer {
            return Io.File.Writer.initStreaming(console_file, io, buffer);
        }

        /// The root's `std_options`: `logFn` below, at `info`.
        pub const std_options: std.Options = .{
            .logFn = logFn,
            .log_level = .info,
        };

        /// The root's `panic`: `panicFn` behind std's safety-check
        /// formatting.
        pub const panic = std.debug.FullPanic(panicFn);

        /// `std.log` backend. Writes one line in one console write:
        /// `[scope] text` for `info`, and `[scope] warning: text` (`error:`,
        /// `debug:`) for the other levels; the `default` scope has no bracket
        /// prefix. A line longer than `LINE_MAX` is cut to fit and still ends
        /// in a newline. Never fails and never blocks on anything but the
        /// console.
        pub fn logFn(
            comptime level: std.log.Level,
            comptime scope: @EnumLiteral(),
            comptime format: []const u8,
            args: anytype,
        ) void {
            const prefix = comptime scopePrefix(scope) ++ levelPrefix(level);
            var buf: [LINE_MAX]u8 = undefined;
            var w: Io.Writer = .fixed(buf[0 .. buf.len - 1]);
            w.print(prefix ++ format, args) catch {};
            writeLine(&buf, w.end);
        }

        /// Panic handler: prints `panic: <message>` as one line, then traps,
        /// so the process ends as a fault exactly as it did without a
        /// handler. A panic raised while printing a panic traps at once.
        pub fn panicFn(msg: []const u8, first_trace_addr: ?usize) noreturn {
            @branchHint(.cold);
            _ = first_trace_addr;
            if (state.panicking) @trap();
            state.panicking = true;
            var buf: [LINE_MAX]u8 = undefined;
            var w: Io.Writer = .fixed(buf[0 .. buf.len - 1]);
            w.print("panic: {s}", .{msg}) catch {};
            writeLine(&buf, w.end);
            @trap();
        }

        /// Terminate `buf[0..len]` with a newline and write it. `len` is at
        /// most `buf.len - 1`, which the fixed writers above guarantee.
        fn writeLine(buf: *[LINE_MAX]u8, len: usize) void {
            buf[len] = '\n';
            _ = consoleWrite(buf[0 .. len + 1]);
        }

        const state = struct {
            var panicking: bool = false;
            /// The writer `lockStderr` lends; std installs the caller's buffer
            /// in it on every lock (`LockedStderr.clear`).
            var stderr_writer: Io.File.Writer = .initStreaming(console_file, io, &.{});
        };

        const vtable: Io.VTable = blk: {
            var vt = Io.failing.vtable.*;
            vt.swapCancelProtection = swapCancelProtection;
            vt.checkCancel = checkCancel;
            vt.recancel = recancel;
            vt.operate = operate;
            vt.batchAwaitAsync = batchAwaitAsync;
            vt.batchAwaitConcurrent = batchAwaitConcurrent;
            vt.batchCancel = batchCancel;
            vt.lockStderr = lockStderr;
            vt.tryLockStderr = tryLockStderr;
            vt.unlockStderr = unlockStderr;
            break :blk vt;
        };

        // Nothing here is a cancelation point, so protection has no effect
        // and no operation ever returns error.Canceled.
        fn swapCancelProtection(_: ?*anyopaque, new: Io.CancelProtection) Io.CancelProtection {
            _ = new;
            return .unblocked;
        }

        fn checkCancel(_: ?*anyopaque) Io.Cancelable!void {}

        fn recancel(_: ?*anyopaque) void {}

        fn operate(_: ?*anyopaque, operation: Io.Operation) Io.Cancelable!Io.Operation.Result {
            return perform(operation);
        }

        fn perform(operation: Io.Operation) Io.Operation.Result {
            return switch (operation) {
                .file_write_streaming => |o| .{ .file_write_streaming = writeStreaming(o) },
                // Io.failingOperate cannot return Canceled either.
                else => Io.failingOperate(null, operation) catch unreachable,
            };
        }

        /// Write header, then each data slice, the last one `splat` times.
        /// The return value counts every byte, as a short write never
        /// happens: a failed console write fails the whole operation.
        fn writeStreaming(o: Io.Operation.FileWriteStreaming) Io.Operation.FileWriteStreaming.Error!usize {
            var total: usize = 0;
            if (o.header.len != 0) {
                if (!consoleWrite(o.header)) return error.InputOutput;
                total += o.header.len;
            }
            if (o.data.len == 0) return total;
            for (o.data[0 .. o.data.len - 1]) |bytes| {
                if (bytes.len == 0) continue;
                if (!consoleWrite(bytes)) return error.InputOutput;
                total += bytes.len;
            }
            const last = o.data[o.data.len - 1];
            if (last.len != 0) {
                var i: usize = 0;
                while (i < o.splat) : (i += 1) {
                    if (!consoleWrite(last)) return error.InputOutput;
                    total += last.len;
                }
            }
            return total;
        }

        /// Every operation completes when performed, so a batch is drained in
        /// submission order onto the completed list; nothing is ever pending.
        fn batchAwaitAsync(_: ?*anyopaque, b: *Io.Batch) Io.Cancelable!void {
            drainSubmitted(b);
        }

        fn batchAwaitConcurrent(_: ?*anyopaque, b: *Io.Batch, timeout: Io.Timeout) Io.Batch.AwaitConcurrentError!void {
            _ = b;
            _ = timeout;
            return error.ConcurrencyUnavailable;
        }

        /// No operation is ever pending, so there is nothing to interrupt:
        /// submitted operations complete as they would have.
        fn batchCancel(_: ?*anyopaque, b: *Io.Batch) void {
            drainSubmitted(b);
        }

        fn drainSubmitted(b: *Io.Batch) void {
            var index = b.submitted.head;
            while (index != .none) {
                const storage = &b.storage[index.toIndex()];
                const next = storage.submission.node.next;
                const result = perform(storage.submission.operation);
                storage.* = .{ .completion = .{ .node = .{ .next = .none }, .result = result } };
                switch (b.completed.tail) {
                    .none => b.completed.head = index,
                    else => |tail| b.storage[tail.toIndex()].completion.node.next = index,
                }
                b.completed.tail = index;
                index = next;
            }
            b.submitted = .empty;
        }

        fn lockStderr(_: ?*anyopaque, mode: ?Io.Terminal.Mode) Io.Cancelable!Io.LockedStderr {
            return .{ .file_writer = &state.stderr_writer, .terminal_mode = mode orelse .no_color };
        }

        fn tryLockStderr(userdata: ?*anyopaque, mode: ?Io.Terminal.Mode) Io.Cancelable!?Io.LockedStderr {
            return try lockStderr(userdata, mode);
        }

        /// Flush what the holder wrote, then drop its buffer: the buffer is
        /// the holder's (usually a stack array) and dies with its frame.
        fn unlockStderr(_: ?*anyopaque) void {
            state.stderr_writer.interface.flush() catch {};
            state.stderr_writer.interface.buffer = &.{};
            state.stderr_writer.interface.end = 0;
        }

        fn scopePrefix(comptime scope: @EnumLiteral()) []const u8 {
            return if (scope == .default) "" else "[" ++ @tagName(scope) ++ "] ";
        }

        fn levelPrefix(comptime level: std.log.Level) []const u8 {
            return if (level == .info) "" else level.asText() ++ ": ";
        }
    };
}

/// The WASM guest instance: writes through the `console_write` host call.
pub const guest = ConsoleIo(guestConsoleWrite);

extern "wasmos" fn console_write(ptr: i32, len: i32) callconv(.c) i32;

fn guestConsoleWrite(bytes: []const u8) bool {
    return console_write(@intCast(@intFromPtr(bytes.ptr)), @intCast(bytes.len)) == 0;
}
