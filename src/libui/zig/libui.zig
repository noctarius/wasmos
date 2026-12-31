/// libui.zig — Zig-idiomatic wrapper for the WASMOS libui C library.
///
/// The libui C sources are compiled into the WASM module with libui_shim.c,
/// whose wrappers are exposed here as extern C declarations
/// (no header translation needed).  The Context type owns an opaque pointer to the C
/// ui_context_t allocated by the shim's arena allocator.
///
/// Usage:
///   var ui = try libui.Context.open(proc_ep, 280, 350, onReady, null);
///   defer ui.deinit();
///   ui.setTitle("Calculator");
///   const panel = try ui.createPanel();
///   ui.style(panel, .{ .bg = 0xFF1E1E2E, .pad = 4, .gap = 2 });
///   ui.appendChild(ui.rootId(), panel);
///   return ui.run();
///
/// Callbacks are C function pointers and receive the raw context pointer;
/// `Context.fromHandle` wraps it again. Application requests go out as intents
/// on the window's own loop (`eventLoop`), so one park serves the compositor,
/// the font service and the app's peers.
/// InitFailed covers both the arena allocation of the context and the window
/// bring-up itself; CreateFailed means a component could not be allocated.
/// Neither carries a status code — the underlying C API only reports -1.
const Error = error{ InitFailed, CreateFailed };

const coroutine = @import("coroutine.zig");

/// The window's loop type, the message its handlers receive and the handler
/// type (coroutine.zig), re-exported so an app needs only this import.
pub const EventLoop = coroutine.EventLoop;
pub const IpcMessage = coroutine.IpcMessage;
pub const MessageFn = coroutine.MessageFn;

// ---------------------------------------------------------------------------
// Shim extern declarations
// ---------------------------------------------------------------------------

extern fn libui_zig_alloc_ctx() callconv(.c) ?*anyopaque;
extern fn libui_zig_ui_destroy(ctx: *anyopaque) callconv(.c) void;
extern fn libui_zig_set_title(ctx: *anyopaque, title: [*:0]const u8) callconv(.c) void;
extern fn libui_zig_close_requested(ctx: *const anyopaque) callconv(.c) i32;
extern fn libui_zig_peer_gone(ctx: *const anyopaque) callconv(.c) i32;
extern fn libui_zig_mark_dirty(ctx: *anyopaque) callconv(.c) void;
extern fn libui_zig_width(ctx: *const anyopaque) callconv(.c) i32;
extern fn libui_zig_height(ctx: *const anyopaque) callconv(.c) i32;
extern fn libui_zig_root_id(ctx: *const anyopaque) callconv(.c) i32;

extern fn libui_zig_open(ctx: *anyopaque, proc_ep: i32, w: i32, h: i32, on_ready: ?ReadyCallback, user: ?*anyopaque) callconv(.c) i32;
extern fn libui_zig_run(ctx: *anyopaque) callconv(.c) i32;
extern fn libui_zig_pump(ctx: *anyopaque) callconv(.c) i32;
extern fn libui_zig_loop(ctx: *anyopaque) callconv(.c) *EventLoop;
extern fn libui_zig_event_endpoint(ctx: *const anyopaque) callconv(.c) i32;
extern fn libui_zig_request_close(ctx: *anyopaque) callconv(.c) void;
extern fn libui_zig_watch_service(ctx: *anyopaque, name: [*:0]const u8, on_bind: ServiceBound, on_fail: ?ServiceFailed, user: ?*anyopaque) callconv(.c) i32;
extern fn libui_zig_set_hangup(ctx: *anyopaque, cb: ?HangupCallback) callconv(.c) void;

extern fn libui_zig_set_font(ctx: *anyopaque, id: i32, font_id: i32, font_px: i32) callconv(.c) i32;
extern fn libui_zig_font_face(ctx: *anyopaque, font_id: i32, px: i32) callconv(.c) ?*Face;
extern fn libui_zig_face_px(ctx: *const anyopaque, face: ?*const Face) callconv(.c) i32;
extern fn libui_zig_face_ascent(ctx: *const anyopaque, face: ?*const Face) callconv(.c) i32;

