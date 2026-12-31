/// terminal.zig — graphical terminal: a libui window hosting a shell on a vt
/// pseudo slot.
///
/// The terminal is the slot's master and its screen. The vt keeps the slot's
/// line discipline and passes the shell's output on as bytes; the terminal
/// runs the emulator (libterm.wlp, through libterm.zig), keeps the scrollback,
/// and renders the cells in a canvas. The protocol is
/// docs/architecture/19-virtual-terminal.md, "Pseudo Slots"; the descriptor
/// layouts are src/libc/include/wasmos/vt_pty.h, mirrored below.
///
/// Every exchange is an intent on the window's own loop, sent from the
/// window's endpoint, so one park serves the compositor, the font service,
/// the vt and the process manager; nothing here waits for a reply. The steps
/// run in order, each from the previous one's answer:
///
///   window ready -> watch "vt" -> VT_PTY_OPEN -> VT_PTY_STREAM (ring, doorbell)
///     -> VT_PTY_WINSIZE + PROC_IPC_SPAWN_WATCHED (cli.wap, tty = slot)
///
/// Output: the terminal owns a transfer buffer holding a byte ring
/// (wasmos/ringbuf.h) it initialised as the consumer and lent the vt
/// READ|WRITE, and a notification endpoint it granted the vt. The vt writes
/// the slot's output into the ring and rings the endpoint; the loop's
/// doorbell drains the ring into the terminal and repaints. A drain that
/// finds the vt waiting for room (the ring's space wait) rings the vt's
/// notification endpoint, the STREAM reply's arg0, so output the vt held back
/// moves on.
///
/// The grid fills the canvas with whole cells. A paint that finds the canvas
/// holding a different grid (the window was resized, or the face's measured
/// advance replaced the estimate the window was sized by) resizes the
/// terminal and tells the vt the slot's new window size (VT_PTY_WINSIZE),
/// which programs on the slot read with VT_IPC_GET_WINSIZE_REQ. A geometry
/// the terminal cannot take keeps the current grid until the canvas changes.
///
/// Every cell is drawn in a monospaced face (FONT_ID_ROBOTO_MONO), one glyph
/// per cell, so the window's text cache holds one small run per distinct
/// character rather than one per distinct line. The face is chosen by the
/// cell's glyph style (bold, italic; STYLE_FONTS); its colours and decorations
/// follow wasmos/term_cell.h ("Drawing"): direct colours as they are, palette
/// colours and the defaults from the theme in grid.zig.
///
/// Shift+Page Up and Shift+Page Down page through the output that scrolled off
/// the screen, and the mouse wheel moves through it WHEEL_LINES lines a notch.
/// The terminal keeps SCROLLBACK lines; the view counts lines back from the
/// live screen and stops at the oldest one kept, so output arriving while it
/// is paged back moves what it shows. A key that types anything returns it to
/// the live screen first.
///
/// A key pressed in the window becomes bytes (keys.zig): the cursor and
/// editing keys through the emulator (wasmos_term_key), which encodes them as
/// the program's modes ask, anything else directly. They join the emulator's
/// own answers to the program (device attributes, cursor position reports) in
/// one queue, fed to the slot with VT_PTY_INPUT, one request at a time: the
/// vt reads the request's bytes before it replies, so the input region is
/// rewritten only between requests. A request the vt takes in part leaves the
/// rest queued for the next one. The queue holds INPUT_QUEUE bytes; bytes that
/// do not fit are dropped, as the vt drops input into a full queue.
///
/// The session ends when the shell exits, when the window is closed, when the
/// vt ends (the slot ends with it), or when a step fails. The terminal then
/// closes the slot (VT_PTY_CLOSE), which hangs up the shell if it still runs,
/// and the window. Processes the shell started keep running; what they print
/// names a slot the vt no longer has and is dropped (doc 19, "Close"). The
/// vt also closes the slot when this process ends, so the explicit close only
/// makes it immediate.
///
/// The terminal owns every transfer buffer it uses, as the client of every
/// exchange (docs/architecture/12-dma-transfers.md): the control buffer (the
/// input, window-size and stream descriptors) is lent to the vt READ and the
/// ring buffer READ|WRITE for the life of the slot, the spawn descriptor to
/// the process manager READ|WRITE for one request. Releasing a buffer revokes
/// the grant.
const std = @import("std");
const wasmos = @import("wasmos.zig");
const libui = @import("libui.zig");
const libterm = @import("libterm.zig");
const ringbuf = @import("ringbuf.zig");
const imp = @import("wasmos_imports.zig");
const op = @import("wasmos_opcodes.zig");
const abi = @import("wasmos_constants.zig");
const errs = @import("wasmos_status.zig");
const grid = @import("grid.zig");
const keys = @import("keys.zig");

