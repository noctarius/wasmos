const std = @import("std");
const root = @import("root");
const builtin = @import("builtin");

/// Stackless coroutines, futures/promises, the IPC event loop and the typed
/// asynchronous filesystem operations. Re-exported so a guest imports only this
/// module; see coroutine.zig for the contracts.
pub const coroutine = @import("coroutine.zig");

const FS_IPC_OPEN_REQ: i32 = 0x400;
const FS_IPC_READ_REQ: i32 = 0x401;
const FS_IPC_CLOSE_REQ: i32 = 0x402;
const FS_IPC_STAT_REQ: i32 = 0x403;
const FS_IPC_SEEK_REQ: i32 = 0x405;
const FS_IPC_UNLINK_REQ: i32 = 0x407;
const FS_IPC_MKDIR_REQ: i32 = 0x408;
const FS_IPC_RMDIR_REQ: i32 = 0x409;
const FS_IPC_READDIR_REQ: i32 = 0x410;
const FS_IPC_SYMLINK_REQ: i32 = 0x416;
const FS_IPC_READLINK_REQ: i32 = 0x417;
/// FS_PATH_NOFOLLOW (abi/constants.yaml): STAT reports a final link itself.
const FS_PATH_NOFOLLOW: i32 = 0x20000;

/// WASMOS_IPC_HANGUP (abi/opcodes.yaml) and WASMOS_NOENT (abi/errors.yaml).
const WASMOS_IPC_HANGUP: i32 = 0xFF03;
const WASMOS_NOENT: i32 = -4;

// `whence` values for fs.File.seek: the new offset is taken from the start of
// the file, from the current offset, or from the file size. The FS backend
// refuses a resulting offset outside [0, size], so SEEK_END with a positive
// offset fails rather than extending the file.
pub const SEEK_SET: i32 = 0;
pub const SEEK_CUR: i32 = 1;
pub const SEEK_END: i32 = 2;
// File-type bits of fs.Stat.mode, POSIX-valued: mask with S_IFMT and compare.
// stat masks everything else away. Only lstat reports S_IFLNK; stat follows a
// link to what it names.
pub const S_IFMT: u32 = 0xF000;
pub const S_IFREG: u32 = 0x8000;
pub const S_IFDIR: u32 = 0x4000;
pub const S_IFLNK: u32 = 0xA000;
// A character device: a sysfs stream such as /dev/null (no size).
pub const S_IFCHR: u32 = 0x2000;
// Open flags, POSIX-valued. Bit 0 is the access mode (O_RDONLY or O_WRONLY);
// O_APPEND, O_CREAT and O_TRUNC are modifiers the FS backend accepts only
// together with O_WRONLY, O_NOFOLLOW with either. There is no read/write mode:
// a flag word carrying any other bit is rejected with a bad-args status.
pub const O_RDONLY: i32 = 0;
pub const O_WRONLY: i32 = 1;
pub const O_APPEND: i32 = 0x0008;
pub const O_CREAT: i32 = 0x0040;
pub const O_TRUNC: i32 = 0x0200;
/// Refuse to open a symbolic link named by the last component; a link earlier in
/// the path is still followed. Valid with either access mode. The value is
/// FS_PATH_NOFOLLOW (abi/constants.yaml).
pub const O_NOFOLLOW: i32 = 0x20000;

extern "wasmos" fn console_write(ptr: i32, len: i32) callconv(.c) i32;
extern "wasmos" fn console_read(ptr: i32, len: i32) callconv(.c) i32;
extern "wasmos" fn proc_exit(status: i32) callconv(.c) i32;
extern "wasmos" fn ipc_create_endpoint() callconv(.c) i32;
extern "wasmos" fn ipc_send(
    destination_endpoint: i32,
    source_endpoint: i32,
    msg_type: i32,
    request_id: i32,
    arg0: i32,
    arg1: i32,
    arg2: i32,
    arg3: i32,
) callconv(.c) i32;
// `out` is a linear-memory offset on wasm32; declaring it a pointer lets the
// host unit tests stub the call with a native address.
extern "wasmos" fn ipc_recv_messages(endpoint: i32, out: [*]ipc.Reply, len: i32) callconv(.c) i32;
extern "wasmos" fn ipc_try_recv_messages(endpoint: i32, out: [*]ipc.Reply, len: i32) callconv(.c) i32;
extern "wasmos" fn ipc_peer_await(waiter: i32, awaited: i32) callconv(.c) i32;
extern "wasmos" fn fs_endpoint() callconv(.c) i32;
/// The libsys fs layer's synchronous fs client (wasmos/libsys.h, "The
/// synchronous fs client"), C symbols of the layer: from libc.wlp, or
/// compiled into the module (libsys_sources.wasm_runtime and wasm_fs, with
/// c_alloc_shim.c and driver.zig).
extern fn wasmos_sys_wasm_fs_call(opcode: u32, payload: ?*const anyopaque, length: u32, dst: ?*anyopaque, result_max: u32, out_reply: *ipc.Reply) callconv(.c) i32;
extern fn wasmos_sys_wasm_fs_call_write(fd: i32, src: ?*const anyopaque, len: u32, out_reply: *ipc.Reply) callconv(.c) i32;

// The spawn-info transfer buffer is read by buffer_id (owner-push xfer ABI).
extern "wasmos" fn xfer_buffer_read(buffer_id: i32, ptr: i32, len: i32, offset: i32) callconv(.c) i32;
extern "wasmos" fn spawn_info_buffer() callconv(.c) i32;