extern fn libui_zig_create_canvas(ctx: *anyopaque) callconv(.c) i32;
extern fn libui_zig_set_canvas(ctx: *anyopaque, id: i32, paint: ?PaintCallback, key: ?KeyCallback, user: ?*anyopaque) callconv(.c) i32;
extern fn libui_zig_set_canvas_wheel(ctx: *anyopaque, id: i32, wheel: ?WheelCallback) callconv(.c) i32;
extern fn libui_zig_focus(ctx: *anyopaque, id: i32) callconv(.c) i32;
extern fn libui_zig_set_default_focus(ctx: *anyopaque, id: i32) callconv(.c) i32;
extern fn libui_zig_fill(ctx: *anyopaque, x: i32, y: i32, w: i32, h: i32, color: u32, clip: Rect) callconv(.c) void;
extern fn libui_zig_blit(ctx: *anyopaque, x: i32, y: i32, w: i32, h: i32, pixels: [*]const u8, stride: i32, format: u32, clip: Rect) callconv(.c) void;
extern fn libui_zig_draw_text(ctx: *anyopaque, face: ?*const Face, x: i32, y: i32, text: [*:0]const u8, color: u32, clip: Rect) callconv(.c) void;
extern fn libui_zig_measure_text(ctx: *anyopaque, face: ?*const Face, text: [*:0]const u8) callconv(.c) i32;

extern fn libui_zig_create_panel(ctx: *anyopaque) callconv(.c) i32;
extern fn libui_zig_create_label(ctx: *anyopaque) callconv(.c) i32;
extern fn libui_zig_create_button(ctx: *anyopaque) callconv(.c) i32;
extern fn libui_zig_create_menu_bar(ctx: *anyopaque) callconv(.c) i32;
extern fn libui_zig_create_row(ctx: *anyopaque) callconv(.c) i32;

extern fn libui_zig_append_child(ctx: *anyopaque, parent_id: i32, child_id: i32) callconv(.c) void;
extern fn libui_zig_set_text(ctx: *anyopaque, id: i32, text: [*:0]const u8) callconv(.c) void;
extern fn libui_zig_set_button_action(ctx: *anyopaque, id: i32, cb: *const anyopaque, user: ?*anyopaque) callconv(.c) void;

extern fn libui_zig_set_bg_color(ctx: *anyopaque, id: i32, color: u32) callconv(.c) void;
extern fn libui_zig_set_fg_color(ctx: *anyopaque, id: i32, color: u32) callconv(.c) void;
extern fn libui_zig_set_border_color(ctx: *anyopaque, id: i32, color: u32) callconv(.c) void;
extern fn libui_zig_set_preferred_h(ctx: *anyopaque, id: i32, h: i32) callconv(.c) void;
extern fn libui_zig_set_padding_px(ctx: *anyopaque, id: i32, px: i32) callconv(.c) void;
extern fn libui_zig_set_gap_px(ctx: *anyopaque, id: i32, px: i32) callconv(.c) void;
extern fn libui_zig_set_border_px(ctx: *anyopaque, id: i32, px: i32) callconv(.c) void;
extern fn libui_zig_set_clickable(ctx: *anyopaque, id: i32, val: i32) callconv(.c) void;
extern fn libui_zig_set_radius(ctx: *anyopaque, id: i32, radius: i32) callconv(.c) void;
extern fn libui_zig_window_id(ctx: *const anyopaque) callconv(.c) i32;
extern fn libui_zig_presented_frames(ctx: *const anyopaque) callconv(.c) u32;
extern fn libui_zig_allow_transient(ctx: *anyopaque, endpoint: i32) callconv(.c) i32;
extern fn libui_zig_set_button_icon(ctx: *anyopaque, id: i32, icon: u32, size_px: i32, hover_bg: u32) callconv(.c) i32;

extern fn libui_zig_create_list_view(ctx: *anyopaque) callconv(.c) i32;
extern fn libui_zig_list_style_modern(ctx: *anyopaque, id: i32, row_h: i32, keep_unselected: i32) callconv(.c) i32;
extern fn libui_zig_list_append(ctx: *anyopaque, id: i32, text: [*:0]const u8) callconv(.c) i32;
extern fn libui_zig_list_set_item(ctx: *anyopaque, id: i32, index: i32, text: [*:0]const u8) callconv(.c) i32;
extern fn libui_zig_list_clear(ctx: *anyopaque, id: i32) callconv(.c) void;
extern fn libui_zig_list_select(ctx: *anyopaque, id: i32, index: i32) callconv(.c) i32;
extern fn libui_zig_set_list_select_action(ctx: *anyopaque, id: i32, cb: ?ListCallback, user: ?*anyopaque) callconv(.c) void;
extern fn libui_zig_set_list_activate_action(ctx: *anyopaque, id: i32, cb: ?ListCallback, user: ?*anyopaque) callconv(.c) void;