// keys.zig answers with libterm's keysyms and modifier bits; it keeps its own
// copies so its host test needs no libterm, and they must stay libterm's.
comptime {
    const pairs = [_][2]u32{
        .{ keys.TERM_KEY_HOME, libterm.key_home },
        .{ keys.TERM_KEY_LEFT, libterm.key_left },
        .{ keys.TERM_KEY_UP, libterm.key_up },
        .{ keys.TERM_KEY_RIGHT, libterm.key_right },
        .{ keys.TERM_KEY_DOWN, libterm.key_down },
        .{ keys.TERM_KEY_PAGE_UP, libterm.key_page_up },
        .{ keys.TERM_KEY_PAGE_DOWN, libterm.key_page_down },
        .{ keys.TERM_KEY_END, libterm.key_end },
        .{ keys.TERM_KEY_INSERT, libterm.key_insert },
        .{ keys.TERM_KEY_DELETE, libterm.key_delete },
        .{ keys.TERM_MOD_SHIFT, libterm.mod_shift },
        .{ keys.TERM_MOD_CTRL, libterm.mod_ctrl },
    };
    for (pairs) |p| {
        if (p[0] != p[1]) @compileError("keys.zig and libterm.zig disagree on a key or modifier");
    }
}

// ---------------------------------------------------------------------------
// Wire layouts (vt_pty.h, wasmos_driver_abi.h)
// ---------------------------------------------------------------------------

/// vt_pty_input_t: the slot and the number of bytes that follow it.
const InputHeader = extern struct {
    slot: u32,
    len: u32,
};

/// vt_pty_stream_t.
const StreamDesc = extern struct {
    version: u32,
    slot: u32,
    ring_buffer: i32,
    ring_bytes: u32,
    doorbell: i32,
};

/// vt_pty_winsize_t.
const Winsize = extern struct {
    slot: u32,
    cols: u16,
    rows: u16,
};

/// VT_PTY_STREAM_VERSION.
const STREAM_VERSION: u32 = 1;

/// wasmos_spawn_watch_dep_t.
const SpawnDep = extern struct {
    strength: u8,
    kind: u8,
    name_len: u8,
    reserved0: u8,
    name: [abi.SPAWN_WATCH_DEP_NAME_MAX]u8,
};

/// wasmos_spawn_watch_desc_t: the request fields, then what the process
/// manager writes back (pid, app flags, the child's dependencies), then the
/// cause chain it writes on failure, zeroed here so an untouched one reads as
/// empty.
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
    cap_limit: u32 = 0,
    pid: u32 = 0,
    app_flags: u32 = 0,
    dep_count: u32 = 0,
    deps: [abi.SPAWN_WATCH_DEPS_MAX]SpawnDep = undefined,
    error_flags: u32 = 0,
    error_chain: [errs.WASMOS_ERR_CHAIN_DEPTH]errs.Frame = @splat(.{ .domain = 0, .code = 0, .origin = 0 }),
};

comptime {
    if (@sizeOf(InputHeader) != 8) @compileError("InputHeader must match vt_pty_input_t");
    if (@sizeOf(StreamDesc) != 20) @compileError("StreamDesc must match vt_pty_stream_t");
    if (@sizeOf(Winsize) != 8) @compileError("Winsize must match vt_pty_winsize_t");
    if (@sizeOf(SpawnDesc) != 56 + abi.SPAWN_WATCH_DEPS_MAX * @sizeOf(SpawnDep) + 36)
        @compileError("SpawnDesc must match wasmos_spawn_watch_desc_t");
    if (@sizeOf(grid.Cell) != @sizeOf(libterm.Cell) or
        @offsetOf(grid.Cell, "fg") != @offsetOf(libterm.Cell, "fg") or
        @offsetOf(grid.Cell, "bg") != @offsetOf(libterm.Cell, "bg") or
        @offsetOf(grid.Cell, "attr") != @offsetOf(libterm.Cell, "attr"))
        @compileError("grid.Cell must match libterm.Cell");
}