// Startup contract (mirrors wasmos_spawn_info_t in wasmos_spawn_info.h).
const SPAWN_INFO_MAGIC: u32 = 0x57535049; // 'WSPI'
const SpawnInfo = extern struct {
    magic: u32 = 0,
    version: u32 = 0,
    header_size: u32 = 0,
    proc_endpoint: u32 = 0,
    tty: u32 = 0,
    module_count: u32 = 0,
    module_index: u32 = 0,
    args_off: u32 = 0,
    args_len: u32 = 0,
};
var g_spawn_info: SpawnInfo = .{};

fn loadSpawnInfo() void {
    g_spawn_info = .{};
    const bid = spawn_info_buffer();
    if (bid <= 0) return;
    if (xfer_buffer_read(
        bid,
        @intCast(@intFromPtr(&g_spawn_info)),
        @intCast(@sizeOf(SpawnInfo)),
        0,
    ) != 0 or g_spawn_info.magic != SPAWN_INFO_MAGIC) {
        g_spawn_info = .{};
    }
}
extern "wasmos" fn thread_gettid() callconv(.c) i32;
extern "wasmos" fn thread_yield() callconv(.c) i32;
extern "wasmos" fn mutex_try_lock(ptr: i32) callconv(.c) i32;
extern "wasmos" fn mutex_unlock(ptr: i32) callconv(.c) i32;

/// The generated error vocabulary (abi/errors.yaml): packed codes, names and
/// each domain's codes as a Zig error set.
pub const status = @import("wasmos_status.zig");

/// Failure modes of this module. A filesystem request that fails returns the
/// `status.DomainError` its packed code names -- `FsNotFound`, `FsNotDir`, a
/// backend's own such as a sysfs file's `HrngNotReady`, or the fs layer's own
/// `FsNotReady` when there is no fs-manager -- and `status.domainErrorCode`
/// gives the code back; the rest are this module's own.
pub const Error = error{
    /// A filesystem completion's reply words are out of the range the
    /// protocol allows: a negative descriptor or offset, or a byte count
    /// above what the request asked for.
    BadResponse,
    /// The value does not fit the destination: a formatted line longer than
    /// stdlib.print's 256-byte buffer.
    BufferTooSmall,
    /// A host call refused the operation (console write, transfer-buffer read,
    /// IPC send/receive, or an fs request the event loop could not submit).
    HostCallFailed,
    /// A caller-supplied argument is unusable: an empty path or link target,
    /// an empty readLink or readDir buffer, or a readline buffer with no room
    /// for a byte plus the NUL terminator.
    InvalidArgument,
    /// The path (with a SYMLINK's target) does not fit the fs request record:
    /// 4064 bytes with its 16-byte header (WASMOS_SYS_FS_CHAN_MAX_REQUEST).
    NameTooLong,
    /// A prerequisite of the call does not exist yet: no FS service has
    /// registered, no endpoint could be created, or the fs layer could not
    /// allocate what a request needs.
    NotAvailable,
    /// The server of an IPC call has no owner, or its owner ended before
    /// answering (ipc.call); fs-manager ended with a filesystem request
    /// outstanding.
    PeerGone,
    /// Declared for parity with the other language ports; no function in this
    /// module returns it.
    Unsupported,
} || status.DomainError;

var g_ipc_reply_endpoint: i32 = -1;
var g_ipc_request_id: i32 = 1;
var g_startup_args = [4]i32{ 0, 0, 0, 0 };

const CLI_ARGS_BUF_LEN = 256;
const CLI_ARGS_MAX = 16;
var g_cli_args_raw: [CLI_ARGS_BUF_LEN]u8 = @splat(0);
var g_cli_arg_slices: [CLI_ARGS_MAX][]const u8 = undefined;
var g_cli_argc: usize = 0;

fn parseCliArgs() void {
    g_cli_argc = 0;
    // The argument list in the spawn-info buffer (loaded by loadSpawnInfo):
    // each argument followed by a NUL.
    if (g_spawn_info.magic != SPAWN_INFO_MAGIC or g_spawn_info.args_len == 0) return;
    const bid = spawn_info_buffer();
    if (bid <= 0) return;
    var n: usize = g_spawn_info.args_len;
    if (n > CLI_ARGS_BUF_LEN) n = CLI_ARGS_BUF_LEN;
    if (xfer_buffer_read(
        bid,
        @intCast(@intFromPtr(&g_cli_args_raw[0])),
        @intCast(n),
        @intCast(g_spawn_info.args_off),
    ) != 0) return;
    splitArgList(g_cli_args_raw[0..n]);
}

/// Split an argument list into g_cli_arg_slices. Bytes after the last NUL
/// are an argument that was cut short and are left out.
fn splitArgList(list: []const u8) void {
    var start: usize = 0;
    for (list, 0..) |b, i| {
        if (b != 0) continue;
        if (g_cli_argc == CLI_ARGS_MAX) return;
        g_cli_arg_slices[g_cli_argc] = list[start..i];
        g_cli_argc += 1;
        start = i + 1;
    }
}

/// Returns the CLI argument strings passed to this process at spawn time.
///
/// The slices point into a module-static 256-byte copy of the spawn-info
/// argument list, valid for the life of the process. Each argument is what
/// its spawner passed, spaces included (the list is NUL-separated, never
/// split at whitespace); at most 16 arguments and 256 bytes survive, and an
/// argument cut by that bound is dropped whole. Empty when wasmos_main did not
/// run or the process was spawned without arguments.
pub fn cliArgs() []const []const u8 {
    return g_cli_arg_slices[0..g_cli_argc];
}