extern fn libui_zig_create_slider(ctx: *anyopaque) callconv(.c) i32;
extern fn libui_zig_slider_set_range(ctx: *anyopaque, id: i32, max: i32, step: i32) callconv(.c) i32;
extern fn libui_zig_slider_set_value(ctx: *anyopaque, id: i32, value: i32) callconv(.c) i32;
extern fn libui_zig_slider_get_value(ctx: *anyopaque, id: i32) callconv(.c) i32;
extern fn libui_zig_slider_set_action(ctx: *anyopaque, id: i32, cb: ?SliderCallback, user: ?*anyopaque) callconv(.c) i32;
extern fn libui_zig_slider_set_colors(ctx: *anyopaque, id: i32, track: u32, fill: u32, knob: u32) callconv(.c) i32;

// ---------------------------------------------------------------------------
// Public types
// ---------------------------------------------------------------------------

/// C-compatible button-click callback type. `ctx` is the same opaque context
/// pointer the Context wraps, so a callback can drive the shim's extern
/// functions directly (see calculator.zig). `id` is the component that fired
/// and `user` the pointer registered with it, which libui never dereferences.
/// The callback runs from the window's loop (run, pump), on the app's own
/// thread.
pub const ClickCallback = *const fn (ctx: *anyopaque, id: i32, user: ?*anyopaque) callconv(.c) void;

/// Runs once from the window's loop when an `open` finishes: `status` is
/// WASMOS_ERR_NONE when the window can be drawn, otherwise the packed code of
/// the step that failed, and close has been requested.
pub const ReadyCallback = *const fn (ctx: *anyopaque, status: i32, user: ?*anyopaque) callconv(.c) void;

/// A WASMOS_IPC_HANGUP naming an endpoint other than the compositor or the
/// font service (the app's own peers); `msg.arg0` is the endpoint that ended.
pub const HangupCallback = *const fn (ctx: *anyopaque, msg: *const IpcMessage) callconv(.c) void;

/// A watched service name was bound to `endpoint`, a different one from the
/// last reported (wasmos_sys_svc_bind_fn). `watch` is the watch's record.
pub const ServiceBound = *const fn (user: ?*anyopaque, watch: *anyopaque, endpoint: i32) callconv(.c) void;

/// A service watch ended on its own with `status` (wasmos_sys_svc_fail_fn).
pub const ServiceFailed = *const fn (user: ?*anyopaque, watch: *anyopaque, status: i32) callconv(.c) void;

/// A list view's row callback (select: a single click, after the row became
/// the selection; activate: a double click). `index` is the zero-based row.
pub const ListCallback = *const fn (ctx: *anyopaque, id: i32, index: i32, user: ?*anyopaque) callconv(.c) void;

/// A slider's change callback: `value` in 0..max; `final` is 0 while the
/// pointer still drags and 1 when the change is complete (release or a key).
pub const SliderCallback = *const fn (ctx: *anyopaque, id: i32, value: i32, final: i32, user: ?*anyopaque) callconv(.c) void;

/// Icons of the built-in set (libui_icons.h), for setButtonIcon.
pub const Icon = struct {
    pub const FOLDER: u32 = 0xE0D7;
    pub const FOLDER_OPEN: u32 = 0xE247;
    pub const PLAY: u32 = 0xE13C;
    pub const PAUSE: u32 = 0xE12E;
    pub const STOP: u32 = 0xE167;
    pub const SKIP_BACK: u32 = 0xE15F;
    pub const SKIP_FORWARD: u32 = 0xE160;
    pub const VOLUME: u32 = 0xE1AB;
    pub const VOLUME_MUTE: u32 = 0xE1AC;
    pub const FILE_MUSIC: u32 = 0xE55E;
    pub const PLUS: u32 = 0xE13D;
    pub const TRASH: u32 = 0xE18E;
};

/// A rectangle in window pixels (libui's ui_rect_t).
pub const Rect = extern struct { x: i32, y: i32, w: i32, h: i32 };