// grid.zig draws libterm's colour words, attributes and styles; it keeps its
// own copies so its host test needs no libterm, and they must stay libterm's.
comptime {
    const words = [_][2]u32{
        .{ grid.COLOR_TAG_MASK, libterm.color_tag_mask },
        .{ grid.COLOR_DEFAULT, libterm.color_default },
        .{ grid.COLOR_PALETTE, libterm.color_palette },
        .{ grid.COLOR_RGB, libterm.color_rgb },
        .{ grid.palette.len, libterm.palette_size },
        .{ grid.ATTR_BOLD, libterm.attr_bold },
        .{ grid.ATTR_DIM, libterm.attr_dim },
        .{ grid.ATTR_ITALIC, libterm.attr_italic },
        .{ grid.ATTR_UNDERLINE, libterm.attr_underline },
        .{ grid.ATTR_BLINK, libterm.attr_blink },
        .{ grid.ATTR_INVERSE, libterm.attr_inverse },
        .{ grid.ATTR_STRIKE, libterm.attr_strike },
        .{ grid.ATTR_WIDE_LEFT, libterm.attr_wide_left },
        .{ grid.ATTR_WIDE_RIGHT, libterm.attr_wide_right },
        .{ grid.STYLE_REGULAR, libterm.style_regular },
        .{ grid.STYLE_BOLD, libterm.style_bold },
        .{ grid.STYLE_ITALIC, libterm.style_italic },
        .{ grid.STYLE_BOLD_ITALIC, libterm.style_bold_italic },
        .{ grid.STYLE_COUNT, libterm.style_count },
    };
    for (words) |w| {
        if (w[0] != w[1]) @compileError("grid.zig and libterm.zig disagree on a colour, attribute or style");
    }
}

const BUFFER_GRANT_READ: i32 = 0x1;
const BUFFER_GRANT_WRITE: i32 = 0x2;

// ---------------------------------------------------------------------------
// Session state
// ---------------------------------------------------------------------------

/// The shell the terminal hosts.
const SHELL_PATH = "/wasmos/system/services/cli.wap";

/// Grid geometry the window opens with; the canvas decides it from then on.
const COLS: u16 = 80;
const ROWS: u16 = 24;

/// Lines the terminal keeps after they scroll off its screen.
const SCROLLBACK: u32 = 1000;

/// font_ipc.h FONT_ID_ROBOTO_MONO, at FONT_PX pixels: the cell height.
const FONT_ID_ROBOTO_MONO: i32 = 2;
const FONT_PX: i32 = 16;

/// The font of each glyph style (grid.STYLE_*), at FONT_PX; null where there
/// is none, which draws the regular face. The font service has Roboto Mono's
/// regular face only, so a bold or italic cell shows the regular glyph; a
/// bold or italic face is one entry here.
const STYLE_FONTS = [grid.STYLE_COUNT]?i32{ FONT_ID_ROBOTO_MONO, null, null, null };

/// The root panel's inset around the canvas (libui's default padding).
const ROOT_PAD: i32 = 8;

/// The window opens sized for the grid at the estimated cell width; the face's
/// measured advance replaces the estimate once it is open.
const CANVAS_W: i32 = @as(i32, COLS) * grid.cellWidth(0, FONT_PX);
const CANVAS_H: i32 = @as(i32, ROWS) * FONT_PX;
const WINDOW_W: i32 = CANVAS_W + 2 * ROOT_PAD;
const WINDOW_H: i32 = CANVAS_H + 2 * ROOT_PAD;
/// The root panel stacks the canvas at a fixed height, so it is given the
/// tallest grid's and clipped by the window; the rows that fit are counted
/// from the window's height.
const CANVAS_LAYOUT_H: i32 = @as(i32, grid.MAX_ROWS) * FONT_PX;

/// Lines one wheel notch moves the view.
const WHEEL_LINES: i32 = 3;

const COLOR_BG: u32 = grid.DEFAULT_BG;
/// The block cursor; the glyph under it is drawn in the cell's background.
const COLOR_CURSOR: u32 = 0xFFC0C0C0;

/// Most bytes one VT_PTY_INPUT carries: the vt takes at most one input queue
/// (256 bytes) per request.
const INPUT_MAX: usize = 256;
/// Bytes for the slot not yet taken by the vt.
const INPUT_QUEUE: usize = 1024;