/// Recursive mutex whose state lives in guest memory and whose arbitration is
/// done by the kernel, layout-compatible with wasmos_mutex_t.
///
/// The kernel link tables export no `wasmos.mutex_try_lock` / `mutex_unlock`
/// (FIXME(user-mutex-import) in src/libc/include/wasmos/api.h), so a module that
/// actually calls these fails to instantiate on an unresolved import.
pub const Mutex = extern struct {
    /// Thread id of the current owner, 0 when unlocked. Written by the kernel.
    owner_tid: u32,
    /// Number of unmatched lock acquisitions by the owner.
    recursion_depth: u32,

    /// Reset to the unlocked state. Zeroing a mutex another thread holds loses
    /// that ownership, so init only a mutex nobody has locked yet.
    pub fn init(self: *Mutex) void {
        self.owner_tid = 0;
        self.recursion_depth = 0;
    }

    /// Thread id of the calling thread, as the kernel records it in owner_tid.
    pub fn currentTid() i32 {
        return thread_gettid();
    }

    /// Attempts one acquisition: 0 when the mutex is now held by this thread
    /// (raising recursion_depth if it already was), 1 when another thread owns
    /// it, negative on error. Never blocks.
    pub fn tryLock(self: *Mutex) i32 {
        return mutex_try_lock(@intCast(@intFromPtr(self)));
    }

    /// Acquires the mutex, yielding the thread between attempts while another
    /// owner holds it. Returns 0 once held, or the negative code that ended the
    /// retry loop. This is a yield-spin, not a sleep.
    pub fn lock(self: *Mutex) i32 {
        while (true) {
            const rc = self.tryLock();
            if (rc != 1) {
                return rc;
            }
            _ = thread_yield();
        }
    }

    /// Drops one acquisition, releasing the mutex when recursion_depth reaches
    /// zero. Returns 0 on success, negative when the caller is not the owner.
    pub fn unlock(self: *Mutex) i32 {
        return mutex_unlock(@intCast(@intFromPtr(self)));
    }
};

/// Values the process manager handed this process at spawn time, read out of the
/// spawn-info buffer by wasmos_main. A module entered through anything other
/// than wasmos_main sees zeros throughout.
pub const startup = struct {
    /// Legacy accessor: index 0 == proc.endpoint (from spawn-info); 1..3 == 0.
    pub fn arg(index: usize) i32 {
        if (index >= g_startup_args.len) {
            return 0;
        }
        return g_startup_args[index];
    }
    /// IPC endpoint of the process manager, for spawn/exit protocol requests.
    /// 0 when no spawn info was loaded.
    pub fn procEndpoint() i32 {
        return @bitCast(g_spawn_info.proc_endpoint);
    }
    /// Id of the controlling TTY the process manager allocated, 0 when none was
    /// allocated or no spawn info was loaded.
    pub fn tty() i32 {
        return @bitCast(g_spawn_info.tty);
    }
    /// Number of boot modules in this process's boot list.
    pub fn moduleCount() u32 {
        return g_spawn_info.module_count;
    }
    /// This module's index in that boot list, 0 when not applicable.
    pub fn moduleIndex() u32 {
        return g_spawn_info.module_index;
    }
};

/// Entry point the process manager calls instead of `_start`.
///
/// Loads the spawn-info header and argv blob, then calls the guest's `main`
/// (resolved from the root module) and reports its return value to the process
/// manager via proc_exit. Takes no arguments: every startup value comes from the
/// spawn-info buffer. proc_exit does not return, so the trailing return is
/// unreachable in a live process.
///
/// It is exported only outside `zig test`: there the root module is the test
/// runner, whose `main` is not the guest's, and a host test of this binding
/// (tests/unit/test_ipc_call.zig) must not pull it in.
pub fn wasmos_main() callconv(.c) i32 {
    loadSpawnInfo();
    g_startup_args[0] = @bitCast(g_spawn_info.proc_endpoint);
    g_startup_args[1] = 0;
    g_startup_args[2] = 0;
    g_startup_args[3] = 0;
    parseCliArgs();
    const rc: i32 = @intCast(root.main());
    _ = proc_exit(rc);
    return rc;
}

comptime {
    if (!builtin.is_test) {
        @export(&wasmos_main, .{ .name = "wasmos_main" });
    }
}

fn rawWrite(bytes: []const u8) Error!void {
    if (bytes.len == 0) {
        return;
    }
    if (console_write(@intCast(@intFromPtr(bytes.ptr)), @intCast(bytes.len)) != 0) {
        return Error.HostCallFailed;
    }
}

fn ensureIpcReplyEndpoint() Error!i32 {
    if (g_ipc_reply_endpoint >= 0) {
        return g_ipc_reply_endpoint;
    }
    const endpoint = ipc_create_endpoint();
    if (endpoint < 0) {
        return Error.NotAvailable;
    }
    g_ipc_reply_endpoint = endpoint;
    return endpoint;
}

fn nextIpcRequestId() i32 {
    const id = g_ipc_request_id;
    g_ipc_request_id += 1;
    if (g_ipc_request_id < 1) {
        g_ipc_request_id = 1;
    }
    return id;
}

