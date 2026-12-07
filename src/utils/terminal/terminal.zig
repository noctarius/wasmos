/// terminal.zig — graphical terminal: a libui window hosting a shell on a vt
/// pseudo slot.
///
/// The vt keeps the session's emulation (escape parsing, line discipline,
/// cell grid); this app is the slot's master: it opens the slot, lends it a
/// grid buffer, starts `cli.wap` pinned to it, and renders the grid in a
/// canvas. The protocol is docs/architecture/19-virtual-terminal.md, "Pseudo
/// Slots"; the buffer layouts are src/libc/include/wasmos/vt_pty.h, mirrored
/// below.
///
/// Every exchange is an intent on the window's own loop, sent from the
/// window's endpoint, so one park serves the compositor, the font service,
/// the vt and the process manager; nothing here waits for a reply. The steps
/// run in order, each from the previous one's answer:
///
///   window ready -> watch "vt" -> VT_PTY_OPEN -> VT_PTY_ATTACH (grid)
///     -> PROC_IPC_SPAWN_WATCHED (cli.wap, tty = slot)
///
/// The window closes when the shell exits, when the vt ends (the slot ends
/// with it), or when a step fails. Closing the window ends this process, and
/// the vt closes the slot then, which hangs up the shell.
///
/// The terminal owns both transfer buffers it uses, as the client of every
/// exchange (docs/architecture/12-dma-transfers.md): the grid buffer is lent to
/// the vt READ|WRITE for the life of the slot, the spawn descriptor to the
/// process manager READ|WRITE for one request. Releasing a buffer revokes the
/// grant.
const wasmos = @import("wasmos.zig");
const libui = @import("libui.zig");
const imp = @import("wasmos_imports.zig");
const op = @import("wasmos_opcodes.zig");
const abi = @import("wasmos_constants.zig");

// ---------------------------------------------------------------------------
// Wire layouts (src/libc/include/wasmos/vt_pty.h, wasmos_driver_abi.h)
// ---------------------------------------------------------------------------

const VT_PTY_GRID_MAGIC: u32 = 0x59545056; // "VPTY"
const VT_PTY_GRID_VERSION: u32 = 1;

/// vt_pty_grid_header_t: the master writes magic..rows before VT_PTY_ATTACH;
/// the vt writes the rest during each VT_PTY_FETCH.
const GridHeader = extern struct {
    magic: u32,
    version: u32,
    header_size: u32,
    cols: u16,
    rows: u16,
    cursor_col: u16 = 0,
    cursor_row: u16 = 0,
    flags: u32 = 0,
    generation: u32 = 0,
};

/// vt_pty_cell_t.
const Cell = extern struct {
    ch: u32,
    fg: u8,
    bg: u8,
    attr: u8,
    _pad: u8,
};

/// wasmos_spawn_watch_dep_t.
const SpawnDep = extern struct {
    strength: u8,
    kind: u8,
    name_len: u8,
    reserved0: u8,
    name: [abi.SPAWN_WATCH_DEP_NAME_MAX]u8,
};

/// wasmos_spawn_watch_desc_t: the request fields, then what the process
/// manager writes back (pid, app flags, the child's dependencies).
const SpawnDesc = extern struct {
    version: u32,
    notify_endpoint: u32,
    tty: u32,
    path_off: u32,
    path_len: u32,
    args_off: u32 = 0,
    args_len: u32 = 0,
    caps_off: u32 = 0,
    caps_len: u32 = 0,
    flags: u32 = 0,
    pid: u32 = 0,
    app_flags: u32 = 0,
    dep_count: u32 = 0,
    reserved1: u32 = 0,
    deps: [abi.SPAWN_WATCH_DEPS_MAX]SpawnDep = undefined,
};

comptime {
    if (@sizeOf(GridHeader) != 28) @compileError("GridHeader must match vt_pty_grid_header_t");
    if (@sizeOf(Cell) != 8) @compileError("Cell must match vt_pty_cell_t");
    if (@sizeOf(SpawnDesc) != 56 + abi.SPAWN_WATCH_DEPS_MAX * @sizeOf(SpawnDep))
        @compileError("SpawnDesc must match wasmos_spawn_watch_desc_t");
}

const BUFFER_GRANT_READ: i32 = 0x1;
const BUFFER_GRANT_WRITE: i32 = 0x2;

// ---------------------------------------------------------------------------
// Session state
// ---------------------------------------------------------------------------

/// The shell the terminal hosts.
const SHELL_PATH = "/boot/system/services/cli.wap";

/// Grid geometry the slot is laid out to.
const COLS: u16 = 80;
const ROWS: u16 = 24;

const WINDOW_W: i32 = 660;
const WINDOW_H: i32 = 420;

const COLOR_BG: u32 = 0xFF101418;