/// The control buffer: one region per request kind, each rewritten only
/// while no request of its kind is in flight.
const CTL_INPUT_OFF: i32 = 0;
const CTL_WINSIZE_OFF: i32 = 512;
const CTL_STREAM_OFF: i32 = 576;
const CTL_BYTES: i32 = 1024;
comptime {
    if (@sizeOf(InputHeader) + INPUT_MAX > CTL_WINSIZE_OFF or
        CTL_WINSIZE_OFF + @sizeOf(Winsize) > CTL_STREAM_OFF or
        CTL_STREAM_OFF + @sizeOf(StreamDesc) > CTL_BYTES)
        @compileError("control buffer regions overlap");
}

/// The output ring's data bytes (a power of two), and how much of it one
/// step of a drain feeds the terminal.
const RING_CAPACITY: u32 = 64 * 1024;
const DRAIN_CHUNK: usize = 4096;

/// Callbacks are C function pointers and cannot capture, so the session lives
/// at module scope; there is one per process.
var g_ui: libui.Context = undefined;
var g_term: *libterm.Term = undefined;
var g_proc_ep: i32 = -1;
var g_vt_ep: i32 = -1;
/// The pseudo slot: a 32-bit id carried in an argument word's bits.
var g_slot: i32 = -1;
var g_shell_pid: i32 = 0;
var g_spawn_bid: i32 = 0;
/// Set when the session ended because something failed rather than because
/// the shell exited or the window was closed; the exit status reports it.
var g_failed = false;

var g_ctl_bid: i32 = 0;
var g_ring_bid: i32 = 0;
var g_ring: ringbuf.Ring = .{};
/// The terminal's notification endpoint, granted to the vt, and the vt's,
/// granted to the terminal (-1 until the STREAM reply).
var g_bell: i32 = -1;
var g_vt_bell: i32 = -1;
var g_drain: [DRAIN_CHUNK]u8 = undefined;

/// The terminal's geometry, and what a paint draws into.
var g_geom: grid.Geometry = .{ .cols = COLS, .rows = ROWS };
var g_cells: [@as(usize, grid.MAX_COLS) * grid.MAX_ROWS]libterm.Cell = undefined;
/// The last geometry the terminal could not take.
var g_refused: ?grid.Geometry = null;
/// Lines back from the live screen the view starts: 0 is the live screen.
var g_view: i32 = 0;
/// The view last shown, logged when it changes.
var g_shown_view: i32 = 0;

/// A VT_PTY_WINSIZE in flight, and the size to send after it.
var g_winsize_sending = false;
var g_winsize_want: ?grid.Geometry = null;

var g_input_queue: [INPUT_QUEUE]u8 = undefined;
var g_input_len: usize = 0;
var g_input_sending = false;

/// The window's face of each glyph style, opened on first use (faceFor).
var g_faces: [grid.STYLE_COUNT]?*libui.Face = @splat(null);
/// The regular face's measured advance, 0 until the face has drawn a glyph.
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

fn ctlWrite(value: anytype, offset: i32) bool {
    return imp.xfer_buffer_write(g_ctl_bid, @intCast(@intFromPtr(value)), @sizeOf(@TypeOf(value.*)), offset) >= 0;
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
    attachStream() catch return;
}