/// Console output and line input. Everything here writes to the process's
/// console (the kernel log / its terminal), not to a file descriptor.
pub const stdlib = struct {
    /// Writes `bytes` verbatim; no newline is added and no NUL is required.
    /// An empty slice is a no-op success.
    pub fn write(bytes: []const u8) Error!void {
        try rawWrite(bytes);
    }

    /// Identical to `write`: the trailing newline C's puts adds is not added
    /// here.
    pub fn puts(bytes: []const u8) Error!void {
        try rawWrite(bytes);
    }

    /// Formats into a 256-byte stack buffer and writes the result. A line that
    /// does not fit is refused with Error.BufferTooSmall rather than truncated.
    /// `fmt` is a comptime std.fmt format string, so this pulls in std.fmt,
    /// which emits bulk-memory opcodes. WARP executes those, so this is
    /// usable; `strconv` remains for callers that want formatting without
    /// pulling std.fmt's code size into the module.
    pub fn print(comptime fmt: []const u8, args: anytype) Error!void {
        var buffer: [256]u8 = undefined;
        const line = std.fmt.bufPrint(&buffer, fmt, args) catch return Error.BufferTooSmall;
        try rawWrite(line);
    }

    /// Alias of `print`, for guests written against the C API's name.
    pub fn printf(comptime fmt: []const u8, args: anytype) Error!void {
        try print(fmt, args);
    }

    /// As `print`, with a newline appended to the format at comptime. The
    /// newline counts against `print`'s 256-byte line budget.
    pub fn println(comptime fmt: []const u8, args: anytype) Error!void {
        try print(fmt ++ "\n", args);
    }

    /// Reads console bytes into `buffer` up to and including the first newline,
    /// NUL-terminates them, and returns the byte count excluding the NUL.
    ///
    /// The newline, when one arrived, is part of the returned count. Reads stop
    /// early once the console has no byte ready, so a short return is normal and
    /// does not mean end of input; it does not park until a full line exists.
    /// `buffer` shorter than two bytes is InvalidArgument, a full buffer ends
    /// the read with the terminator in the last byte, and a host-call failure
    /// clears buffer[0] before returning HostCallFailed.
    pub fn readline(buffer: []u8) Error!usize {
        if (buffer.len <= 1) {
            return Error.InvalidArgument;
        }
        var pos: usize = 0;
        while (pos + 1 < buffer.len) {
            const got = console_read(@intCast(@intFromPtr(buffer.ptr + pos)), 1);
            if (got < 0) {
                buffer[0] = 0;
                return Error.HostCallFailed;
            }
            if (got == 0) {
                break;
            }
            pos += 1;
            if (buffer[pos - 1] == '\n') {
                break;
            }
        }
        buffer[pos] = 0;
        return pos;
    }
};

/// Synchronous message passing. `call` and `recv` park the process in the kernel
/// until a message arrives; a component that must keep serving its own endpoint
/// while a request is outstanding uses coroutine.EventLoop instead.
pub const ipc = struct {
    /// A received message in the layout ipc_recv_messages writes
    /// (wasmos_ipc_message_t, abi/hostcalls.yaml): 32 bytes, field for field.
    /// The four argument words are protocol-defined; `source` is the endpoint
    /// to address a reply to, `destination` the endpoint it arrived on.
    pub const Reply = extern struct {
        type: i32 = 0,
        request_id: i32 = 0,
        arg0: i32 = 0,
        arg1: i32 = 0,
        arg2: i32 = 0,
        arg3: i32 = 0,
        source: i32 = 0,
        destination: i32 = 0,

        comptime {
            if (@sizeOf(Reply) != 32) @compileError("ipc.Reply must match wasmos_ipc_message_t");
        }
    };

    /// Create a new message endpoint (for servers setting up their receive endpoint).
    pub fn createEndpoint() Error!i32 {
        const ep = ipc_create_endpoint();
        if (ep < 0) return Error.NotAvailable;
        return ep;
    }

    /// Send a request to server and block until its reply arrives on the
    /// per-context managed reply endpoint: the first message carrying this
    /// call's request id AND sent from `server`, the rule wasmos_ipc_call
    /// applies. Every other message that lands there meanwhile is consumed and
    /// DISCARDED, so a component that must not lose those uses
    /// coroutine.EventLoop instead.
    ///
    /// Before sending, call registers an await on `server` (ipc_peer_await), so
    /// the kernel reports server's end on the reply endpoint even if it never
    /// answered; that hangup, or a server with no owner to begin with, returns
    /// Error.PeerGone (docs/architecture/09-process-and-ipc.md, "Peer Hangup").
    /// There is no timeout: a server that lives and never answers blocks the
    /// caller indefinitely.
    pub fn call(server: i32, msg_type: i32, arg0: i32, arg1: i32, arg2: i32, arg3: i32) Error!Reply {
        const reply_endpoint = try ensureIpcReplyEndpoint();
        if (ipc_peer_await(reply_endpoint, server) == WASMOS_NOENT) {
            return Error.PeerGone;
        }
        const request_id = nextIpcRequestId();
        if (ipc_send(server, reply_endpoint, msg_type, request_id, arg0, arg1, arg2, arg3) != 0) {
            return Error.HostCallFailed;
        }
        while (true) {
            const message = try recv(reply_endpoint);
            if (message.type == WASMOS_IPC_HANGUP and message.arg0 == server) {
                return Error.PeerGone;
            }
            if (message.request_id == request_id and message.source == server) {
                return message;
            }
        }
    }

    /// Block until a message arrives on endpoint (for servers).
    /// Parks the process indefinitely: there is no timeout and no way to
    /// interrupt the wait. Every message queued on `endpoint` is returned,
    /// replies and requests alike, so a server that also issues requests must
    /// demultiplex on request_id itself. One ipc_recv_messages host call.
    /// HostCallFailed on an invalid endpoint or a receive error.
    pub fn recv(endpoint: i32) Error!Reply {
        var message: Reply = .{};
        _ = try recvBatch(endpoint, (&message)[0..1]);
        return message;
    }

    /// Non-blocking recv: the next message queued on endpoint, or null when
    /// none is queued. One ipc_try_recv_messages host call. HostCallFailed on
    /// an invalid endpoint or a receive error.
    pub fn tryRecv(endpoint: i32) Error!?Reply {
        var message: Reply = .{};
        const n = try tryRecvBatch(endpoint, (&message)[0..1]);
        return if (n == 0) null else message;
    }

    /// Receive up to out.len messages queued on endpoint into out, in queue
    /// order, blocking only until the first arrives: one ipc_recv_messages host
    /// call. Returns how many were written (at least 1). A server drains a busy
    /// endpoint with tryRecvBatch until it returns fewer than out.len.
    /// InvalidArgument for an empty `out` or one whose byte size does not fit
    /// an i32; HostCallFailed on an invalid endpoint or a receive error.
    pub fn recvBatch(endpoint: i32, out: []Reply) Error!usize {
        const len = try batchBytes(out);
        const n = ipc_recv_messages(endpoint, out.ptr, len);
        if (n <= 0) return Error.HostCallFailed;
        return @intCast(n);
    }

    /// Non-blocking recvBatch: returns the count written, 0 when none was
    /// queued. One ipc_try_recv_messages host call; the errors of recvBatch.
    pub fn tryRecvBatch(endpoint: i32, out: []Reply) Error!usize {
        const len = try batchBytes(out);
        const n = ipc_try_recv_messages(endpoint, out.ptr, len);
        if (n < 0) return Error.HostCallFailed;
        return @intCast(n);
    }

    fn batchBytes(out: []Reply) Error!i32 {
        if (out.len == 0 or out.len > std.math.maxInt(i32) / @sizeOf(Reply)) return Error.InvalidArgument;
        return @intCast(out.len * @sizeOf(Reply));
    }

    /// Send a reply from a server back to the caller's private reply endpoint.
    /// source should be the server's own service endpoint.
    /// destination should be req.source from the incoming request.
    /// request_id must be echoed from the request, or the caller cannot match
    /// the reply. Returns once the message is queued; it does not wait for the
    /// peer to receive it, and HostCallFailed means the send was refused (a
    /// full or unknown destination endpoint).
    pub fn reply(
        destination: i32,
        source: i32,
        msg_type: i32,
        request_id: i32,
        arg0: i32,
        arg1: i32,
        arg2: i32,
        arg3: i32,
    ) Error!void {
        if (ipc_send(destination, source, msg_type, request_id, arg0, arg1, arg2, arg3) != 0) {
            return Error.HostCallFailed;
        }
    }
};