/// Callbacks are C function pointers and cannot capture, so the session lives
/// at module scope; there is one per process.
var g_ui: libui.Context = undefined;
var g_proc_ep: i32 = -1;
var g_vt_ep: i32 = -1;
/// The pseudo slot: a 32-bit id carried in an argument word's bits.
var g_slot: i32 = -1;
var g_grid_bid: i32 = 0;
var g_spawn_bid: i32 = 0;
var g_shell_pid: i32 = 0;

fn log(comptime fmt: []const u8, args: anytype) void {
    _ = wasmos.stdlib.println("[terminal] " ++ fmt, args) catch {};
}

/// End the session: report why, then close the window, which ends the
/// process and with it the slot.
fn fail(comptime what: []const u8, status: i32) void {
    log(what ++ " failed: {d}", .{status});
    g_ui.requestClose();
}

fn send(dest: i32, msg_type: i32, args: [4]i32, on_reply: libui.MessageFn) bool {
    return g_ui.eventLoop().intentSend(dest, g_ui.eventEndpoint(), msg_type, args, on_reply, null, null) == 0;
}

// ---------------------------------------------------------------------------
// Steps
// ---------------------------------------------------------------------------

fn onReady(ctx: *anyopaque, status: i32, user: ?*anyopaque) callconv(.c) void {
    _ = ctx;
    _ = user;
    if (status != 0) {
        log("window open failed: {d}", .{status});
        return;
    }
    if (!g_ui.watchService("vt", onVtBound, onVtWatchFailed, null)) fail("vt watch", -1);
}

fn onVtWatchFailed(user: ?*anyopaque, watch: *anyopaque, status: i32) callconv(.c) void {
    _ = user;
    _ = watch;
    fail("vt watch", status);
}

/// The vt's name is bound. A second bind means the vt was restarted, and the
/// slot this session ran on ended with its predecessor.
fn onVtBound(user: ?*anyopaque, watch: *anyopaque, endpoint: i32) callconv(.c) void {
    _ = user;
    _ = watch;
    if (g_vt_ep >= 0) {
        fail("vt restarted; session", 0);
        return;
    }
    g_vt_ep = endpoint;
    // The vt owes this endpoint its end only once it has sent here; until the
    // OPEN reply, the await is what reports it.
    _ = imp.ipc_peer_await(g_ui.eventEndpoint(), g_vt_ep);
    if (!send(g_vt_ep, op.VT_PTY_OPEN_REQ, .{ 0, 0, 0, 0 }, onPtyOpened)) fail("VT_PTY_OPEN send", -1);
}

fn onPtyOpened(user: ?*anyopaque, msg: *const libui.IpcMessage) callconv(.c) void {
    _ = user;
    if (msg.type != op.VT_IPC_RESP) {
        fail("VT_PTY_OPEN", msg.arg0);
        return;
    }
    g_slot = msg.arg0;
    const size: i32 = @sizeOf(GridHeader) + @as(i32, COLS) * @as(i32, ROWS) * @sizeOf(Cell);
    g_grid_bid = imp.xfer_buffer_acquire(size);
    if (g_grid_bid <= 0) {
        fail("grid buffer acquire", g_grid_bid);
        return;
    }
    const header = GridHeader{
        .magic = VT_PTY_GRID_MAGIC,
        .version = VT_PTY_GRID_VERSION,
        .header_size = @sizeOf(GridHeader),
        .cols = COLS,
        .rows = ROWS,
    };
    const wrote = imp.xfer_buffer_write(g_grid_bid, @intCast(@intFromPtr(&header)), @sizeOf(GridHeader), 0);
    if (wrote < 0) {
        fail("grid header write", wrote);
        return;
    }
    const lent = imp.xfer_buffer_borrow(g_vt_ep, g_grid_bid, BUFFER_GRANT_READ | BUFFER_GRANT_WRITE);
    if (lent < 0) {
        fail("grid buffer lend", lent);
        return;
    }
    if (!send(g_vt_ep, op.VT_PTY_ATTACH_REQ, .{ g_slot, g_grid_bid, 0, 0 }, onPtyAttached))
        fail("VT_PTY_ATTACH send", -1);
}

fn onPtyAttached(user: ?*anyopaque, msg: *const libui.IpcMessage) callconv(.c) void {
    _ = user;
    if (msg.type != op.VT_IPC_RESP) {
        fail("VT_PTY_ATTACH", msg.arg0);
        return;
    }
    spawnShell();
}