/// Set up the control buffer, the ring and the doorbell, and attach the
/// slot's stream to them.
fn attachStream() error{Step}!void {
    g_ctl_bid = imp.xfer_buffer_acquire(CTL_BYTES);
    if (g_ctl_bid <= 0) return step("control buffer acquire", g_ctl_bid);
    var rc = imp.xfer_buffer_borrow(g_vt_ep, g_ctl_bid, BUFFER_GRANT_READ);
    if (rc < 0) return step("control buffer lend", rc);

    const ring_bytes = ringbuf.bytesFor(RING_CAPACITY);
    g_ring_bid = imp.xfer_buffer_acquire(@intCast(ring_bytes));
    if (g_ring_bid <= 0) return step("ring acquire", g_ring_bid);
    const offset = imp.xfer_buffer_map(g_ring_bid);
    if (offset < 0) return step("ring map", offset);
    const base: [*]u8 = @ptrFromInt(@as(usize, @intCast(offset)));
    if (!g_ring.init(base, ring_bytes, RING_CAPACITY)) return step("ring init", -1);
    rc = imp.xfer_buffer_borrow(g_vt_ep, g_ring_bid, BUFFER_GRANT_READ | BUFFER_GRANT_WRITE);
    if (rc < 0) return step("ring lend", rc);

    var bell: u32 = 0;
    rc = imp.ipc_notification_create(@intCast(@intFromPtr(&bell)));
    if (rc != 0) return step("doorbell create", rc);
    g_bell = @intCast(bell);
    rc = imp.ipc_notify_grant(g_bell, g_vt_ep);
    if (rc != 0) return step("doorbell grant", rc);
    rc = g_ui.eventLoop().addDoorbell(g_bell, onBell, null);
    if (rc != 0) return step("doorbell watch", rc);

    const desc = StreamDesc{
        .version = STREAM_VERSION,
        .slot = @bitCast(g_slot),
        .ring_buffer = g_ring_bid,
        .ring_bytes = ring_bytes,
        .doorbell = g_bell,
    };
    if (!ctlWrite(&desc, CTL_STREAM_OFF)) return step("stream descriptor write", -1);
    if (!send(g_vt_ep, op.VT_PTY_STREAM_REQ, .{ g_ctl_bid, CTL_STREAM_OFF, @sizeOf(StreamDesc), 0 }, onStreamAttached))
        return step("VT_PTY_STREAM send", -1);
}

fn step(comptime what: []const u8, status: i32) error{Step} {
    fail(what, status);
    return error.Step;
}

/// VT_PTY_STREAM's reply: arg0 = the vt's notification endpoint. The slot's
/// window size goes first, so the shell finds it set.
fn onStreamAttached(user: ?*anyopaque, msg: *const libui.IpcMessage) callconv(.c) void {
    _ = user;
    if (msg.type != op.VT_IPC_RESP) {
        fail("VT_PTY_STREAM", msg.arg0);
        return;
    }
    g_vt_bell = msg.arg0;
    setWinsize(g_geom);
    // Answers the terminal queued before the stream existed go out now.
    sendInput();
    spawnShell();
}

/// Tell the vt the slot's window size, after the request in flight if there
/// is one. Before the stream is attached there is nothing to send: the
/// STREAM reply sends the geometry the terminal has then.
fn setWinsize(geom: grid.Geometry) void {
    if (g_slot < 0 or g_vt_bell < 0) return;
    if (g_winsize_sending) {
        g_winsize_want = geom;
        return;
    }
    const desc = Winsize{ .slot = @bitCast(g_slot), .cols = geom.cols, .rows = geom.rows };
    if (!ctlWrite(&desc, CTL_WINSIZE_OFF) or
        !send(g_vt_ep, op.VT_PTY_WINSIZE_REQ, .{ g_ctl_bid, CTL_WINSIZE_OFF, @sizeOf(Winsize), 0 }, onWinsizeSet))
    {
        fail("VT_PTY_WINSIZE send", -1);
        return;
    }
    g_winsize_sending = true;
    g_winsize_want = null;
    g_winsize_sent = geom;
}

var g_winsize_sent: grid.Geometry = .{ .cols = COLS, .rows = ROWS };

fn onWinsizeSet(user: ?*anyopaque, msg: *const libui.IpcMessage) callconv(.c) void {
    _ = user;
    g_winsize_sending = false;
    if (msg.type != op.VT_IPC_RESP) {
        log("VT_PTY_WINSIZE {d}x{d} refused: {d}", .{ g_winsize_sent.cols, g_winsize_sent.rows, msg.arg0 });
    } else {
        log("grid {d}x{d}", .{ g_winsize_sent.cols, g_winsize_sent.rows });
    }
    if (g_winsize_want) |w| setWinsize(w);
}

/// The doorbell: the vt wrote output into the ring. Everything in it goes to
/// the terminal; a wait for room the vt armed meanwhile is answered on its
/// notification endpoint once the ring is empty.
fn onBell(user: ?*anyopaque) callconv(.c) void {
    _ = user;
    var fed = false;
    while (true) {
        const n = g_ring.read(&g_drain);
        if (n == 0) break;
        libterm.wasmos_term_input(g_term, &g_drain, n);
        fed = true;
    }
    if (g_vt_bell >= 0 and g_ring.spaceWaiter()) _ = imp.ipc_notify(g_vt_bell);
    sendInput();
    if (fed) {
        // Output scrolls the view along when it is paged back; the view still
        // stops at the oldest line kept.
        setView(g_view);
        g_ui.markDirty();
    }
}