/// Synchronous filesystem access: every call is one request of the libsys fs
/// layer's synchronous fs client (wasmos/libsys.h, "The synchronous fs
/// client"), waited for before the call returns. Each request goes over the fs
/// channel of libc's private loop (docs/architecture/33-completion-ports.md,
/// "First User: fs-manager"), so nothing reaches fs-manager's message queue
/// and nothing is sent twice. Results land straight in the caller's buffer. A
/// refusal is the error its packed code names (`FsBusy` is final); fs-manager's
/// end is `PeerGone`, no fs-manager `FsNotReady`.
///
/// A module that calls these compiles the layer itself
/// (`libsys_sources.wasm_runtime` and `wasm_fs` with `c_alloc_shim.c` and
/// `driver.zig`), or takes it from libc.wlp.
pub const fs = struct {
    /// The largest request record (WASMOS_SYS_FS_CHAN_MAX_REQUEST), the most
    /// one READ or WRITE moves (WASMOS_SYS_FS_IO_MAX), and fs-manager's longest
    /// path (FSMGR_PATH_MAX), which a link target read in full fits.
    const CHAN_MAX_REQUEST: usize = 4064;
    const IO_MAX: usize = 2 * 1024 * 1024;
    const PATH_MAX: usize = 1024;

    /// wasmos_fs_path_req_t, wasmos_fs_fd_req_t and wasmos_fs_readdir_req_t
    /// (wasmos_driver_abi.h; doc 33 "Request payloads").
    const PathReq = extern struct { path_len: u32, flags: u32, second_len: u32, opener_context: u32 = 0 };
    const FdReq = extern struct { fd: u32, arg1: u32 = 0, arg2: u32 = 0, reserved: u32 = 0 };
    const ReaddirReq = extern struct { cursor: u32, path_len: u32 = 0 };

    /// The one synchronous request's record and link-target buffer, module
    /// storage: a shadow stack of 8 KiB does not hold the largest record, and
    /// the client takes one request at a time.
    var record: [CHAN_MAX_REQUEST]u8 = undefined;
    var target: [PATH_MAX]u8 = undefined;

    /// Result of `stat` and `lstat`. `size` is the file length in bytes, or a
    /// link's target length; `mode` carries only the S_IFMT type bits.
    pub const Stat = struct {
        size: u32,
        mode: u32,
    };

    /// The error a code of the synchronous fs client names: fs-manager's end
    /// is `PeerGone`, an allocation the client could not make `NotAvailable`
    /// (as in the Rust port), a packed code the `status.DomainError` it names,
    /// and any other status a request the layer could not make,
    /// `HostCallFailed`. No completion carries a code outside a domain, so
    /// none is `BadResponse`.
    fn fsCodeError(rc: i32) Error {
        if (rc == status.WASMOS_PEER_GONE) return Error.PeerGone;
        if (rc == status.WASMOS_NOMEM) return Error.NotAvailable;
        return status.domainErrorFromCode(rc) orelse Error.HostCallFailed;
    }

    /// One request of `opcode` with `payload`, its result of at most
    /// `dst.len` bytes into `dst`: the completion's reply, or the error its
    /// packed code names.
    fn call(opcode: i32, payload: []const u8, dst: ?[]u8) Error!ipc.Reply {
        var reply: ipc.Reply = .{};
        const dst_ptr: ?*anyopaque = if (dst) |d| @ptrCast(d.ptr) else null;
        const dst_len: u32 = if (dst) |d| @intCast(d.len) else 0;
        const rc = wasmos_sys_wasm_fs_call(@bitCast(opcode), @ptrCast(payload.ptr), @intCast(payload.len), dst_ptr, dst_len, &reply);
        if (rc != 0) return fsCodeError(rc);
        return reply;
    }

    fn fdCall(opcode: i32, fd: i32, arg1: i32, arg2: i32, dst: ?[]u8) Error!ipc.Reply {
        const r = FdReq{ .fd = @bitCast(fd), .arg1 = @bitCast(arg1), .arg2 = @bitCast(arg2) };
        return call(opcode, std.mem.asBytes(&r), dst);
    }

    /// A path request: `flags`, then `path`, then for SYMLINK a NUL and
    /// `second` (the link's target). An empty path or second is
    /// `InvalidArgument`, one the record cannot carry `NameTooLong`.
    fn pathCall(opcode: i32, path: []const u8, second: ?[]const u8, flags: i32, dst: ?[]u8) Error!ipc.Reply {
        if (path.len == 0) return Error.InvalidArgument;
        if (second) |s| if (s.len == 0) return Error.InvalidArgument;
        const header = @sizeOf(PathReq);
        const total = header + path.len + if (second) |s| 1 + s.len else 0;
        if (total > CHAN_MAX_REQUEST) return Error.NameTooLong;
        const fields = PathReq{
            .path_len = @intCast(path.len),
            .flags = @bitCast(flags),
            .second_len = if (second) |s| @intCast(s.len) else 0,
        };
        @memcpy(record[0..header], std.mem.asBytes(&fields));
        @memcpy(record[header .. header + path.len], path);
        if (second) |s| {
            record[header + path.len] = 0;
            @memcpy(record[header + path.len + 1 .. total], s);
        }
        return call(opcode, record[0..total], dst);
    }

    /// An open file. `fd` is the FS manager's client-side descriptor; it is
    /// valid until `close`, and closing twice fails at the manager rather than
    /// here.
    pub const File = struct {
        fd: i32,

        /// Reads up to `buffer.len` bytes at the file's current offset,
        /// returning how many were stored.
        ///
        /// Requests of at most 2 MiB go in turn while each fills all it asked
        /// for; one that fills less ends the read with the count so far. That
        /// count is not the end of the file -- it may be what a stream has, or
        /// a request the fs layer shortened to a 4 KiB slice while the read
        /// buffer is held or cannot be had -- and is not an error; only 0 is
        /// the end of the file, so a caller after the whole file reads until
        /// 0. An empty `buffer` is a 0-byte success that issues no request. A
        /// failure after some bytes were read returns those bytes.
        pub fn read(self: File, buffer: []u8) Error!usize {
            var done: usize = 0;
            while (done < buffer.len) {
                const chunk = @min(buffer.len - done, IO_MAX);
                const r = fdCall(FS_IPC_READ_REQ, self.fd, 0, 0, buffer[done .. done + chunk]) catch |e| {
                    if (done == 0) return e;
                    break;
                };
                if (r.arg0 < 0 or @as(usize, @intCast(r.arg0)) > chunk) return Error.BadResponse;
                done += @intCast(r.arg0);
                if (@as(usize, @intCast(r.arg0)) != chunk) break;
            }
            return done;
        }

        /// Releases the descriptor at the FS manager. A refusal fails with the
        /// error its code names.
        pub fn close(self: File) Error!void {
            _ = try fdCall(FS_IPC_CLOSE_REQ, self.fd, 0, 0, null);
        }

        /// Writes `buffer` at the file's current offset and returns how many
        /// bytes the FS manager accepted.
        ///
        /// Requests go in turn until all of `buffer` is written or one writes
        /// nothing; a request may write less than it carries (one that finds
        /// the loop's write buffer held carries at most what fits in its
        /// record), and the next goes on from there. An empty `buffer` is a
        /// 0-byte success that issues no request. A failure after some bytes
        /// were written returns those bytes.
        pub fn write(self: File, buffer: []const u8) Error!usize {
            var done: usize = 0;
            while (done < buffer.len) {
                const chunk = @min(buffer.len - done, IO_MAX);
                var reply: ipc.Reply = .{};
                const rc = wasmos_sys_wasm_fs_call_write(self.fd, @ptrCast(buffer.ptr + done), @intCast(chunk), &reply);
                if (rc != 0) {
                    if (done == 0) return fsCodeError(rc);
                    break;
                }
                if (reply.arg0 < 0 or @as(usize, @intCast(reply.arg0)) > chunk) return Error.BadResponse;
                if (reply.arg0 == 0) break;
                done += @intCast(reply.arg0);
            }
            return done;
        }

        /// Moves the file offset to `offset` bytes from the SEEK_SET / SEEK_CUR
        /// / SEEK_END origin and returns the new absolute offset. A target
        /// outside [0, size] is refused by the backend (`FsRange`); seeking
        /// past the end does not extend the file.
        pub fn seek(self: File, offset: i32, whence: i32) Error!i32 {
            const r = try fdCall(FS_IPC_SEEK_REQ, self.fd, offset, whence, null);
            if (r.arg0 < 0) return Error.BadResponse;
            return r.arg0;
        }
    };

    /// Submits one filesystem request of `opcode` on `loop`'s fs channel
    /// without blocking (`FsRequest.send`): `payload` is its request record
    /// (doc 33 "Request payloads"), copied before the call returns; the result
    /// lands in `dst`. `request` and `dst` stay caller-owned until the future
    /// settles.
    pub fn requestAsync(loop: *coroutine.EventLoop, request: *coroutine.FsRequest, opcode: u32, payload: []const u8, dst: ?[]u8) Error!*coroutine.Future {
        const endpoint = fs_endpoint();
        if (endpoint < 0) return Error.NotAvailable;
        return request.send(loop, endpoint, opcode, payload, dst) orelse Error.HostCallFailed;
    }

    fn openWithFlags(path: []const u8, flags: i32) Error!File {
        const r = try pathCall(FS_IPC_OPEN_REQ, path, null, flags, null);
        if (r.arg0 < 0) return Error.BadResponse;
        return File{ .fd = r.arg0 };
    }

    /// Opens an existing file for reading. `path` is borrowed for the call and
    /// must be non-empty (`InvalidArgument`) and fit the request record
    /// (`NameTooLong`). A missing file is `FsNotFound`.
    pub fn openRead(path: []const u8) Error!File {
        return openWithFlags(path, O_RDONLY);
    }

    /// Opens an existing file for writing at offset 0 without truncating it.
    /// Does not create the file.
    pub fn openWrite(path: []const u8) Error!File {
        return openWithFlags(path, O_WRONLY);
    }

    /// Creates the file if needed and truncates it to zero length.
    pub fn create(path: []const u8) Error!File {
        return openWithFlags(path, O_WRONLY | O_CREAT | O_TRUNC);
    }

    /// Creates the file if needed and positions writes at the end.
    pub fn openAppend(path: []const u8) Error!File {
        return openWithFlags(path, O_WRONLY | O_CREAT | O_APPEND);
    }

    /// Returns the size and file-type bits of `path` without opening it.
    /// `FsNotFound` when the path does not exist.
    /// A link at any component is followed.
    pub fn stat(path: []const u8) Error!Stat {
        return statFlags(path, 0);
    }

    /// `stat` that reports a symbolic link named by the last component itself:
    /// mode S_IFLNK, size the target's length.
    pub fn lstat(path: []const u8) Error!Stat {
        return statFlags(path, FS_PATH_NOFOLLOW);
    }

    fn statFlags(path: []const u8, flags: i32) Error!Stat {
        const r = try pathCall(FS_IPC_STAT_REQ, path, null, flags, null);
        if (r.arg0 < 0) return Error.BadResponse;
        return Stat{
            .size = @intCast(r.arg0),
            .mode = @as(u32, @bitCast(r.arg1)) & S_IFMT,
        };
    }

    /// Creates a symbolic link at `link_path` holding `target_path` verbatim.
    /// The target need not exist. An existing entry at `link_path` is
    /// `FsExists`; a filesystem with no links (FAT) is `FsUnsupported`.
    pub fn symlink(target_path: []const u8, link_path: []const u8) Error!void {
        _ = try pathCall(FS_IPC_SYMLINK_REQ, link_path, target_path, 0, null);
    }

    /// Copies the target of the symbolic link `path` into `buffer`, at most
    /// `buffer.len` bytes and with no NUL appended, and returns how many were
    /// copied. The target is read whole, so a longer one is truncated rather
    /// than refused. A path whose last component is not a link is
    /// `FsNotSymlink`.
    pub fn readLink(path: []const u8, buffer: []u8) Error!usize {
        if (buffer.len == 0) return Error.InvalidArgument;
        const r = try pathCall(FS_IPC_READLINK_REQ, path, null, 0, target[0..]);
        if (r.arg0 < 0 or @as(usize, @intCast(r.arg0)) > target.len) return Error.BadResponse;
        const take = @min(@as(usize, @intCast(r.arg0)), buffer.len);
        @memcpy(buffer[0..take], target[0..take]);
        return take;
    }

    /// Removes a file. A refusal by the backend (missing file, directory,
    /// read-only mount) fails with the error its code names.
    pub fn unlink(path: []const u8) Error!void {
        _ = try pathCall(FS_IPC_UNLINK_REQ, path, null, 0, null);
    }

    /// Creates a directory. Reports failure the same way as `unlink`.
    pub fn mkdir(path: []const u8) Error!void {
        _ = try pathCall(FS_IPC_MKDIR_REQ, path, null, 0, null);
    }

    /// Removes a directory. Reports failure the same way as `unlink`.
    pub fn rmdir(path: []const u8) Error!void {
        _ = try pathCall(FS_IPC_RMDIR_REQ, path, null, 0, null);
    }

    /// Lists the current directory into `buffer` as a NUL-terminated text blob
    /// -- one line per entry, a directory's with a trailing '/' and a symbolic
    /// link's with a trailing "/@" -- and returns its length excluding the
    /// terminator.
    ///
    /// Each READDIR writes whole lines straight into the rest of `buffer` and
    /// names the cursor the next starts at. A `buffer` too small holds the
    /// lines that fit, terminated: the chunk whose room takes not even the
    /// next line is refused `FsSpanTooSmall`, which ends the listing once a
    /// line is held and fails the call when none is. An empty `buffer` is
    /// `InvalidArgument`.
    pub fn readDir(buffer: []u8) Error!usize {
        if (buffer.len == 0) return Error.InvalidArgument;
        var done: usize = 0;
        var cursor: u32 = 0;
        while (done < buffer.len - 1) {
            const room = @min(buffer.len - 1 - done, IO_MAX);
            const req = ReaddirReq{ .cursor = cursor };
            const r = call(FS_IPC_READDIR_REQ, std.mem.asBytes(&req), buffer[done .. done + room]) catch |e| {
                if (e == Error.FsSpanTooSmall and done > 0) break;
                return e;
            };
            if (r.arg1 < 0 or @as(usize, @intCast(r.arg1)) > room or r.arg3 < 0) return Error.BadResponse;
            done += @intCast(r.arg1);
            // Done when the backend says so; a chunk that brings nothing would
            // never end the listing.
            if (r.arg3 == 0 or r.arg1 == 0) break;
            cursor = @intCast(r.arg3);
        }
        buffer[done] = 0;
        return done;
    }
};