/// The pixel layouts `Context.blit` reads (ui_pixel_format_t, libui_canvas.h):
/// four bytes per pixel, alpha premultiplied.
pub const PixelFormat = enum(u32) {
    /// R, G, B, A in memory order.
    rgba8_premul = 0,
    /// B, G, R, A: the surface's own layout.
    bgra8_premul = 1,
};

/// A canvas's paint callback: `bounds` is the canvas in window coordinates and
/// `clip` the part of it being repainted; draw with fill, drawText and
/// measureText, passing `clip` on.
pub const PaintCallback = *const fn (ctx: *anyopaque, id: i32, bounds: Rect, clip: Rect, user: ?*anyopaque) callconv(.c) void;

/// A key pressed while the canvas has keyboard focus. `key` is libui's key
/// code (ui_key_char); decode it with keyChar and keyScancode. `flags` is the
/// event's KeyFlag word.
pub const KeyCallback = *const fn (ctx: *anyopaque, id: i32, key: u32, flags: u32, user: ?*anyopaque) callconv(.c) void;

/// The mouse wheel turned with the pointer over the canvas. `notches` is
/// signed, positive rotated away from the user (scroll up).
pub const WheelCallback = *const fn (ctx: *anyopaque, id: i32, notches: i32, user: ?*anyopaque) callconv(.c) void;

/// The flags word of a key event (libui's UI_KEY_FLAG_*). The character in
/// the key code is decoded without regard to Ctrl, so Ctrl+C arrives as 'c'
/// with `ctrl` set.
pub const KeyFlag = struct {
    pub const down: u32 = 0x01;
    pub const extended: u32 = 0x02;
    pub const shift: u32 = 0x04;
    pub const ctrl: u32 = 0x08;
    pub const altgr: u32 = 0x10;
};

/// A (font id, pixel size) face of the window (libui's ui_font_face_t), owned
/// by the context. A null face means the window's own font.
pub const Face = opaque {};

/// The Unicode code point the vt decoded for a key code (bits 0..23), 0 for
/// keys without one (arrows, function keys). Never use the key code itself as
/// a character (libui.h, ui_key_char).
pub fn keyChar(key: u32) u32 {
    return key & 0x00FF_FFFF;
}

/// The raw set-1 scancode of a key code (bits 24..31).
pub fn keyScancode(key: u32) u32 {
    return key >> 24;
}

/// Style parameters passed to Context.style(). Colours are 0xAARRGGBB.
/// `preferred_h` is a height under a panel and a WIDTH under a row; `pad` is
/// the inset on all four sides, `gap` the spacing between children, and
/// `border_px` the border width. Note the defaults are not "leave unchanged":
/// see Context.style() for which fields are written unconditionally.
pub const Style = struct {
    bg: u32 = 0xFF202833,
    fg: u32 = 0xFFFFFFFF,
    border: u32 = 0x00000000,
    preferred_h: i32 = 0,
    pad: i32 = 0,
    gap: i32 = 0,
    border_px: i32 = 0,
    clickable: bool = false,
    /// Corner radius of the background and border; written when non-zero.
    radius: i32 = 0,
};