/// What the terminal sends the program: answers to its queries and encoded
/// keys, queued as typed bytes are.
fn onTermReply(user: ?*anyopaque, bytes: [*]const u8, len: u32) callconv(.c) void {
    _ = user;
    queueInput(bytes[0..len]);
}

fn queueInput(bytes: []const u8) void {
    if (bytes.len == 0 or g_input_len + bytes.len > INPUT_QUEUE) return;
    @memcpy(g_input_queue[g_input_len .. g_input_len + bytes.len], bytes);
    g_input_len += bytes.len;
    sendInput();
}

/// View `lines` back from the live screen, capped at the scrollback held, and
/// log the view when it changed.
fn setView(lines: i32) void {
    const held: i32 = @intCast(@min(libterm.wasmos_term_scrollback(g_term), std.math.maxInt(i32)));
    g_view = std.math.clamp(lines, 0, held);
    if (g_view != g_shown_view) {
        g_shown_view = g_view;
        log("view {d}", .{g_view});
        g_ui.markDirty();
    }
}

/// A key in the canvas: page the view, or type.
fn onKey(ctx: *anyopaque, id: i32, key: u32, flags: u32, user: ?*anyopaque) callconv(.c) void {
    _ = ctx;
    _ = id;
    _ = user;
    const page = keys.pageFor(key, flags);
    if (page != 0) {
        // A page keeps one line of the last for context.
        const page_step: i32 = @max(@as(i32, g_geom.rows) - 1, 1);
        setView(g_view + page * page_step);
        return;
    }
    const term_key = keys.termKeyFor(key, flags);
    var buf: [4]u8 = undefined;
    const bytes = if (term_key == 0) keys.bytesFor(key, flags, &buf) else buf[0..0];
    if (term_key == 0 and bytes.len == 0) return;
    setView(0);
    if (term_key != 0) {
        // The encoding arrives through onTermReply; with local echo on it is
        // also on the screen.
        if (libterm.wasmos_term_key(g_term, term_key, keys.termModsFor(flags)) == 0 and
            (libterm.wasmos_term_modes(g_term) & libterm.mode_local_echo) != 0)
            g_ui.markDirty();
        return;
    }
    queueInput(bytes);
}

/// The wheel over the canvas: a notch away from the user views WHEEL_LINES
/// lines further back, one toward the user that many forward.
fn onWheel(ctx: *anyopaque, id: i32, notches: i32, user: ?*anyopaque) callconv(.c) void {
    _ = ctx;
    _ = id;
    _ = user;
    setView(g_view + notches * WHEEL_LINES);
}

/// Feed the queued bytes to the slot, unless a request is already in flight
/// (its reply sends the rest) or the stream is not attached yet.
fn sendInput() void {
    if (g_input_sending or g_input_len == 0 or g_vt_bell < 0 or g_slot < 0) return;
    const n: usize = @min(g_input_len, INPUT_MAX);
    const header = InputHeader{ .slot = @bitCast(g_slot), .len = @intCast(n) };
    if (!ctlWrite(&header, CTL_INPUT_OFF) or
        imp.xfer_buffer_write(g_ctl_bid, @intCast(@intFromPtr(&g_input_queue)), @intCast(n), CTL_INPUT_OFF + @sizeOf(InputHeader)) < 0)
    {
        fail("input write", -1);
        return;
    }
    const size: i32 = @intCast(@sizeOf(InputHeader) + n);
    if (!send(g_vt_ep, op.VT_PTY_INPUT_REQ, .{ g_ctl_bid, CTL_INPUT_OFF, size, 0 }, onInputTaken)) {
        fail("VT_PTY_INPUT send", -1);
        return;
    }
    g_input_sending = true;
}

/// VT_PTY_INPUT's reply: arg0 = bytes taken. A full input queue takes none;
/// the bytes stay queued and go with the next key or the next output (the
/// shell draining its input echoes, which rings the doorbell).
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