// ---------------------------------------------------------------------------
// fmt — numeric formatting helpers that avoid std.fmt.
//
// std.fmt.bufPrint emits memory.fill / memory.copy (the WASM bulk-memory
// extension). WARP executes those, so std.fmt is usable -- these
// helpers are kept because they cost far less code size, not because std.fmt is
// unavailable.
//
// They produce the same output for the values a typical WASMOS app would
// display (integers, finite floats, error sentinel) using only basic
// arithmetic — no allocator.
// ---------------------------------------------------------------------------
pub const strconv = struct {
    /// Convert a f64 value in [0.0, 9.0] to a u8 digit with f64 comparisons
    /// alone: a chain of f64.lt, no float-to-int conversion.
    inline fn f64Digit(v: f64) u8 {
        if (v < 1.0) return 0;
        if (v < 2.0) return 1;
        if (v < 3.0) return 2;
        if (v < 4.0) return 3;
        if (v < 5.0) return 4;
        if (v < 6.0) return 5;
        if (v < 7.0) return 6;
        if (v < 8.0) return 7;
        if (v < 9.0) return 8;
        return 9;
    }

    /// Write the digits of a non-negative finite f64 integer value into buf.
    /// inline: prevents a separate WASM function type with f64 parameter from
    /// being emitted — WARP's JIT rejects function types that contain f64.
    inline fn fmtIntF64(val: f64, buf: []u8) []const u8 {
        if (val == 0.0) {
            if (buf.len > 0) {
                buf[0] = '0';
                return buf[0..1];
            }
            return buf[0..0];
        }
        var tmp: [20]u8 = undefined;
        var len: usize = 0;
        var rem = val;
        // Use manual modulo (rem - trunc(rem/10)*10) instead of @mod which
        // generates a call to a software fmod() runtime helper that produces
        // WASM function types containing f64 — rejected by WARP's JIT.
        while (rem >= 1.0 and len < 20) {
            const q = @trunc(rem / 10.0);
            tmp[len] = '0' + f64Digit(rem - q * 10.0);
            len += 1;
            rem = q;
        }
        var out: usize = 0;
        var j = len;
        while (j > 0 and out < buf.len) : (out += 1) {
            j -= 1;
            buf[out] = tmp[j];
        }
        return buf[0..out];
    }

    /// Format a finite f64 into buf with up to 8 fractional digits,
    /// trailing zeros stripped.  Returns "Error" for NaN / Inf.
    /// inline: see fmtIntF64 — prevents f64 from appearing in WASM type section.
    pub inline fn f64Buf(v: f64, buf: []u8) []const u8 {
        if (v != v or v > 1e308 or v < -1e308) return litBuf(buf, "Error");
        if (buf.len == 0) return buf[0..0];
        var pos: usize = 0;
        var val = v;
        if (val < 0.0) {
            buf[pos] = '-';
            pos += 1;
            val = -val;
        }
        if (@trunc(val) == val and val < 1e15) {
            const s = fmtIntF64(val, buf[pos..]);
            return buf[0 .. pos + s.len];
        }
        const int_f = @trunc(val);
        const si = fmtIntF64(int_f, buf[pos..]);
        pos += si.len;
        if (pos < buf.len) {
            buf[pos] = '.';
            pos += 1;
        }
        var frac = val - int_f;
        var last_nz = pos;
        var d: usize = 0;
        while (d < 8 and pos < buf.len) : (d += 1) {
            frac *= 10.0;
            const t = @trunc(frac);
            const dv = f64Digit(t);
            buf[pos] = '0' + dv;
            pos += 1;
            frac = frac - t; // manual subtraction avoids @mod / fmod
            if (dv != 0) last_nz = pos;
        }
        return buf[0..last_nz];
    }

    /// Parse a decimal string (with optional leading '-' and one '.') to f64.
    /// inline: prevents a WASM function type with (result f64) from being emitted.
    ///
    /// Parsing stops at the first character it does not recognise and there is
    /// no failure channel: a leading '+', an exponent, or leading whitespace
    /// all end the parse, and an unparsable string yields 0. Digits are
    /// accumulated with repeated multiply-add, so long inputs lose precision.
    pub inline fn parseF64(s: []const u8) f64 {
        var neg = false;
        var i: usize = 0;
        if (i < s.len and s[i] == '-') {
            neg = true;
            i += 1;
        }
        var int_part: f64 = 0;
        while (i < s.len and s[i] >= '0' and s[i] <= '9') : (i += 1)
            int_part = int_part * 10 + @as(f64, @floatFromInt(s[i] - '0'));
        var frac: f64 = 0;
        if (i < s.len and s[i] == '.') {
            i += 1;
            var place: f64 = 0.1;
            while (i < s.len and s[i] >= '0' and s[i] <= '9') : (i += 1) {
                frac += @as(f64, @floatFromInt(s[i] - '0')) * place;
                place *= 0.1;
            }
        }
        const result = int_part + frac;
        return if (neg) -result else result;
    }

    /// Copy a string literal into buf without using std.fmt.
    /// Truncates silently to buf.len and returns the prefix actually written;
    /// no NUL terminator is added.
    pub fn litBuf(buf: []u8, lit: []const u8) []const u8 {
        const n = if (lit.len < buf.len) lit.len else buf.len;
        var i: usize = 0;
        while (i < n) : (i += 1) buf[i] = lit[i];
        return buf[0..n];
    }
};