/// Wraps the opaque C ui_context_t*. The pointer is arena-allocated and lives
/// for the rest of the process, so a Context may be copied freely; deinit
/// releases the window and the component tree, not the allocation.
pub const Context = struct {
    handle: *anyopaque,

    /// Allocate a libui window of `width` x `height` pixels and start opening
    /// it; returns at once with the root panel created, so the app builds its
    /// tree right away. `proc_ep` is the process-manager endpoint (startup
    /// argument 0). The open runs on the window's loop (`run` or `pump`):
    /// `on_ready` (may be null) runs once with its status. InitFailed when the
    /// context could not be set up; on_ready never runs then.
    pub fn open(proc_ep: i32, width: i32, height: i32, on_ready: ?ReadyCallback, user: ?*anyopaque) Error!Context {
        const h = libui_zig_alloc_ctx() orelse return Error.InitFailed;
        if (libui_zig_open(h, proc_ep, width, height, on_ready, user) != 0) {
            libui_zig_ui_destroy(h);
            return Error.InitFailed;
        }
        return Context{ .handle = h };
    }

    /// The Context for the raw pointer a libui callback receives.
    pub fn fromHandle(handle: *anyopaque) Context {
        return Context{ .handle = handle };
    }

    /// Run the window until it closes: repaint when dirty, park on the loop
    /// between messages. Returns 0 after a close, WASMOS_PEER_GONE when the
    /// compositor or the font service ended, or the status a present was
    /// refused with (other than for want of room, which is sent again).
    /// `deinit` frees the context afterwards.
    pub fn run(self: *Context) i32 {
        return libui_zig_run(self.handle);
    }

    /// Handle every message already queued on the window's loop, then repaint;
    /// never parks. For an app that owns its outer wait, with `eventEndpoint`
    /// among what it waits on.
    pub fn pump(self: *Context) i32 {
        return libui_zig_pump(self.handle);
    }

    /// The window's event loop. Register the app's own message handlers on it
    /// and send the app's requests from it as intents, with `eventEndpoint` as
    /// their source. libui owns the handlers for GFX_IPC_EVENTS_PENDING,
    /// WASMOS_IPC_HANGUP and the service-name events.
    pub fn eventLoop(self: *Context) *EventLoop {
        return libui_zig_loop(self.handle);
    }

    /// The endpoint the window's loop receives on.
    pub fn eventEndpoint(self: *const Context) i32 {
        return libui_zig_event_endpoint(self.handle);
    }

    /// Close the window, as the compositor's close request does: `run`
    /// destroys it and returns once the current handler is done.
    pub fn requestClose(self: *Context) void {
        libui_zig_request_close(self.handle);
    }

    /// Follow service `name` on the window's loop: `on_bind` runs with its
    /// endpoint when the name is bound and again whenever it is re-bound to
    /// another endpoint (a restarted provider), `on_fail` (may be null) if the
    /// watch ends on its own. Subscribes before it looks up, so a binding is
    /// never missed. False when the watch could not be started.
    pub fn watchService(self: *Context, name: [*:0]const u8, on_bind: ServiceBound, on_fail: ?ServiceFailed, user: ?*anyopaque) bool {
        return libui_zig_watch_service(self.handle, name, on_bind, on_fail, user) == 0;
    }

    /// Install (or clear, with null) the hook for a hangup of one of the app's
    /// own peers. Set it after `open`, which zeroes the context.
    pub fn setHangupCallback(self: *Context, cb: ?HangupCallback) void {
        libui_zig_set_hangup(self.handle, cb);
    }

    /// Draw component `id`'s text, and that of every descendant that sets no
    /// face of its own, in `font_id` (FONT_ID_*) at `font_px` pixels; 0 takes
    /// that part from the parent. False for an unknown id. Does not repaint.
    pub fn setFont(self: *Context, id: i32, font_id: i32, font_px: i32) bool {
        return libui_zig_set_font(self.handle, id, font_id, font_px) == 0;
    }

    /// The window's face for `font_id` at `px`, opened on first use. Null for a
    /// non-positive argument or when memory runs out; a null face draws in the
    /// window's own font, as does a face the font service refused.
    pub fn fontFace(self: *Context, font_id: i32, px: i32) ?*Face {
        return libui_zig_font_face(self.handle, font_id, px);
    }

    /// The pixel size text in `face` is drawn at, which is also its line height.
    pub fn facePx(self: *const Context, face: ?*const Face) i32 {
        return libui_zig_face_px(self.handle, face);
    }

    /// Pixels from the top of a line of `face` to its baseline; an estimate
    /// until the face is open.
    pub fn faceAscent(self: *const Context, face: ?*const Face) i32 {
        return libui_zig_face_ascent(self.handle, face);
    }

    /// Fill (x, y, w, h), in window pixels, with `color` (0xAARRGGBB, written
    /// as is) inside `clip`. For a paint callback.
    pub fn fill(self: *Context, x: i32, y: i32, w: i32, h: i32, color: u32, clip: Rect) void {
        libui_zig_fill(self.handle, x, y, w, h, color, clip);
    }

    /// Copy the `w` x `h` image at `pixels` (`stride` bytes per row, alpha
    /// premultiplied, layout `format`) to (x, y), clipped to `clip`; the pixels
    /// replace what is there (ui_canvas_blit, libui_canvas.h).
    pub fn blit(self: *Context, x: i32, y: i32, w: i32, h: i32, pixels: [*]const u8, stride: i32, format: PixelFormat, clip: Rect) void {
        libui_zig_blit(self.handle, x, y, w, h, pixels, stride, @backingInt(format), clip);
    }

    /// Draw `text` in `face` with its line top at (x, y), blended in `color`
    /// and clipped to `clip`. A run the text cache does not hold yet draws
    /// nothing this frame; libui repaints once it arrives.
    pub fn drawText(self: *Context, face: ?*const Face, x: i32, y: i32, text: [*:0]const u8, color: u32, clip: Rect) void {
        libui_zig_draw_text(self.handle, face, x, y, text, color, clip);
    }

    /// Advance width of `text` in `face`, in pixels; 0 while the run is not
    /// cached yet.
    pub fn measureText(self: *Context, face: ?*const Face, text: [*:0]const u8) i32 {
        return libui_zig_measure_text(self.handle, face, text);
    }

    /// Destroy the window and free the component tree, leaving the underlying
    /// context zeroed. Safe to call twice; the handle itself stays valid but
    /// must not be used for anything else afterwards.
    pub fn deinit(self: *Context) void {
        libui_zig_ui_destroy(self.handle);
    }

    /// Set the window title. Silently ignored when the title is empty or longer
    /// than 47 bytes — the underlying call refuses rather than truncating, and
    /// the failure is not surfaced here.
    pub fn setTitle(self: *Context, title: [*:0]const u8) void {
        libui_zig_set_title(self.handle, title);
    }

    /// True once the compositor has asked this window to close. The flag is
    /// only updated by event dispatch, so it changes across run and pump.
    pub fn closeRequested(self: *const Context) bool {
        return libui_zig_close_requested(self.handle) != 0;
    }

    /// True once the compositor or the font service ended, taking the window
    /// with it; closeRequested() is true then too. An app exits with
    /// WASMOS_PEER_GONE, and a supervised one is started again.
    pub fn peerGone(self: *const Context) bool {
        return libui_zig_peer_gone(self.handle) != 0;
    }

    /// Mark the tree dirty so the next drain repaints. Required after any
    /// setText or style change made outside libui's own event handling.
    pub fn markDirty(self: *Context) void {
        libui_zig_mark_dirty(self.handle);
    }

    /// The window's content width and height in pixels: the size it opened
    /// with, then the size of the last surface a resize installed. A paint
    /// after a resize sees the new size; the root panel spans it.
    pub fn windowWidth(self: *const Context) i32 {
        return libui_zig_width(self.handle);
    }

    pub fn windowHeight(self: *const Context) i32 {
        return libui_zig_height(self.handle);
    }

    /// Component id of the root panel, which init sized to the window. Parent
    /// for the app's own top-level components.
    pub fn rootId(self: *const Context) i32 {
        return libui_zig_root_id(self.handle);
    }

    // ---- Component creation ------------------------------------------------
    // Each returns the new component's id, or CreateFailed when the arena is
    // exhausted. The component starts detached: appendChild puts it in the tree.

    /// Vertical container: children are stacked top to bottom at their
    /// preferred_h, separated by the panel's gap.
    pub fn createPanel(self: *Context) Error!i32 {
        const id = libui_zig_create_panel(self.handle);
        return if (id > 0) id else Error.CreateFailed;
    }

    /// Left-aligned, vertically centred text in the component's fg colour.
    pub fn createLabel(self: *Context) Error!i32 {
        const id = libui_zig_create_label(self.handle);
        return if (id > 0) id else Error.CreateFailed;
    }

    /// Centred text with a pressed state. Needs `clickable` in its Style, or a
    /// setClickCallback, before it responds to a click.
    pub fn createButton(self: *Context) Error!i32 {
        const id = libui_zig_create_button(self.handle);
        return if (id > 0) id else Error.CreateFailed;
    }

    /// A component whose content the app paints: `setCanvas` installs its
    /// paint and key callbacks. No border, padding or children unless set.
    pub fn createCanvas(self: *Context) Error!i32 {
        const id = libui_zig_create_canvas(self.handle);
        return if (id > 0) id else Error.CreateFailed;
    }

    /// Install `paint` and `key` (either may be null) and `user` on canvas
    /// `id`; `user` must outlive the context. False when `id` is not a canvas.
    pub fn setCanvas(self: *Context, id: i32, paint: ?PaintCallback, key: ?KeyCallback, user: ?*anyopaque) bool {
        return libui_zig_set_canvas(self.handle, id, paint, key, user) == 0;
    }

    /// Install `wheel` (null removes it) on canvas `id`; it gets the `user`
    /// setCanvas installed. False when `id` is not a canvas.
    pub fn setCanvasWheel(self: *Context, id: i32, wheel: ?WheelCallback) bool {
        return libui_zig_set_canvas_wheel(self.handle, id, wheel) == 0;
    }

    /// Give component `id` keyboard focus, or clear focus with 0. False for an
    /// unknown id or a kind that takes no keys. Marks the window dirty.
    pub fn focus(self: *Context, id: i32) bool {
        return libui_zig_focus(self.handle, id) == 0;
    }

    /// Name component `id` the window's default keyboard target, or none with
    /// 0: a press on a component that takes no keys focuses it instead of
    /// clearing focus. False for an unknown id or a kind that takes no keys.
    pub fn setDefaultFocus(self: *Context, id: i32) bool {
        return libui_zig_set_default_focus(self.handle, id) == 0;
    }

    /// Set component `id`'s preferred size, 0 included, which `style` cannot
    /// write: the height in a panel, the WIDTH in a row, where 0 takes the
    /// room the other children leave.
    pub fn setPreferredSize(self: *Context, id: i32, size: i32) void {
        libui_zig_set_preferred_h(self.handle, id, size);
    }

    /// Set component `id`'s border width, 0 included (`style` writes only a
    /// non-zero one).
    pub fn setBorderWidth(self: *Context, id: i32, px: i32) void {
        libui_zig_set_border_px(self.handle, id, px);
    }

    /// The compositor's id of the window, 0 until it exists: what a dialog of
    /// another process is made transient for (the file chooser's
    /// parent_window).
    pub fn windowId(self: *const Context) i32 {
        return libui_zig_window_id(self.handle);
    }

    /// Let the process owning `endpoint` make its windows transient for this
    /// one (GFX_IPC_ALLOW_TRANSIENT; 0 withdraws) -- granted to a dialog
    /// service, such as the file chooser, before asking it for a dialog.
    /// False before the window exists.
    pub fn allowTransient(self: *Context, endpoint: i32) bool {
        return libui_zig_allow_transient(self.handle, endpoint) == 0;
    }

    /// Frames the compositor accepted. The first one on screen is what gives
    /// a new window the keyboard.
    pub fn presentedFrames(self: *const Context) u32 {
        return libui_zig_presented_frames(self.handle);
    }

    /// A list of rows (LIST_VIEW): `listAppend` adds rows, `listStyleModern`
    /// gives it explorer's look, the select and activate callbacks report
    /// clicks.
    pub fn createListView(self: *Context) Error!i32 {
        const id = libui_zig_create_list_view(self.handle);
        return if (id > 0) id else Error.CreateFailed;
    }

    /// Explorer's modern row style, rows `row_h` tall (0: default); with
    /// `keep_unselected` the list may show no selection. False for another kind.
    pub fn listStyleModern(self: *Context, id: i32, row_h: i32, keep_unselected: bool) bool {
        return libui_zig_list_style_modern(self.handle, id, row_h, @intFromBool(keep_unselected)) == 0;
    }

    /// Append a row (libui copies `text`); its index, or null on failure.
    pub fn listAppend(self: *Context, id: i32, text: [*:0]const u8) ?i32 {
        const i = libui_zig_list_append(self.handle, id, text);
        return if (i >= 0) i else null;
    }

    /// Replace row `index`'s text, keeping selection and scroll.
    pub fn listSetItem(self: *Context, id: i32, index: i32, text: [*:0]const u8) bool {
        return libui_zig_list_set_item(self.handle, id, index, text) == 0;
    }

    pub fn listClear(self: *Context, id: i32) void {
        libui_zig_list_clear(self.handle, id);
    }

    /// Select row `index` from code (no callback) and scroll it into view; -1
    /// clears the selection of a list that keeps none.
    pub fn listSelect(self: *Context, id: i32, index: i32) bool {
        return libui_zig_list_select(self.handle, id, index) == 0;
    }

    pub fn setListSelectAction(self: *Context, id: i32, cb: ?ListCallback, user: ?*anyopaque) void {
        libui_zig_set_list_select_action(self.handle, id, cb, user);
    }

    pub fn setListActivateAction(self: *Context, id: i32, cb: ?ListCallback, user: ?*anyopaque) void {
        libui_zig_set_list_activate_action(self.handle, id, cb, user);
    }

    /// A horizontal slider over 0..0 until `sliderSetRange`.
    pub fn createSlider(self: *Context) Error!i32 {
        const id = libui_zig_create_slider(self.handle);
        return if (id > 0) id else Error.CreateFailed;
    }

    /// Range 0..max and keyboard step (0: max / 20).
    pub fn sliderSetRange(self: *Context, id: i32, max: i32, step: i32) bool {
        return libui_zig_slider_set_range(self.handle, id, max, step) == 0;
    }

    /// Move the knob without reporting it; ignored (false) while the user drags.
    pub fn sliderSetValue(self: *Context, id: i32, value: i32) bool {
        return libui_zig_slider_set_value(self.handle, id, value) == 0;
    }

    pub fn sliderValue(self: *Context, id: i32) i32 {
        return libui_zig_slider_get_value(self.handle, id);
    }

    pub fn setSliderAction(self: *Context, id: i32, cb: ?SliderCallback, user: ?*anyopaque) bool {
        return libui_zig_slider_set_action(self.handle, id, cb, user) == 0;
    }

    /// Track, fill and knob colors; 0 keeps the default (explorer's palette).
    pub fn sliderSetColors(self: *Context, id: i32, track: u32, fill_color: u32, knob: u32) bool {
        return libui_zig_slider_set_colors(self.handle, id, track, fill_color, knob) == 0;
    }

    /// A button's icon (`Icon.*`) at `size_px` and its hover fill (0: none).
    pub fn setButtonIcon(self: *Context, id: i32, icon: u32, size_px: i32, hover_bg: u32) bool {
        return libui_zig_set_button_icon(self.handle, id, icon, size_px, hover_bg) == 0;
    }

    /// A ROW: children side by side at their preferred_h read as a WIDTH, the
    /// last one taking what is left (libui_row.h).
    pub fn createLayoutRow(self: *Context) Error!i32 {
        const id = libui_zig_create_row(self.handle);
        return if (id > 0) id else Error.CreateFailed;
    }

    /// A menu-bar component uses horizontal layout: children are placed side
    /// by side and their preferred_h is interpreted as preferred WIDTH.
    pub fn createRow(self: *Context) Error!i32 {
        const id = libui_zig_create_menu_bar(self.handle);
        return if (id > 0) id else Error.CreateFailed;
    }

    // ---- Component manipulation --------------------------------------------

    /// Append `child_id` as the last child of `parent_id`. Failures (an unknown
    /// id, or appending a component to itself) are silently ignored.
    pub fn appendChild(self: *Context, parent_id: i32, child_id: i32) void {
        libui_zig_append_child(self.handle, parent_id, child_id);
    }

    /// Copy `text` into the component. libui stores its own copy, so `text`
    /// only has to live for the duration of the call. Does not repaint by
    /// itself — pair it with markDirty when changing a live component.
    pub fn setText(self: *Context, id: i32, text: [*:0]const u8) void {
        libui_zig_set_text(self.handle, id, text);
    }

    /// Install `cb` and make the component clickable. `user` is stored as an
    /// opaque pointer and passed back on every call; it must outlive the
    /// context, since libui neither copies nor frees it.
    pub fn setClickCallback(self: *Context, id: i32, cb: ClickCallback, user: ?*anyopaque) void {
        libui_zig_set_button_action(self.handle, id, @ptrCast(cb), user);
    }

    /// Apply a Style to a component. bg and fg are always written, so a Style
    /// with defaulted colours resets them to 0xFF202833 / 0xFFFFFFFF. The
    /// remaining fields are written only when non-zero (clickable only when
    /// true), so a partially filled Style keeps the component's current
    /// geometry — a border colour needs either border or border_px set.
    pub fn style(self: *Context, id: i32, s: Style) void {
        libui_zig_set_bg_color(self.handle, id, s.bg);
        libui_zig_set_fg_color(self.handle, id, s.fg);
        if (s.border != 0 or s.border_px > 0) {
            libui_zig_set_border_color(self.handle, id, s.border);
        }
        if (s.preferred_h != 0) libui_zig_set_preferred_h(self.handle, id, s.preferred_h);
        if (s.pad != 0) libui_zig_set_padding_px(self.handle, id, s.pad);
        if (s.gap != 0) libui_zig_set_gap_px(self.handle, id, s.gap);
        if (s.border_px != 0) libui_zig_set_border_px(self.handle, id, s.border_px);
        if (s.clickable) libui_zig_set_clickable(self.handle, id, 1);
        if (s.radius != 0) libui_zig_set_radius(self.handle, id, s.radius);
    }
};