/// Logs the cause chain a failed spawn left in the descriptor, when the process
/// manager wrote one; `code` (the reply's arg1) is its head.
fn logSpawnCause(code: i32) void {
    var err = errs.Error.init();
    const flags_off: i32 = @intCast(@offsetOf(SpawnDesc, "error_flags"));
    const chain_off: i32 = @intCast(@offsetOf(SpawnDesc, "error_chain"));
    if (g_spawn_bid <= 0 or
        imp.xfer_buffer_read(g_spawn_bid, @intCast(@intFromPtr(&err.flags)), @sizeOf(u32), flags_off) < 0 or
        imp.xfer_buffer_read(g_spawn_bid, @intCast(@intFromPtr(&err.chain)), @sizeOf(@TypeOf(err.chain)), chain_off) < 0 or
        err.chain[0].domain == 0)
    {
        err.set(errs.errDomainOf(code), errs.errCodeOf(code), 0);
    }
    var buf: [512]u8 = undefined;
    log("shell spawn: {s}", .{err.renderNames(&buf)});
}

fn releaseSpawnBuffer() void {
    if (g_spawn_bid > 0) _ = imp.xfer_buffer_release(g_spawn_bid);
    g_spawn_bid = 0;
}

fn onShellSpawned(user: ?*anyopaque, msg: *const libui.IpcMessage) callconv(.c) void {
    _ = user;
    if (msg.type != op.PROC_IPC_RESP) {
        logSpawnCause(msg.arg1);
        releaseSpawnBuffer();
        fail("shell spawn", msg.arg1);
        return;
    }
    releaseSpawnBuffer();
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

/// Lay the terminal out to the grid the canvas holds; the slot's window size
/// follows. A geometry the terminal cannot take (no memory for the larger
/// screen) is not asked for again until the canvas changes.
fn regrid(fits: grid.Geometry) void {
    if (g_refused) |r| {
        if (r.eql(fits)) return;
        g_refused = null;
    }
    if (fits.eql(g_geom)) return;
    const rc = libterm.wasmos_term_resize(g_term, fits.cols, fits.rows);
    if (rc != 0) {
        log("resize {d}x{d} refused: {d}", .{ fits.cols, fits.rows, rc });
        g_refused = fits;
        return;
    }
    g_geom = fits;
    setView(g_view);
    setWinsize(fits);
}

/// The face a glyph of `style` is drawn in: the style's own font when
/// STYLE_FONTS names one, else the regular face.
fn faceFor(ui: *libui.Context, style: u32) ?*libui.Face {
    const s = if (style < grid.STYLE_COUNT and STYLE_FONTS[style] != null) style else grid.STYLE_REGULAR;
    if (g_faces[s] == null) g_faces[s] = ui.fontFace(STYLE_FONTS[s].?, FONT_PX);
    return g_faces[s];
}

/// Paint the terminal's view: per row, the background in runs of one colour,
/// then per cell its glyph in the face of its style and its underline and
/// strike, then the cursor as a block with its cell's glyph drawn over it in
/// the cell's background colour. A cell's colours follow wasmos/term_cell.h
/// ("Drawing", grid.colors).
fn onPaint(ctx: *anyopaque, id: i32, bounds: libui.Rect, clip: libui.Rect, user: ?*anyopaque) callconv(.c) void {
    _ = id;
    _ = user;
    var ui = libui.Context.fromHandle(ctx);
    ui.fill(bounds.x, bounds.y, bounds.w, bounds.h, COLOR_BG, clip);
    const face = faceFor(&ui, grid.STYLE_REGULAR);
    if (g_cell_w == 0) g_cell_w = ui.measureText(face, "M");
    const cw = grid.cellWidth(g_cell_w, FONT_PX);
    const ch = ui.facePx(face);
    const deco = grid.decoration(ch, ui.faceAscent(face));

    // The canvas reaches past the window's bottom (CANVAS_LAYOUT_H); the
    // rows that fit end at the root panel's bottom padding.
    regrid(grid.fit(bounds.w, ui.windowHeight() - bounds.y - ROOT_PAD, cw, ch));

    var cursor: libterm.Cursor = .{ .col = 0, .row = 0, .visible = 0 };
    _ = libterm.wasmos_term_draw(g_term, @intCast(g_view), &g_cells, &cursor);
    const cells: [*]const grid.Cell = @ptrCast(&g_cells);

    const cols: usize = g_geom.cols;
    var glyph: [5]u8 = undefined;
    for (0..g_geom.rows) |r| {
        const row = cells[r * cols .. (r + 1) * cols];
        const y = bounds.y + @as(i32, @intCast(r)) * ch;
        var c: usize = 0;
        while (c < cols) {
            const n = grid.bgRun(row, c);
            const paper = grid.colors(row[c]).paper;
            if (paper != COLOR_BG) {
                ui.fill(bounds.x + @as(i32, @intCast(c)) * cw, y, @as(i32, @intCast(n)) * cw, ch, paper, clip);
            }
            c += n;
        }
        for (row, 0..) |cell, col| {
            const x = bounds.x + @as(i32, @intCast(col)) * cw;
            const colors = grid.colors(cell);
            if (!grid.isBlank(cell.ch)) {
                const text = grid.encodeUtf8(cell.ch, &glyph);
                if (text.len != 0) ui.drawText(faceFor(&ui, grid.style(cell.attr)), x, y, text.ptr, colors.ink, clip);
            }
            if ((cell.attr & grid.ATTR_UNDERLINE) != 0) ui.fill(x, y + deco.underline_y, cw, deco.thickness, colors.ink, clip);
            if ((cell.attr & grid.ATTR_STRIKE) != 0) ui.fill(x, y + deco.strike_y, cw, deco.thickness, colors.ink, clip);
        }
    }

    if (cursor.visible != 0 and cursor.col < g_geom.cols and cursor.row < g_geom.rows) {
        const x = bounds.x + @as(i32, cursor.col) * cw;
        const y = bounds.y + @as(i32, cursor.row) * ch;
        ui.fill(x, y, cw, ch, COLOR_CURSOR, clip);
        const cell = cells[@as(usize, cursor.row) * cols + cursor.col];
        if (!grid.isBlank(cell.ch)) {
            const text = grid.encodeUtf8(cell.ch, &glyph);
            if (text.len != 0) ui.drawText(faceFor(&ui, grid.style(cell.attr)), x, y, text.ptr, grid.colors(cell).paper, clip);
        }
    }
}

// ---------------------------------------------------------------------------
// Entry point
// ---------------------------------------------------------------------------

/// Open the terminal and the window, build its canvas and run until the
/// session ends. Returns 0 after a clean close (the shell exited or the
/// window was closed), 1 when the window could not be set up, a session step
/// failed, or the window ended abnormally.
pub fn main() u8 {
    g_proc_ep = wasmos.startup.arg(0);
    var term: ?*libterm.Term = null;
    const opened = libterm.wasmos_term_open(&term, COLS, ROWS, SCROLLBACK, onTermReply, null);
    if (opened != 0 or term == null) {
        log("terminal open failed: {d}", .{opened});
        return 1;
    }
    g_term = term.?;
    g_ui = libui.Context.open(g_proc_ep, WINDOW_W, WINDOW_H, onReady, null) catch return 1;
    g_ui.setTitle("Terminal");
    g_ui.setHangupCallback(onHangup);

    const root = g_ui.rootId();
    g_ui.style(root, .{ .bg = COLOR_BG });
    const canvas = g_ui.createCanvas() catch return 1;
    g_ui.style(canvas, .{ .bg = COLOR_BG, .preferred_h = CANVAS_LAYOUT_H });
    _ = g_ui.setCanvas(canvas, onPaint, onKey, null);
    _ = g_ui.setCanvasWheel(canvas, onWheel);
    g_ui.appendChild(root, canvas);
    _ = g_ui.focus(canvas);
    // The canvas is the only keyboard target: a click on the padding around
    // it keeps the keyboard there.
    _ = g_ui.setDefaultFocus(canvas);

    if (g_ui.eventLoop().register(op.PROC_IPC_CHILD_EXITED, onChildExited, null) != 0) return 1;

    const status = g_ui.run();
    // Every other way the session ends has logged its cause by now; a close
    // request from the compositor, the end of the compositor or the font
    // service, and a present libui could not send (run's status) have not.
    if (!g_failed and g_shell_pid != 0) {
        const why = if (g_ui.peerGone())
            ", compositor or font service gone"
        else if (status != 0)
            ", present failed"
        else
            ", close requested";
        log("window closed: run {d}{s}", .{ status, why });
    }
    closeSlot();
    if (g_ctl_bid > 0) _ = imp.xfer_buffer_release(g_ctl_bid);
    if (g_ring_bid > 0) _ = imp.xfer_buffer_release(g_ring_bid);
    g_ui.deinit();
    libterm.wasmos_term_close(g_term);
    return if (status == 0 and !g_failed) 0 else 1;
}