/// Start the shell pinned to the slot, watched from this window's endpoint:
/// its exit arrives there as PROC_IPC_CHILD_EXITED.
fn spawnShell() void {
    const path_off: u32 = @sizeOf(SpawnDesc);
    const size: i32 = @intCast(path_off + SHELL_PATH.len + 1);
    g_spawn_bid = imp.xfer_buffer_acquire(size);
    if (g_spawn_bid <= 0) {
        fail("spawn buffer acquire", g_spawn_bid);
        return;
    }
    const desc = SpawnDesc{
        .version = abi.SPAWN_WATCH_DESC_VERSION,
        .notify_endpoint = @intCast(g_ui.eventEndpoint()),
        // A pin is encoded as slot + 1; 0 lets the process manager pick.
        .tty = @as(u32, @bitCast(g_slot)) + 1,
        .path_off = path_off,
        .path_len = SHELL_PATH.len,
    };
    const path: [SHELL_PATH.len + 1]u8 = (SHELL_PATH ++ "\x00").*;
    if (imp.xfer_buffer_write(g_spawn_bid, @intCast(@intFromPtr(&desc)), @sizeOf(SpawnDesc), 0) < 0 or
        imp.xfer_buffer_write(g_spawn_bid, @intCast(@intFromPtr(&path)), path.len, @intCast(path_off)) < 0)
    {
        releaseSpawnBuffer();
        fail("spawn descriptor write", -1);
        return;
    }
    const lent = imp.xfer_buffer_borrow(g_proc_ep, g_spawn_bid, BUFFER_GRANT_READ | BUFFER_GRANT_WRITE);
    if (lent < 0) {
        releaseSpawnBuffer();
        fail("spawn buffer lend", lent);
        return;
    }
    if (!send(g_proc_ep, op.PROC_IPC_SPAWN_WATCHED, .{ g_spawn_bid, 0, size, 0 }, onShellSpawned)) {
        releaseSpawnBuffer();
        fail("PROC_IPC_SPAWN_WATCHED send", -1);
    }
}

fn releaseSpawnBuffer() void {
    if (g_spawn_bid > 0) _ = imp.xfer_buffer_release(g_spawn_bid);
    g_spawn_bid = 0;
}

fn onShellSpawned(user: ?*anyopaque, msg: *const libui.IpcMessage) callconv(.c) void {
    _ = user;
    releaseSpawnBuffer();
    if (msg.type != op.PROC_IPC_RESP) {
        fail("shell spawn", msg.arg1);
        return;
    }
    g_shell_pid = msg.arg0;
    log("session on slot {d}, shell pid {d}", .{ g_slot, g_shell_pid });
}

/// PROC_IPC_CHILD_EXITED: arg0=pid arg1=status. The shell ending ends the
/// session.
fn onChildExited(user: ?*anyopaque, msg: *const libui.IpcMessage) callconv(.c) void {
    _ = user;
    if (msg.arg0 != g_shell_pid) return;
    log("shell exited: {d}", .{msg.arg1});
    g_ui.requestClose();
}

/// A hangup of the vt: the slot ended with it.
fn onHangup(ctx: *anyopaque, msg: *const libui.IpcMessage) callconv(.c) void {
    _ = ctx;
    if (g_vt_ep >= 0 and msg.arg0 == g_vt_ep) fail("vt ended; session", 0);
}

fn onPaint(ctx: *anyopaque, id: i32, bounds: libui.Rect, clip: libui.Rect, user: ?*anyopaque) callconv(.c) void {
    _ = id;
    _ = user;
    var ui = libui.Context.fromHandle(ctx);
    ui.fill(bounds.x, bounds.y, bounds.w, bounds.h, COLOR_BG, clip);
}

// ---------------------------------------------------------------------------
// Entry point
// ---------------------------------------------------------------------------

/// Open the window, build its canvas and run until the session ends. Returns
/// 0 after a clean close, 1 when the window could not be set up or ended
/// abnormally.
pub fn main() u8 {
    g_proc_ep = wasmos.startup.arg(0);
    g_ui = libui.Context.open(g_proc_ep, WINDOW_W, WINDOW_H, onReady, null) catch return 1;
    g_ui.setTitle("Terminal");
    g_ui.setHangupCallback(onHangup);

    const root = g_ui.rootId();
    g_ui.style(root, .{ .bg = COLOR_BG });
    const canvas = g_ui.createCanvas() catch return 1;
    g_ui.style(canvas, .{ .bg = COLOR_BG, .preferred_h = WINDOW_H });
    _ = g_ui.setCanvas(canvas, onPaint, null, null);
    g_ui.appendChild(root, canvas);
    _ = g_ui.focus(canvas);

    if (g_ui.eventLoop().register(op.PROC_IPC_CHILD_EXITED, onChildExited, null) != 0) return 1;

    const status = g_ui.run();
    if (g_grid_bid > 0) _ = imp.xfer_buffer_release(g_grid_bid);
    g_ui.deinit();
    return if (status == 0) 0 else 1;
}
