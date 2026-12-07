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
/// From then on the vt raises VT_PTY_DIRTY when the grid changes; the terminal
/// answers with VT_PTY_FETCH, copies the grid out of its buffer once the reply
/// arrives, and repaints. One fetch is in flight at a time, and a DIRTY that
/// arrives during one is served by another fetch after it.
///
/// Every cell is drawn in the monospaced face (FONT_ID_ROBOTO_MONO), one glyph
/// per cell, so the window's text cache holds one small run per distinct
/// character rather than one per distinct line.
///
/// A key pressed in the window becomes the bytes a serial terminal would send
/// (keys.zig), queued here and fed to the slot with VT_PTY_INPUT, one request
/// at a time: the vt reads the request's bytes before it replies, so the input
/// buffer is rewritten only between requests. A request the vt takes in part
/// leaves the rest queued for the next one. The queue holds INPUT_QUEUE bytes;
/// a key that does not fit is dropped, as the vt drops input into a full queue.
///
/// The session ends when the shell exits, when the window is closed, when the
/// vt ends (the slot ends with it), or when a step fails. The terminal then
/// closes the slot (VT_PTY_CLOSE), which hangs up the shell if it still runs,
/// and the window. Processes the shell started keep running; what they print
/// names a slot the vt no longer has and is dropped (doc 19, "Close"). The
/// vt also closes the slot when this process ends, so the explicit close only
/// makes it immediate.
///
/// The terminal owns both transfer buffers it uses, as the client of every
/// exchange (docs/architecture/12-dma-transfers.md): the grid buffer is lent to
/// the vt READ|WRITE for the life of the slot, the spawn descriptor to the
/// process manager READ|WRITE for one request. Releasing a buffer revokes the
/// grant.
const std = @import("std");
const wasmos = @import("wasmos.zig");
const libui = @import("libui.zig");
const imp = @import("wasmos_imports.zig");
const op = @import("wasmos_opcodes.zig");
const abi = @import("wasmos_constants.zig");
const grid = @import("grid.zig");
const keys = @import("keys.zig");

// ---------------------------------------------------------------------------
// Wire layouts (vt_pty.h, wasmos_driver_abi.h; the grid's are in grid.zig)
// ---------------------------------------------------------------------------

/// vt_pty_input_t: the slot and the number of bytes that follow it.
const InputHeader = extern struct {
    slot: u32,
    len: u32,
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
    if (@sizeOf(InputHeader) != 8) @compileError("InputHeader must match vt_pty_input_t");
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

/// font_ipc.h FONT_ID_ROBOTO_MONO, at FONT_PX pixels: the cell height.
const FONT_ID_ROBOTO_MONO: i32 = 2;
const FONT_PX: i32 = 16;

/// The root panel's inset around the canvas (libui's default padding).
const ROOT_PAD: i32 = 8;

/// The window is sized for the grid at the estimated cell width; the face's
/// measured advance replaces the estimate once it is open.
const CANVAS_W: i32 = @as(i32, COLS) * grid.cellWidth(0, FONT_PX);
const CANVAS_H: i32 = @as(i32, ROWS) * FONT_PX;
const WINDOW_W: i32 = CANVAS_W + 2 * ROOT_PAD;
const WINDOW_H: i32 = CANVAS_H + 2 * ROOT_PAD;

const COLOR_BG: u32 = grid.palette[0];
/// The block cursor; the glyph under it is drawn in the cell's background.
const COLOR_CURSOR: u32 = 0xFFC0C0C0;

/// Most bytes one VT_PTY_INPUT carries: the vt takes at most one input queue
/// (256 bytes) per request.
const INPUT_MAX: usize = 256;
/// Keyed bytes not yet taken by the vt.
const INPUT_QUEUE: usize = 1024;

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
/// Set when the session ended because something failed rather than because
/// the shell exited or the window was closed; the exit status reports it.
var g_failed = false;

/// The last fetched grid, read out of the grid buffer after each FETCH reply.
var g_header: grid.Header = undefined;
var g_cells: [@as(usize, COLS) * ROWS]grid.Cell = [_]grid.Cell{.{}} ** (@as(usize, COLS) * ROWS);
var g_have_grid = false;
var g_fetching = false;
var g_refetch = false;

var g_input_bid: i32 = 0;
var g_input_queue: [INPUT_QUEUE]u8 = undefined;
var g_input_len: usize = 0;
var g_input_sending = false;

var g_face: ?*libui.Face = null;
/// The face's measured advance, 0 until the face has drawn a glyph.
var g_cell_w: i32 = 0;

fn log(comptime fmt: []const u8, args: anytype) void {
    _ = wasmos.stdlib.println("[terminal] " ++ fmt, args) catch {};
}

/// End the session: report why, then close the window, which ends the
/// process and with it the slot.
fn fail(comptime what: []const u8, status: i32) void {
    log(what ++ " failed: {d}", .{status});
    g_failed = true;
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
        g_failed = true;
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
    const size: i32 = @sizeOf(grid.Header) + @as(i32, COLS) * @as(i32, ROWS) * @sizeOf(grid.Cell);
    g_grid_bid = imp.xfer_buffer_acquire(size);
    if (g_grid_bid <= 0) {
        fail("grid buffer acquire", g_grid_bid);
        return;
    }
    const header = grid.Header{
        .magic = grid.MAGIC,
        .version = grid.VERSION,
        .header_size = @sizeOf(grid.Header),
        .cols = COLS,
        .rows = ROWS,
    };
    const wrote = imp.xfer_buffer_write(g_grid_bid, @intCast(@intFromPtr(&header)), @sizeOf(grid.Header), 0);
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
    g_input_bid = imp.xfer_buffer_acquire(@intCast(@sizeOf(InputHeader) + INPUT_MAX));
    if (g_input_bid <= 0) {
        fail("input buffer acquire", g_input_bid);
        return;
    }
    const lent = imp.xfer_buffer_borrow(g_vt_ep, g_input_bid, BUFFER_GRANT_READ);
    if (lent < 0) {
        fail("input buffer lend", lent);
        return;
    }
    fetch();
    spawnShell();
}

/// A key in the canvas: queue its bytes and send them.
fn onKey(ctx: *anyopaque, id: i32, key: u32, flags: u32, user: ?*anyopaque) callconv(.c) void {
    _ = ctx;
    _ = id;
    _ = user;
    var buf: [4]u8 = undefined;
    const bytes = keys.bytesFor(key, flags, &buf);
    if (bytes.len == 0 or g_input_len + bytes.len > INPUT_QUEUE) return;
    @memcpy(g_input_queue[g_input_len .. g_input_len + bytes.len], bytes);
    g_input_len += bytes.len;
    sendInput();
}

/// Feed the queued bytes to the slot, unless a request is already in flight
/// (its reply sends the rest) or the session has no input buffer yet.
fn sendInput() void {
    if (g_input_sending or g_input_len == 0 or g_input_bid <= 0 or g_slot < 0) return;
    const n: usize = @min(g_input_len, INPUT_MAX);
    const header = InputHeader{ .slot = @bitCast(g_slot), .len = @intCast(n) };
    if (imp.xfer_buffer_write(g_input_bid, @intCast(@intFromPtr(&header)), @sizeOf(InputHeader), 0) < 0 or
        imp.xfer_buffer_write(g_input_bid, @intCast(@intFromPtr(&g_input_queue)), @intCast(n), @sizeOf(InputHeader)) < 0)
    {
        fail("input write", -1);
        return;
    }
    const size: i32 = @intCast(@sizeOf(InputHeader) + n);
    if (!send(g_vt_ep, op.VT_PTY_INPUT_REQ, .{ g_input_bid, 0, size, 0 }, onInputTaken)) {
        fail("VT_PTY_INPUT send", -1);
        return;
    }
    g_input_sending = true;
}

/// VT_PTY_INPUT's reply: arg0 = bytes taken. A full input queue takes none;
/// the bytes stay queued and go with the next key or the next grid change
/// (the shell draining its input echoes, which dirties the grid).
fn onInputTaken(user: ?*anyopaque, msg: *const libui.IpcMessage) callconv(.c) void {
    _ = user;
    g_input_sending = false;
    if (msg.type != op.VT_IPC_RESP) {
        fail("VT_PTY_INPUT", msg.arg0);
        return;
    }
    const taken: usize = @min(@as(usize, @intCast(@max(msg.arg0, 0))), g_input_len);
    if (taken == 0) return;
    const rest = g_input_len - taken;
    if (rest != 0) std.mem.copyForwards(u8, g_input_queue[0..rest], g_input_queue[taken..g_input_len]);
    g_input_len = rest;
    sendInput();
}

/// VT_PTY_DIRTY: arg0=slot. Edge-triggered, so every one is answered.
fn onDirty(user: ?*anyopaque, msg: *const libui.IpcMessage) callconv(.c) void {
    _ = user;
    if (msg.arg0 == g_slot) {
        fetch();
        sendInput();
    }
}

/// Ask the vt to copy the grid into its buffer, or, with a fetch already in
/// flight, to fetch again once it is answered.
fn fetch() void {
    if (g_slot < 0) return;
    if (g_fetching) {
        g_refetch = true;
        return;
    }
    if (!send(g_vt_ep, op.VT_PTY_FETCH_REQ, .{ g_slot, 0, 0, 0 }, onFetched)) {
        fail("VT_PTY_FETCH send", -1);
        return;
    }
    g_fetching = true;
}

/// The vt has written the grid into the buffer and will not touch it again
/// until the next FETCH, so it is read out now and painted from the copy.
fn onFetched(user: ?*anyopaque, msg: *const libui.IpcMessage) callconv(.c) void {
    _ = user;
    g_fetching = false;
    if (msg.type != op.VT_IPC_RESP) {
        fail("VT_PTY_FETCH", msg.arg0);
        return;
    }
    const read_header = imp.xfer_buffer_read(g_grid_bid, @intCast(@intFromPtr(&g_header)), @sizeOf(grid.Header), 0);
    const read_cells = imp.xfer_buffer_read(
        g_grid_bid,
        @intCast(@intFromPtr(&g_cells)),
        @intCast(@sizeOf(@TypeOf(g_cells))),
        @sizeOf(grid.Header),
    );
    if (read_header < 0 or read_cells < 0) {
        fail("grid read", if (read_header < 0) read_header else read_cells);
        return;
    }
    g_have_grid = true;
    g_ui.markDirty();
    if (g_refetch) {
        g_refetch = false;
        fetch();
    }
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
    g_shell_pid = 0;
    closeSlot();
    g_ui.requestClose();
}

/// Close the slot, once. An intent, because the vt answers -- and serves --
/// only a request that carries a request id; nothing waits for the answer,
/// since the session is over either way and the vt closes the slot by itself
/// when this process ends.
fn closeSlot() void {
    if (g_slot < 0 or g_vt_ep < 0) return;
    _ = send(g_vt_ep, op.VT_PTY_CLOSE_REQ, .{ g_slot, 0, 0, 0 }, onSlotClosed);
    g_slot = -1;
}

fn onSlotClosed(user: ?*anyopaque, msg: *const libui.IpcMessage) callconv(.c) void {
    _ = user;
    _ = msg;
}

/// A hangup of the vt: the slot ended with it.
fn onHangup(ctx: *anyopaque, msg: *const libui.IpcMessage) callconv(.c) void {
    _ = ctx;
    if (g_vt_ep >= 0 and msg.arg0 == g_vt_ep) fail("vt ended; session", 0);
}

/// Paint the last fetched grid: per row, the background in runs of one colour,
/// then one glyph per non-blank cell (bold struck twice, a pixel apart), then
/// the cursor as a block with its cell's glyph drawn over it in the
/// background colour.
fn onPaint(ctx: *anyopaque, id: i32, bounds: libui.Rect, clip: libui.Rect, user: ?*anyopaque) callconv(.c) void {
    _ = id;
    _ = user;
    var ui = libui.Context.fromHandle(ctx);
    ui.fill(bounds.x, bounds.y, bounds.w, bounds.h, COLOR_BG, clip);
    if (!g_have_grid) return;
    if (g_face == null) g_face = ui.fontFace(FONT_ID_ROBOTO_MONO, FONT_PX);
    const face = g_face;
    if (g_cell_w == 0) g_cell_w = ui.measureText(face, "M");
    const cw = grid.cellWidth(g_cell_w, FONT_PX);
    const ch = ui.facePx(face);

    var glyph: [5]u8 = undefined;
    for (0..ROWS) |r| {
        const row = g_cells[r * COLS .. (r + 1) * COLS];
        const y = bounds.y + @as(i32, @intCast(r)) * ch;
        var c: usize = 0;
        while (c < COLS) {
            const n = grid.bgRun(row, c);
            if ((row[c].bg & 0xF) != 0) {
                ui.fill(bounds.x + @as(i32, @intCast(c)) * cw, y, @as(i32, @intCast(n)) * cw, ch, grid.color(row[c].bg), clip);
            }
            c += n;
        }
        for (row, 0..) |cell, col| {
            if (grid.isBlank(cell.ch)) continue;
            const text = grid.encodeUtf8(cell.ch, &glyph);
            if (text.len == 0) continue;
            const x = bounds.x + @as(i32, @intCast(col)) * cw;
            ui.drawText(face, x, y, text.ptr, grid.color(cell.fg), clip);
            if ((cell.attr & grid.ATTR_BOLD) != 0) ui.drawText(face, x + 1, y, text.ptr, grid.color(cell.fg), clip);
        }
    }

    if ((g_header.flags & grid.CURSOR_VISIBLE) != 0 and g_header.cursor_col < COLS and g_header.cursor_row < ROWS) {
        const x = bounds.x + @as(i32, g_header.cursor_col) * cw;
        const y = bounds.y + @as(i32, g_header.cursor_row) * ch;
        ui.fill(x, y, cw, ch, COLOR_CURSOR, clip);
        const cell = g_cells[@as(usize, g_header.cursor_row) * COLS + g_header.cursor_col];
        if (!grid.isBlank(cell.ch)) {
            const text = grid.encodeUtf8(cell.ch, &glyph);
            if (text.len != 0) ui.drawText(face, x, y, text.ptr, grid.color(cell.bg), clip);
        }
    }
}

// ---------------------------------------------------------------------------
// Entry point
// ---------------------------------------------------------------------------

/// Open the window, build its canvas and run until the session ends. Returns
/// 0 after a clean close (the shell exited or the window was closed), 1 when
/// the window could not be set up, a session step failed, or the window ended
/// abnormally.
pub fn main() u8 {
    g_proc_ep = wasmos.startup.arg(0);
    g_ui = libui.Context.open(g_proc_ep, WINDOW_W, WINDOW_H, onReady, null) catch return 1;
    g_ui.setTitle("Terminal");
    g_ui.setHangupCallback(onHangup);

    const root = g_ui.rootId();
    g_ui.style(root, .{ .bg = COLOR_BG });
    const canvas = g_ui.createCanvas() catch return 1;
    g_ui.style(canvas, .{ .bg = COLOR_BG, .preferred_h = CANVAS_H });
    _ = g_ui.setCanvas(canvas, onPaint, onKey, null);
    g_ui.appendChild(root, canvas);
    _ = g_ui.focus(canvas);

    if (g_ui.eventLoop().register(op.PROC_IPC_CHILD_EXITED, onChildExited, null) != 0 or
        g_ui.eventLoop().register(op.VT_PTY_DIRTY, onDirty, null) != 0) return 1;

    const status = g_ui.run();
    closeSlot();
    if (g_input_bid > 0) _ = imp.xfer_buffer_release(g_input_bid);
    if (g_grid_bid > 0) _ = imp.xfer_buffer_release(g_grid_bid);
    g_ui.deinit();
    return if (status == 0 and !g_failed) 0 else 1;
}
