//! gfx_compositor - the native windowing service ("gfx"), written in Zig.
//!
//! Window / surface model
//! ----------------------
//! A *window* is a rectangle the compositor owns: position, logical content
//! size, z-order, flags and a title.  Clients never draw into a window; they
//! draw into a *shared buffer* and hand it over.  The two are separate objects
//! with separate ids, and either can exist without the other.
//!
//! The client-side cycle is: GFX_IPC_CREATE_WINDOW (content width/height) ->
//! GFX_IPC_GET_SURFACE_SPEC (this service allocates nothing; it replies with the
//! stride and byte size a surface must satisfy) -> the client acquires a
//! transfer buffer it OWNS, lends it READ here, and registers it with
//! GFX_IPC_ATTACH_SURFACE -> the client renders into that buffer ->
//! GFX_IPC_PRESENT_WINDOW binds the surface to the window, optionally with a
//! damage-rect list carried INSIDE that same surface.  The window's
//! content rect is what the client sizes to; chrome (border, title bar, close
//! and maximize buttons, resize handle) is drawn OUTSIDE it by the compositor
//! unless GFX_WINDOW_FLAG_NO_CHROME is set.  A window with no presented buffer
//! yet is drawn as a placeholder.
//!
//! Composition runs into an off-screen backbuffer sized to the framebuffer, and
//! only the damaged region is copied out to the framebuffer.  A present with no
//! usable damage list degrades to a full repaint rather than failing.
//!
//! Shared-buffer ownership
//! -----------------------
//! Ownership is per owning *process*, not per endpoint: a client may drive its
//! window from any endpoint its process owns, which is what lets a caller use a
//! separate reply endpoint for synchronous requests while events are pushed to
//! the window's owner endpoint.  Every mutating request is checked with
//! same_owner() and answered WASMOS_ERR_GFX_PERMISSION otherwise.
//!
//! The rules a client must respect:
//!   - A buffer allocated *bound* to a window (window_id != 0 in the alloc
//!     request) must match that window's current size exactly, and may only be
//!     presented to that window and only while the window's generation is
//!     unchanged — a resize bumps the generation and retires the binding.
//!   - Presenting makes the buffer the window's current one: the slot enters
//!     the `acquired` state, and the buffer it replaces returns to `allocated`.
//!     The compositor reads the current buffer on every composite -- not only
//!     at a present -- so a client that draws into it shows half-drawn frames;
//!     the intended pattern is a pair of buffers presented in turn, drawing
//!     into the one that is not current.  A buffer that is another window's
//!     current one is refused with WASMOS_ERR_GFX_BUSY.
//!   - The buffer must be at least as large as the window in both dimensions;
//!     larger is allowed (the excess is not drawn).
//!   - GFX_IPC_RELEASE_SHARED_BUFFER is refused with WASMOS_ERR_GFX_BUSY while
//!     the buffer is any window's current buffer, so a client must present
//!     another buffer (or destroy the window) first.
//!   - Destroying a window does not free its buffers.  Windows and buffers whose
//!     owner endpoint is no longer alive are reclaimed by the periodic idle
//!     housekeeping pass, which also drops the borrow's mapping — a client that
//!     exits without releasing does not leak indefinitely, but the reclaim is
//!     not immediate.
//!
//! Input, and the deal with the vt
//! -------------------------------
//! The compositor is not a keymap decoder.  The vt owns every scancode in the
//! system and forwards already-decoded keys for slot vt-0 as
//! VT_IPC_KEY_FORWARD (arg0=Unicode code point, arg1=raw set-1 scancode,
//! arg2=flags).  Each becomes a GFX_EVENT_KEY for the focused window's owner:
//! arg1 the code point (0 for a key with no character, e.g. arrows and
//! function keys), arg2 the flags word unchanged (bit0=down, bit1=extended,
//! bit2=shift, bit3=ctrl, bit4=altgr), so key *releases* arrive too, and arg3
//! the scancode.  Events wait in the owner endpoint's queue until it fetches
//! them (GFX_IPC_EVENTS_PENDING, then GFX_IPC_FETCH_EVENTS) as
//! gfx_event_record_t: the window, the event_type and the event's payload
//! words; see gfx_ipc.h for the per-event-type meaning.
//! Pointer input comes straight from the mouse driver instead, since it needs
//! no decoding; its wheel travel (MOUSE_IPC_MOVE_NOTIFY arg3) becomes a
//! GFX_EVENT_WHEEL for the window whose content is under the pointer.  Both are
//! taken only from the process they belong to (the bound "vt" and "mouse"):
//! anyone can send to this endpoint, and forged input would type and click for
//! the user (#589).
//!
//! Framebuffer ownership is arbitrated by the vt as well: the compositor owns
//! the framebuffer only while vt-0 is the visible slot.  The vt announces every
//! change with VT_IPC_VIS_NOTIFY; on hide the compositor stops drawing entirely
//! and answers VT_IPC_VIS_RELEASED, after which the vt repaints its text slot
//! over any frame composed before the notify arrived; on show it repaints the
//! whole screen, because the vt's text rendering left console content behind.  The compositor requests the switch to vt-0 once,
//! when its first window appears, and never auto-switches again — moving between
//! slots afterwards is a user action.
const blit = @import("blit.zig");
const spaces = @import("spaces.zig");
const event_queue = @import("event_queue.zig");
const c = @import("gfx_c");
const sys = @import("libsys");
const std = @import("std");

// Native-ABI return codes and the sentinel for "no endpoint", mirroring the C
// side; an endpoint field equal to IPC_ENDPOINT_NONE means unset, not endpoint 0.
const IPC_OK: i32 = 0;
const IPC_EMPTY: i32 = 1;
const IPC_ENDPOINT_NONE: u32 = 0xFFFF_FFFF;
// Seed for request ids this service originates.  Distinct per service so a
// stray reply is attributable to its originator rather than being ambiguous.
const GFX_REQUEST_BASE: u32 = 0x7000;
// Offset above GFX_REQUEST_BASE of the fixed request ids this service sends
// synchronously (mode-switch queries); the loop's own intents draw from
// GFX_REQUEST_BASE + 0x8000.
const GFX_FIXED_REQ_OFFSET: u32 = 2048;
// Fixed table sizes; each is a statically allocated array, so these are the hard
// ceilings on the service.  Windows and buffers are separate objects with
// separate lifetimes, which is why there are twice as many buffer slots as
// window slots, since a double-buffering client holds two.  Exceeding either
// answers WASMOS_ERR_GFX_BUSY.  GFX_MAX_DAMAGE_RECTS bounds a single present's
// damage list; a larger count is treated as "damage unknown" and degrades to a
// full repaint instead of failing.  GFX_EVENTS_PER_CLIENT bounds each owner
// endpoint's own event queue (event_queue.zig): a client that stops fetching
// loses its own oldest events, and no one else's.
// TODO(#600): the window, buffer and per-client event tables are fixed: a 33rd
// window, a 65th surface or a 33rd endpoint with events queued is refused
// however much memory is free.
const GFX_MAX_WINDOWS: usize = 32;
const GFX_MAX_BUFFERS: usize = 64;
const GFX_MAX_DAMAGE_RECTS: u32 = 256;
const GFX_EVENTS_PER_CLIENT: usize = 64;
// How long an endpoint told of its events may go without fetching them empty
// before it is told again: one second.
const GFX_EVENTS_RENOTIFY_TICKS: u32 = c.WASMOS_SCHED_TICK_HZ;
// Title-bar text rendering.  Glyphs are rasterised through the font service and
// cached by codepoint in a fixed GFX_MAX_GLYPH_CACHE-entry table; a rendered
// title run is cached per window as well.  GFX_MAX_GLYPH_BYTES caps the coverage
// mask of both a single glyph and a whole title run — anything larger is not
// cached and the text is skipped rather than clipped.  GFX_MAX_TITLE_LABEL is
// the label length actually drawn in the chrome, independent of the 47-byte
// title a client may set.  TITLE_GLYPHS is the character set primed into the
// cache at startup, one glyph per idle pass.
const GFX_MAX_GLYPH_CACHE: usize = 64;
const GFX_MAX_GLYPH_BYTES: usize = 4096;
const GFX_MAX_TITLE_LABEL: usize = 24;
// The title font is opened lazily from the idle path once the font watch has
// reported a provider, and again after a provider change — but only on idle
// passes where the housekeeping counter clears FONT_INIT_RETRY_MASK, i.e. one
// attempt per 64 idle passes, and only while at least one window exists.  Retrying stops on the
// first success or on a hard failure, which leaves windows with untitled chrome.
const FONT_INIT_RETRY_MASK: u32 = 0x3F;
const TITLE_GLYPHS: []const u8 = "win 0123456789abcdefghijklmnopqrstuvwxyzABCDEFGHIJKLMNOPQRSTUVWXYZ -_.";
const GFX_TITLE_TEXT_ENABLED: bool = true;
const build_options = @import("build_options");
/// Enable per-event serial traces for click/pointer/present debugging.
/// Controlled by the WASMOS_TRACE Kconfig option (mirrors the C-side WASMOS_TRACE flag).
const GFX_TRACE: bool = build_options.gfx_trace;
// Accepted range for a window's (and a shared buffer's) content dimensions, in
// pixels.  Both create and resize validate against these and answer
// WASMOS_ERR_GFX_INVALID outside them; the range is deliberately independent of
// the current display size, so a window may be larger than the screen.
const GFX_WINDOW_MIN_DIM: u32 = 1;
const GFX_WINDOW_MAX_DIM: u32 = 8192;
// Zig-side copies of the GFX_WINDOW_FLAG_* bits declared in gfx_ipc.h; the C
// header spells them as macros, which translate-c does not surface as constants.
// They must stay bit-for-bit identical to that header, since a client sets them
// through GFX_IPC_SET_WINDOW_FLAGS.
const GFX_WINDOW_FLAG_TOPMOST: u32 = 1 << 0;
const GFX_WINDOW_FLAG_NO_CHROME: u32 = 1 << 1;
const GFX_WINDOW_FLAG_INVISIBLE: u32 = 1 << 2;
const GFX_WINDOW_FLAG_PASSTHROUGH_ZERO: u32 = 1 << 3;
const GFX_WINDOW_FLAG_NO_ACTIVATE: u32 = 1 << 4;
const GFX_WINDOW_FLAG_NO_CONTENT: u32 = 1 << 5;
const GFX_WINDOW_FLAG_NO_TASK_LIST: u32 = 1 << 6;
const GFX_WINDOW_FLAG_SYSTEM_MODAL: u32 = 1 << 7;
const GFX_WINDOW_FLAG_BOTTOM: u32 = 1 << 8;
const GFX_WINDOW_FLAG_ALL_SPACES: u32 = 1 << 9;
const GFX_WINDOW_FLAG_RESERVE_TOP: u32 = 1 << 10;
const GFX_WINDOW_FLAG_FULLSCREEN: u32 = 1 << 11;
const GFX_WINDOW_FLAG_FULLSCREEN_WITH_BAR: u32 = 1 << 12;
const GFX_WINDOW_FLAG_GRAB_SPACE_KEYS: u32 = 1 << 13;
/// Either fullscreen variant: a window with one has a space of its own.
const GFX_WINDOW_FLAGS_FULLSCREEN: u32 = GFX_WINDOW_FLAG_FULLSCREEN | GFX_WINDOW_FLAG_FULLSCREEN_WITH_BAR;
// Set-1 scancodes of the arrow keys that switch spaces with Ctrl (extended).
const SCANCODE_LEFT: u32 = 0x4B;
const SCANCODE_RIGHT: u32 = 0x4D;
// Backdrop under a system-modal window: the scene below it, box-blurred
// (BLUR_RADIUS pixels, BLUR_PASSES times, which approaches a Gaussian) and
// darkened to BACKDROP_SHADE/256 of its brightness.
const BLUR_RADIUS: usize = 6;
const BLUR_PASSES: usize = 3;
const BACKDROP_SHADE: u32 = 150;
// Longest row or column the blur handles; a larger display gets the shade only.
const BLUR_LINE_MAX: usize = 8192;
// Z value assigned to a GFX_WINDOW_FLAG_TOPMOST window so it sorts above every
// normally stacked window, which are numbered upward from 1 as they are raised.
// One below u32 max, leaving headroom above it.
const GFX_WINDOW_Z_SYSTEM: u32 = 0xFFFF_FFFE;
// Z value assigned to a GFX_WINDOW_FLAG_BOTTOM window: below every normally
// stacked window, whose numbers start at 1 and skip 0 when they wrap.
const GFX_WINDOW_Z_DESKTOP: u32 = 0;
// Page granularity of the buffer allocator: a surface is rounded
// up to a whole number of these.
const PAGE_SIZE: u64 = 4096;
// Dimensions of the built-in mouse cursor bitmap, in pixels.
const CURSOR_W: i32 = 9;
const CURSOR_H: i32 = 14;
// Pointer gesture recognition, in scheduler ticks and pixels.  A press/release
// pair within POINTER_GESTURE_CLICK_TICKS is a click; a second click within
// POINTER_GESTURE_DOUBLE_TICKS of the first is a double click.  Movement up to
// POINTER_GESTURE_SLOP pixels from the press point does not start a drag, so a
// click with a slightly shaky pointer is still a click.
const POINTER_GESTURE_CLICK_TICKS: u32 = 100;
const POINTER_GESTURE_DOUBLE_TICKS: u32 = 100;
const POINTER_GESTURE_SLOP: i32 = 4;
// Window chrome geometry in pixels: the frame drawn around a window's content
// rect and the hit boxes inside it.  A chromed window's on-screen extent is its
// content width plus 2*CHROME_BORDER, and its content height plus CHROME_TITLE_H
// (above) plus CHROME_BORDER (below); GFX_WINDOW_FLAG_NO_CHROME makes the outer
// rect equal the content rect.  CHROME_MAX_HIT_W is the maximize button's hit
// box and is deliberately wider than the drawn CHROME_MAX_SZ button.
const CHROME_BORDER: i32 = 1;
const CHROME_TITLE_H: i32 = 24;
const CHROME_CLOSE_SZ: i32 = 14;
// The close button sits CHROME_CLOSE_PAD inside the right edge, clear of the
// rounded corner's arc (blit.CORNER_R).
const CHROME_CLOSE_PAD: i32 = 6;
const CHROME_MAX_SZ: i32 = 14;
const CHROME_MAX_PAD: i32 = 3;
const CHROME_BTN_GAP: i32 = 4;
const CHROME_MAX_HIT_W: i32 = 30;
const CHROME_RESIZE_HANDLE_SZ: i32 = 12;
const CHROME_TITLE_FONT_PX: u32 = 14;

var g_api: ?*c.wasmos_driver_api_t = null;
var g_proc_endpoint: u32 = IPC_ENDPOINT_NONE;
var g_gfx_endpoint: u32 = IPC_ENDPOINT_NONE;
var g_fb_endpoint: u32 = IPC_ENDPOINT_NONE;
var g_vt_endpoint: u32 = IPC_ENDPOINT_NONE;
var g_mouse_endpoint: u32 = IPC_ENDPOINT_NONE;
var g_font_endpoint: u32 = IPC_ENDPOINT_NONE;
var g_font_title_handle: u32 = 0;
var g_font_init_failed: bool = false;
var g_font_prime_index: usize = 0;
// True while vt-0 (the compositor) is the visible slot and thus owns the
// framebuffer.  Set at startup and thereafter driven by the vt's
// VT_IPC_VIS_NOTIFY as the user switches ttys; the compositor only draws to the
// framebuffer while this is true.
var g_overlay_locked: bool = false;
// The compositor requests the framebuffer once, when the first window appears.
// After that it never auto-switches away from or back to vt-0 — switching is
// user-driven (Ctrl+Shift+Fn / the CLI `tty` command).
var g_did_startup_switch: bool = false;
var g_next_window_id: u32 = 1;
var g_next_z: u32 = 1;
var g_focused_window_id: u32 = 0;
var g_drag_window_id: u32 = 0;
var g_resize_window_id: u32 = 0;
// True from a left press the chrome takes (close, maximize, resize handle,
// title bar) until that button is released. The resize handle lies inside the
// content rect, so without it the press that starts a resize would also reach
// the window as a content press. The left button's press and release belong
// to the chrome: the window's pointer and gesture streams see the left button
// up throughout, while other buttons and plain moves still reach it.
var g_chrome_press: bool = false;
var g_pointer_x: i32 = 0;
var g_pointer_y: i32 = 0;
var g_pointer_buttons: u32 = 0;
var g_rng_state: u32 = 0xA5A5_5A5A;
var g_damage_marker_logged: bool = false;
var g_window_owner_deny_logged: bool = false;
var g_buffer_owner_deny_logged: bool = false;
var g_idle_housekeeping_counter: u32 = 0;
var g_runtime_lookup_req_id: u32 = GFX_REQUEST_BASE + 0x4000;
var g_title_dbg_open_fail_logged: bool = false;
var g_title_dbg_prime_fail_logged: bool = false;
var g_dirty_pending: bool = false;
var g_dirty_full: bool = false;
var g_dirty_rect: c.gfx_rect_t = .{ .x = 0, .y = 0, .w = 0, .h = 0 };
/// The spaces (docs/architecture/20-graphics-framebuffer-and-compositor.md,
/// "Spaces"): positions 0..g_space_count-1, the one at g_active_space shown.
/// A space has no record of its own: each window names its space's position
/// (window_slot_t.space), and a space is a fullscreen space while a
/// fullscreen window is on it, so there is always at least one plain space.
var g_space_count: u32 = 1;
var g_active_space: u32 = 0;
/// The scancode of the Ctrl+arrow press take_space_key took, 0 for none: its
/// release is taken too.
var g_space_key_down: u32 = 0;

const pointer_button_state_t = struct {
    active: bool = false,
    dragging: bool = false,
    window_id: u32 = 0,
    down_x: i32 = 0,
    down_y: i32 = 0,
    last_x: i32 = 0,
    last_y: i32 = 0,
    down_tick: u32 = 0,
};

const pointer_click_state_t = struct {
    valid: bool = false,
    window_id: u32 = 0,
    x: i32 = 0,
    y: i32 = 0,
    tick: u32 = 0,
};

var g_fb_info: c.nd_framebuffer_info_t = .{
    .framebuffer_base = 0,
    .framebuffer_size = 0,
    .framebuffer_width = 0,
    .framebuffer_height = 0,
    .framebuffer_stride = 0,
    .framebuffer_gop_pixel_format = 0,
};
var g_fb_info_valid: bool = false;
var g_fb_pixels: ?[*]volatile u32 = null;
var g_fb_buffer_id: u32 = 0;
var g_backbuffer_pixels: ?[*]u32 = null;
var g_backbuffer_buffer_id: u32 = 0;
var g_backbuffer_capacity_bytes: u32 = 0;

/// The system-modal window (GFX_WINDOW_FLAG_SYSTEM_MODAL, visible), 0 for
/// none. While there is one it holds the focus and every pointer event, and the
/// rest of the screen is the frozen, blurred backdrop beneath it.
var g_modal_window_id: u32 = 0;
/// The window that had the focus when the modal window came up; it gets the
/// focus back when the modal window goes, if it is still there.
var g_modal_prev_focus_id: u32 = 0;
/// The backdrop: a private transfer buffer holding the scene as it was when
/// the modal window came up, blurred, at the geometry it was made for.
var g_backdrop_pixels: ?[*]u32 = null;
var g_backdrop_buffer_id: u32 = 0;
var g_backdrop_width: u32 = 0;
var g_backdrop_height: u32 = 0;
var g_backdrop_stride: u32 = 0;
/// No memory for a backdrop at the recorded geometry: not asked again until
/// the geometry changes or the next modal window.
var g_backdrop_failed: bool = false;
var g_blur_in: [BLUR_LINE_MAX]u32 = undefined;
var g_blur_out: [BLUR_LINE_MAX]u32 = undefined;

const GFX_WINDOW_TITLE_MAX: usize = 47;

const window_slot_t = struct {
    in_use: bool = false,
    owner_endpoint: u32 = IPC_ENDPOINT_NONE,
    window_id: u32 = 0,
    x: i32 = 0,
    y: i32 = 0,
    width: u32 = 0,
    height: u32 = 0,
    z: u32 = 0,
    generation: u32 = 1,
    current_buffer_id: u32 = 0,
    is_maximized: bool = false,
    restore_x: i32 = 0,
    restore_y: i32 = 0,
    restore_w: u32 = 0,
    restore_h: u32 = 0,
    flags: u32 = 0,
    title: [48]u8 = @splat(0),
    title_len: u8 = 0,
    /// The window this one is transient for (GFX_IPC_SET_WINDOW_PARENT), 0
    /// for none. Window ids are never reused, so a link to a window that has
    /// gone simply finds nothing.
    parent_window_id: u32 = 0,
    /// An endpoint whose process may make its windows transient for this one
    /// (GFX_IPC_ALLOW_TRANSIENT), IPC_ENDPOINT_NONE for none.
    transient_grantee: u32 = IPC_ENDPOINT_NONE,
    /// The position of the space the window is on; not consulted for an
    /// ALL_SPACES window. Renumbered as spaces come and go (spaces.zig).
    space: u32 = 0,
    /// The geometry a fullscreen window had before it went fullscreen,
    /// given back when the flag is cleared.
    fs_restore_x: i32 = 0,
    fs_restore_y: i32 = 0,
    fs_restore_w: u32 = 0,
    fs_restore_h: u32 = 0,
};

const buffer_state_t = enum(u8) {
    allocated = 0,
    acquired = 1,
};

const buffer_slot_t = struct {
    in_use: bool = false,
    owner_endpoint: u32 = IPC_ENDPOINT_NONE,
    buffer_id: u32 = 0,
    width: u32 = 0,
    height: u32 = 0,
    stride_bytes: u32 = 0,
    state: buffer_state_t = .allocated,
    bound_window_id: u32 = 0,
    bound_window_generation: u32 = 0,
    // Cached mapping — set when the slot is filled, valid until it is freed.
    // Avoids a kernel map/unmap on every composite call.
    mapped_pixels: ?[*]const u32 = null,
    // The client's borrow of this surface. Every surface is client-owned: this
    // service maps it with xfer_buffer_map_borrowed and its storage belongs to
    // the client, so freeing a slot unmaps the borrow and nothing else.
    borrow_id: u32 = 0,
};

const glyph_cache_entry_t = struct {
    valid: bool = false,
    codepoint: u32 = 0,
    w: i32 = 0,
    h: i32 = 0,
    x0: i16 = 0,
    y0: i16 = 0,
    mask_len: usize = 0,
    mask_data: [GFX_MAX_GLYPH_BYTES]u8 = @splat(0),
};

var g_windows: [GFX_MAX_WINDOWS]window_slot_t = @splat(.{});
var g_buffers: [GFX_MAX_BUFFERS]buffer_slot_t = @splat(.{});
// Every endpoint that receives events owns at least one window, so no more
// than GFX_MAX_WINDOWS endpoints have events queued at once.
var g_events: event_queue.Clients(GFX_MAX_WINDOWS, GFX_EVENTS_PER_CLIENT) = .{};
var g_glyph_cache: [GFX_MAX_GLYPH_CACHE]glyph_cache_entry_t = @splat(.{});
const title_run_cache_entry_t = struct {
    valid: bool = false,
    window_id: u32 = 0,
    window_generation: u32 = 0,
    label_len: usize = 0,
    label: [GFX_MAX_TITLE_LABEL]u8 = @splat(0),
    w: i32 = 0,
    h: i32 = 0,
    x0: i16 = 0,
    y0: i16 = 0,
    advance_x: i32 = 0,
    mask_len: usize = 0,
    mask_data: [GFX_MAX_GLYPH_BYTES]u8 = @splat(0),
};
var g_title_run_cache: [GFX_MAX_WINDOWS]title_run_cache_entry_t = @splat(.{});
var g_pointer_left_state: pointer_button_state_t = .{};
var g_pointer_right_state: pointer_button_state_t = .{};
var g_last_left_click: pointer_click_state_t = .{};
var g_font_text_buffer_id: u32 = 0;
var g_font_text_borrow_id: u32 = 0;
var g_font_text_ptr: ?[*]u8 = null;
var g_font_text_cap: usize = 0;
var g_font_mask_buffer_id: u32 = 0;
var g_font_mask_borrow_id: u32 = 0;
var g_font_mask_ptr: ?[*]u8 = null;
var g_font_mask_cap: usize = 0;
var g_ipc_loop: sys.NativeEventLoop = undefined;
// Peers are followed by name ("service-name watches" in wasmos/libsys.h): each
// is used from the moment it registers, and again when a restarted provider
// registers anew.  A peer's WASMOS_IPC_HANGUP drops its endpoint and forgets the
// watch's last report, because a restarted provider can come back on its
// predecessor's endpoint id.  Watch records are zero before their first start.
var g_watch_set: sys.NativeSvcWatchSet = std.mem.zeroes(sys.NativeSvcWatchSet);
var g_watch_fb: sys.NativeSvcWatch = std.mem.zeroes(sys.NativeSvcWatch);
var g_watch_vt: sys.NativeSvcWatch = std.mem.zeroes(sys.NativeSvcWatch);
var g_watch_mouse: sys.NativeSvcWatch = std.mem.zeroes(sys.NativeSvcWatch);
var g_watch_font: sys.NativeSvcWatch = std.mem.zeroes(sys.NativeSvcWatch);
var g_watch_display: sys.NativeSvcWatch = std.mem.zeroes(sys.NativeSvcWatch);

// The display presenter ("display", DISPLAY_IPC_FLUSH_REQ), present only when
// the scanout must be flushed to be seen (virtio-gpu). Every composed region is
// reported to it. One flush is in flight at a time: the descriptor buffer is
// this service's and is rewritten only after the answer, so damage composed
// meanwhile is accumulated in g_display_damage and sent next.
/// DISPLAY_FLUSH_DESC_SIZE(1): the header and one rect.
const DISPLAY_FLUSH_ONE_RECT_BYTES: u32 = @offsetOf(c.wasmos_display_flush_desc_t, "rects") + @sizeOf(c.wasmos_display_rect_t);
var g_display_endpoint: u32 = IPC_ENDPOINT_NONE;
var g_display_buffer_id: u32 = 0;
var g_display_desc: ?*c.wasmos_display_flush_desc_t = null;
/// Request id of the flush in flight, 0 when none. Flushes are plain sends,
/// answered through the DISPLAY_IPC_RESP/ERROR handlers rather than an intent;
/// an answer counts only when it is the presenter's answer to this request
/// (sender and id), the same rule a loop intent applies.
var g_display_request: u32 = 0;
var g_display_next_request: u32 = DISPLAY_REQUEST_BASE;
/// A request-id range of its own, apart from the loop's intents.
const DISPLAY_REQUEST_BASE: u32 = 0x7D00_0000;
var g_display_damage: c.gfx_rect_t = .{ .x = 0, .y = 0, .w = 0, .h = 0 };
// Request in flight to the fb (probe chain) and to the mouse (subscribe), 0 for
// none; cancelled when that peer goes away so its intent slot is not stranded.
var g_fb_request: u32 = 0;
var g_mouse_request: u32 = 0;
var g_mode_probe_next: u32 = 0;
var g_mode_probe_count: u32 = 0;
// A font provider change (bind or hangup) waits here for apply_font_peer_change
// at the top of the main loop.  A bind can be dispatched inside the nested
// reply wait of a synchronous font call, and swapping the endpoint or releasing
// the lent buffers there would pull them from under that call.
var g_font_change_pending: bool = false;
var g_font_next_endpoint: u32 = IPC_ENDPOINT_NONE;
// Set when the process manager refuses the "gfx" registration; the main loop
// then returns WASMOS_ERR_DRIVER_REGISTER.
var g_register_failed: bool = false;

// The sysfs owner (docs/architecture/40-sysfs.md): /sys/gfx and its LEAF
// /sys/gfx/pointer. The owner has an endpoint and a loop of its own, since the
// helper's loop serves nothing but the owner (wasmos/libsys_native.h, "sysfs
// owners"); the main loop polls both. A compositor whose owner could not start
// serves everything else and publishes nothing.
var g_sysfs_endpoint: u32 = IPC_ENDPOINT_NONE;
var g_sysfs_loop: sys.NativeEventLoop = undefined;
var g_sysfs_owner: sys.NativeSysfsOwner = std.mem.zeroes(sys.NativeSysfsOwner);
var g_sysfs_active: bool = false;
/// The owner loop's request ids, apart from the main loop's and the display's.
const SYSFS_REQUEST_BASE: u32 = 0x7B00_0000;
/// The owner's tokens: its only nodes, which live as long as the compositor.
const SYSFS_TOKEN_DIR: u64 = 1;
const SYSFS_TOKEN_POINTER: u64 = 2;
// The idle wait's select set over g_gfx_endpoint and g_sysfs_endpoint, so a
// render is served at once; 0 when there is none and the idle wait is on
// g_gfx_endpoint alone, which serves a render within GFX_IDLE_WAIT_MS.
var g_idle_select: u32 = 0;

fn api() *c.wasmos_driver_api_t {
    return g_api.?;
}

fn ctxId() u32 {
    return api().sched_current_pid.?();
}

fn logMsg(msg: []const u8) void {
    _ = api().console_write.?(msg.ptr, @intCast(msg.len));
}

fn logHex32(prefix: []const u8, v: u32) void {
    var buf: [64]u8 = undefined;
    var n: usize = 0;
    var i: usize = 0;
    while (i < prefix.len and n < buf.len) : (i += 1) {
        buf[n] = prefix[i];
        n += 1;
    }
    if (n + 10 >= buf.len) return;
    buf[n] = '0';
    n += 1;
    buf[n] = 'x';
    n += 1;
    const hex = "0123456789abcdef";
    var shift: i32 = 28;
    while (shift >= 0) : (shift -= 4) {
        const d: u8 = @intCast((v >> @intCast(shift)) & 0xF);
        buf[n] = hex[d];
        n += 1;
    }
    buf[n] = '\n';
    n += 1;
    _ = api().console_write.?(buf[0..n].ptr, @intCast(n));
}

fn logModeResolution(width: u32, height: u32) void {
    var buf: [48]u8 = undefined;
    var n: usize = 0;
    const prefix = "[gfx] fb mode ";
    var i: usize = 0;
    while (i < prefix.len and n < buf.len) : (i += 1) {
        buf[n] = prefix[i];
        n += 1;
    }

    n += append_u32_decimal(buf[n..], width);
    if (n < buf.len) {
        buf[n] = 'x';
        n += 1;
    }
    n += append_u32_decimal(buf[n..], height);
    if (n < buf.len) {
        buf[n] = '\n';
        n += 1;
    }
    _ = api().console_write.?(buf[0..n].ptr, @intCast(n));
}

fn append_u32_decimal(dst: []u8, v: u32) usize {
    if (dst.len == 0) return 0;
    if (v == 0) {
        dst[0] = '0';
        return 1;
    }
    var tmp: [10]u8 = undefined;
    var t: usize = 0;
    var cur = v;
    while (cur > 0 and t < tmp.len) : (t += 1) {
        tmp[t] = @as(u8, @intCast('0' + (cur % 10)));
        cur /= 10;
    }
    var out: usize = 0;
    while (out < t and out < dst.len) : (out += 1) {
        dst[out] = tmp[t - 1 - out];
    }
    return out;
}

fn packFbPixel(r: u32, g: u32, b: u32) u32 {
    const fmt = g_fb_info.framebuffer_gop_pixel_format & 0xF;
    // GOP PixelFormat:
    // 0 = PixelRedGreenBlueReserved8BitPerColor
    // 1 = PixelBlueGreenRedReserved8BitPerColor
    // Fallback: treat as BGR layout used by common OVMF/QEMU paths.
    return switch (fmt) {
        0 => (0xFF << 24) | (b << 16) | (g << 8) | r,
        1 => (0xFF << 24) | (r << 16) | (g << 8) | b,
        else => (0xFF << 24) | (r << 16) | (g << 8) | b,
    };
}

fn rand_u32() u32 {
    var x = g_rng_state;
    if (x == 0) x = 0x6D2B_79F5;
    x ^= x << 13;
    x ^= x >> 17;
    x ^= x << 5;
    g_rng_state = x;
    return x;
}

fn ipc_msg(raw: ?*const anyopaque) *const c.nd_ipc_message_t {
    return @ptrCast(@alignCast(raw.?));
}

/// Send a request whose reply `on_reply` receives from the main loop.  Returns
/// the request id, or 0 when the intent table is full or the send fails.
fn send_intent(destination: u32, msg_type: u32, arg0: u32, arg1: u32, arg2: u32, arg3: u32, on_reply: *const fn (?*anyopaque, ?*const anyopaque) callconv(.c) void) u32 {
    var request_id: u32 = 0;
    if (sys.intentSend(&g_ipc_loop, destination, g_gfx_endpoint, msg_type, arg0, arg1, arg2, arg3, on_reply, null, &request_id) != 0) {
        return 0;
    }
    return request_id;
}

/// Send a request whose reply this service does not use.  The reply matches no
/// intent and no handler, so the loop drops it.  A full peer mailbox loses the
/// request; each caller repeats it on the peer's next bind.
fn send_oneway(destination: u32, msg_type: u32, arg0: u32) void {
    var m: c.nd_ipc_message_t = undefined;
    m.type = msg_type;
    m.source = g_gfx_endpoint;
    m.destination = destination;
    m.request_id = g_runtime_lookup_req_id;
    g_runtime_lookup_req_id +%= 1;
    m.arg0 = arg0;
    m.arg1 = 0;
    m.arg2 = 0;
    m.arg3 = 0;
    if (api().ipc_send.?(ctxId(), destination, &m) != 0) {
        logMsg("[gfx] peer request dropped\n");
    }
}

fn cancel_intent(request_id: *u32) void {
    if (request_id.* != 0) {
        sys.intentCancel(&g_ipc_loop, request_id.*);
        request_id.* = 0;
    }
}

fn on_register_reply(user: ?*anyopaque, raw: ?*const anyopaque) callconv(.c) void {
    _ = user;
    const msg = ipc_msg(raw);
    if (msg.type != c.SVC_IPC_REGISTER_RESP or msg.arg0 != 0) {
        logMsg("[gfx] register failed\n");
        g_register_failed = true;
        return;
    }
    // Ready only once "gfx" is registered, so a client the ready signal wakes
    // can resolve the name.
    api().proc_notify_ready.?();
}

fn register_gfx_name() bool {
    var args: [4]u32 = undefined;
    sys.packName16("gfx", &args);
    return send_intent(g_proc_endpoint, c.SVC_IPC_REGISTER_REQ, args[0], args[1], args[2], args[3], &on_register_reply) != 0;
}

// fb probes run as one chain (geometry, capabilities, then each mode in turn);
// g_fb_request is the step in flight, cancelled when the fb goes away.
fn on_fb_geometry(user: ?*anyopaque, raw: ?*const anyopaque) callconv(.c) void {
    _ = user;
    g_fb_request = 0;
    if (ipc_msg(raw).type == c.FBTEXT_IPC_RESP) {
        logMsg("[gfx] fb geometry cols/rows ok\n");
    } else {
        logMsg("[gfx] fb geometry probe failed\n");
    }
    g_fb_request = send_intent(g_fb_endpoint, c.FBTEXT_IPC_QUERY_CAPS_REQ, 0, 0, 0, 0, &on_fb_caps);
}

fn on_fb_caps(user: ?*anyopaque, raw: ?*const anyopaque) callconv(.c) void {
    _ = user;
    g_fb_request = 0;
    logMsg("[test] gfx compositor handshake ok\n");
    const msg = ipc_msg(raw);
    if (msg.type != c.FBTEXT_IPC_RESP) return;
    if ((msg.arg0 & c.FBTEXT_CAP_SET_RESOLUTION) == 0 or
        (msg.arg0 & c.FBTEXT_CAP_QUERY_MODES) == 0 or
        msg.arg1 == 0)
    {
        return;
    }
    logMsg("[gfx] fb mode-switch ipc available\n");
    logHex32("[gfx] fb mode count=", msg.arg1);
    g_mode_probe_count = if (msg.arg1 > 256) 256 else msg.arg1;
    g_mode_probe_next = 0;
    probe_next_fb_mode();
}

fn probe_next_fb_mode() void {
    if (g_mode_probe_next >= g_mode_probe_count) return;
    g_fb_request = send_intent(g_fb_endpoint, c.FBTEXT_IPC_QUERY_MODES_REQ, g_mode_probe_next, 0, 0, 0, &on_fb_mode);
}

fn on_fb_mode(user: ?*anyopaque, raw: ?*const anyopaque) callconv(.c) void {
    _ = user;
    g_fb_request = 0;
    const msg = ipc_msg(raw);
    if (msg.type != c.FBTEXT_IPC_RESP) return;
    logModeResolution(msg.arg0, msg.arg1);
    g_mode_probe_next += 1;
    probe_next_fb_mode();
}

fn on_fb_bound(user: ?*anyopaque, watch: [*c]sys.NativeSvcWatch, endpoint: u32) callconv(.c) void {
    _ = user;
    _ = watch;
    cancel_intent(&g_fb_request);
    g_fb_endpoint = endpoint;
    g_fb_request = send_intent(endpoint, c.FBTEXT_IPC_GEOMETRY_REQ, 0, 0, 0, 0, &on_fb_geometry);
    if (g_fb_request == 0) logMsg("[gfx] fb geometry probe failed\n");
    // An fb server clears the whole framebuffer and replays the early log before
    // it binds "fb" (fbtext_server.c), and a restarted one starts with the
    // overlay unlocked. While the compositor's slot is the visible one it claims
    // the overlay back and repaints everything that clear erased: when the fb
    // binds after the last window has opened, no later request repaints the
    // screen whole.
    if (g_overlay_locked) {
        fb_set_overlay_lock(true);
        request_repaint_full();
    }
}

fn on_vt_bound(user: ?*anyopaque, watch: [*c]sys.NativeSvcWatch, endpoint: u32) callconv(.c) void {
    _ = user;
    _ = watch;
    g_vt_endpoint = endpoint;
    // A restarted vt has no slot-0 sink; once the compositor has claimed slot 0
    // it claims it again from the new vt.
    if (g_did_startup_switch) try_switch_to_gfx_tty();
}

fn on_mouse_subscribed(user: ?*anyopaque, raw: ?*const anyopaque) callconv(.c) void {
    _ = user;
    g_mouse_request = 0;
    const msg = ipc_msg(raw);
    if (msg.type != c.MOUSE_IPC_SUBSCRIBE_RESP or msg.arg0 != 0) {
        logMsg("[gfx] mouse subscribe failed\n");
    }
}

fn on_mouse_bound(user: ?*anyopaque, watch: [*c]sys.NativeSvcWatch, endpoint: u32) callconv(.c) void {
    _ = user;
    _ = watch;
    cancel_intent(&g_mouse_request);
    g_mouse_endpoint = endpoint;
    g_mouse_request = send_intent(endpoint, c.MOUSE_IPC_SUBSCRIBE_REQ, 0, 0, 0, 0, &on_mouse_subscribed);
    if (g_mouse_request == 0) logMsg("[gfx] mouse subscribe failed\n");
}

fn display_union(a: c.gfx_rect_t, b: c.gfx_rect_t) c.gfx_rect_t {
    if (b.w <= 0 or b.h <= 0) return a;
    if (a.w <= 0 or a.h <= 0) return b;
    const x0 = @min(a.x, b.x);
    const y0 = @min(a.y, b.y);
    const x1 = @max(a.x + a.w, b.x + b.w);
    const y1 = @max(a.y + a.h, b.y + b.h);
    return .{ .x = x0, .y = y0, .w = x1 - x0, .h = y1 - y0 };
}

/// Sends the accumulated damage when no flush is in flight.
fn display_flush_send() void {
    if (g_display_request != 0 or g_display_endpoint == IPC_ENDPOINT_NONE) return;
    const desc = g_display_desc orelse return;
    const d = g_display_damage;
    if (d.w <= 0 or d.h <= 0) return;
    desc.version = c.DISPLAY_FLUSH_DESC_VERSION;
    desc.count = 1;
    desc.rects[0] = .{ .x = @intCast(d.x), .y = @intCast(d.y), .width = @intCast(d.w), .height = @intCast(d.h) };
    var m: c.nd_ipc_message_t = undefined;
    m.type = c.DISPLAY_IPC_FLUSH_REQ;
    m.source = g_gfx_endpoint;
    m.destination = g_display_endpoint;
    m.request_id = g_display_next_request;
    m.arg0 = g_display_buffer_id;
    m.arg1 = 0;
    m.arg2 = DISPLAY_FLUSH_ONE_RECT_BYTES;
    m.arg3 = 0;
    // A send the presenter's queue refuses keeps the damage for the next one.
    if (api().ipc_send.?(ctxId(), g_display_endpoint, &m) != 0) return;
    g_display_request = g_display_next_request;
    g_display_next_request = if (g_display_next_request == 0x7DFF_FFFF) DISPLAY_REQUEST_BASE else g_display_next_request + 1;
    g_display_damage = .{ .x = 0, .y = 0, .w = 0, .h = 0 };
}

/// DISPLAY_IPC_RESP / DISPLAY_IPC_ERROR: the presenter is done with the
/// descriptor. Only its answer to the flush in flight frees it; anything else
/// -- another sender, an answer to an earlier presenter's request -- is
/// dropped. A refused flush is not retried: the presenter's own periodic
/// present covers it, and the next compose reports its region anyway.
fn on_display_answer(user: ?*anyopaque, raw: ?*const anyopaque) callconv(.c) void {
    _ = user;
    const msg = ipc_msg(raw);
    if (g_display_request == 0 or msg.source != g_display_endpoint or msg.request_id != g_display_request) return;
    g_display_request = 0;
    display_flush_send();
}

/// Reports a region just written to the scanout. A no-op unless a presenter is
/// bound.
fn display_report(region: c.gfx_rect_t) void {
    if (g_display_endpoint == IPC_ENDPOINT_NONE) return;
    g_display_damage = display_union(g_display_damage, region);
    display_flush_send();
}

fn release_display_buffer() void {
    if (g_display_buffer_id != 0) _ = api().xfer_buffer_release.?(g_display_buffer_id);
    g_display_buffer_id = 0;
    g_display_desc = null;
}

/// A presenter registered (or a restarted one did): lend it a fresh descriptor
/// buffer READ and present the whole screen once. Releasing the old buffer
/// cascade-revokes its loan to the previous presenter.
fn on_display_bound(user: ?*anyopaque, watch: [*c]sys.NativeSvcWatch, endpoint: u32) callconv(.c) void {
    _ = user;
    _ = watch;
    g_display_request = 0;
    release_display_buffer();
    g_display_endpoint = IPC_ENDPOINT_NONE;
    var id: u32 = 0;
    const raw = api().xfer_buffer_acquire.?(c.ND_BUFFER_KIND_XFER, 4096, &id);
    if (raw == null or id == 0) {
        logMsg("[gfx] display buffer unavailable\n");
        return;
    }
    if (api().xfer_buffer_borrow.?(endpoint, id, c.ND_BUFFER_BORROW_READ) <= 0) {
        _ = api().xfer_buffer_release.?(id);
        logMsg("[gfx] display buffer loan refused\n");
        return;
    }
    g_display_buffer_id = id;
    g_display_desc = @ptrCast(@alignCast(raw.?));
    g_display_endpoint = endpoint;
    if (g_fb_info_valid) {
        display_report(.{ .x = 0, .y = 0, .w = @intCast(g_fb_info.framebuffer_width), .h = @intCast(g_fb_info.framebuffer_height) });
    }
}

fn on_font_bound(user: ?*anyopaque, watch: [*c]sys.NativeSvcWatch, endpoint: u32) callconv(.c) void {
    _ = user;
    _ = watch;
    g_font_next_endpoint = endpoint;
    g_font_change_pending = true;
}

fn on_peer_watch_failed(user: ?*anyopaque, watch: [*c]sys.NativeSvcWatch, status: i32) callconv(.c) void {
    _ = user;
    _ = watch;
    logHex32("[gfx] peer watch failed status=", @bitCast(status));
}

fn start_peer_watch(watch: *sys.NativeSvcWatch, name: [*:0]const u8, on_bind: sys.NativeSvcBindFn) void {
    if (sys.svcWatchStart(&g_watch_set, watch, name, 0, on_bind, &on_peer_watch_failed, null) != 0) {
        logMsg("[gfx] peer watch start failed\n");
    }
}

/// WASMOS_IPC_HANGUP: `arg0` is the endpoint of a process that ended after
/// sending to this service.  A peer's endpoint is dropped, its step in flight
/// cancelled, and its watch told to report the next bind even on the same
/// endpoint id.  The font provider change is deferred like a bind
/// (apply_font_peer_change).  Client endpoints are left to
/// cleanup_orphaned_state.
fn handle_peer_hangup(msg: *const c.nd_ipc_message_t) void {
    const ep = msg.arg0;
    if (ep == IPC_ENDPOINT_NONE) return;
    if (ep == g_fb_endpoint) {
        cancel_intent(&g_fb_request);
        g_fb_endpoint = IPC_ENDPOINT_NONE;
        sys.svcWatchForget(&g_watch_fb);
    }
    if (ep == g_vt_endpoint) {
        g_vt_endpoint = IPC_ENDPOINT_NONE;
        sys.svcWatchForget(&g_watch_vt);
    }
    if (ep == g_display_endpoint) {
        g_display_request = 0;
        release_display_buffer();
        g_display_endpoint = IPC_ENDPOINT_NONE;
        sys.svcWatchForget(&g_watch_display);
    }
    if (ep == g_mouse_endpoint) {
        cancel_intent(&g_mouse_request);
        g_mouse_endpoint = IPC_ENDPOINT_NONE;
        sys.svcWatchForget(&g_watch_mouse);
    }
    if (ep == g_font_endpoint or ep == g_font_next_endpoint) {
        if (!g_font_change_pending or g_font_next_endpoint == ep) {
            g_font_next_endpoint = IPC_ENDPOINT_NONE;
        }
        g_font_change_pending = true;
        sys.svcWatchForget(&g_watch_font);
    }
}

fn release_font_buffers() void {
    if (g_font_text_buffer_id != 0) _ = api().xfer_buffer_release.?(g_font_text_buffer_id);
    g_font_text_buffer_id = 0;
    g_font_text_borrow_id = 0;
    g_font_text_ptr = null;
    g_font_text_cap = 0;
    if (g_font_mask_buffer_id != 0) _ = api().xfer_buffer_release.?(g_font_mask_buffer_id);
    g_font_mask_buffer_id = 0;
    g_font_mask_borrow_id = 0;
    g_font_mask_ptr = null;
    g_font_mask_cap = 0;
}

/// Switch to the font provider recorded by the last bind or hangup.  The lent
/// buffers are granted to the old provider, so they are released (which revokes
/// the grants) and re-lent to the new one on first use; the title font is
/// reopened lazily by ensure_font_title_ready_lazy.
fn apply_font_peer_change() void {
    if (!g_font_change_pending) return;
    g_font_change_pending = false;
    release_font_buffers();
    g_font_title_handle = 0;
    g_font_endpoint = g_font_next_endpoint;
    request_repaint_full();
}

fn open_title_font_handle() i32 {
    if (g_font_endpoint == IPC_ENDPOINT_NONE) return -1;
    var reply: c.nd_ipc_message_t = undefined;
    const req_id = g_runtime_lookup_req_id;
    g_runtime_lookup_req_id +%= 1;
    if (font_ipc_call_budgeted(g_font_endpoint, req_id, c.FONT_IPC_OPEN_FONT_REQ, c.FONT_ID_ROBOTO, CHROME_TITLE_FONT_PX, 0, 0, &reply, 32) != 0) {
        return -1;
    }
    if (reply.type != c.FONT_IPC_RESP or @as(i32, @bitCast(reply.arg0)) != c.WASMOS_ERR_NONE) {
        return -1;
    }
    g_font_title_handle = reply.arg1;
    return if (g_font_title_handle == 0) -1 else 0;
}

fn ensure_font_title_ready_lazy() void {
    if (g_font_title_handle != 0 or g_font_init_failed) return;
    if (g_font_endpoint == IPC_ENDPOINT_NONE) return;
    if (active_window_count() == 0) return;
    if ((g_idle_housekeeping_counter & FONT_INIT_RETRY_MASK) != 0) return;
    if (open_title_font_handle() != 0) {
        if (!g_title_dbg_open_fail_logged) {
            g_title_dbg_open_fail_logged = true;
            logMsg("[dbg-title] font open failed\n");
        }
        return;
    }
    request_repaint_full();
}
fn endpoint_alive(endpoint: u32) bool {
    if (endpoint == IPC_ENDPOINT_NONE) return false;
    if (api().ipc_endpoint_owner == null) return true;
    var owner_context_id: u32 = 0;
    return api().ipc_endpoint_owner.?(endpoint, &owner_context_id) == 0;
}

fn prune_events_for_dead_endpoints() void {
    g_events.dropIf({}, struct {
        fn f(_: void, endpoint: u32, ev: event_queue.Event) bool {
            _ = ev;
            return !endpoint_alive(endpoint);
        }
    }.f);
}

fn cleanup_orphaned_state() void {
    var changed = false;
    // The spaces of dead fullscreen windows, ended once every dead window is
    // gone, so the focus hand-off that ending one runs meets only live ones.
    var fs_spaces: [GFX_MAX_WINDOWS]u32 = undefined;
    var fs_count: usize = 0;
    const old_strip = reserved_top_strip();
    var i: usize = 0;
    while (i < g_windows.len) : (i += 1) {
        if (!g_windows[i].in_use) continue;
        if (endpoint_alive(g_windows[i].owner_endpoint)) continue;
        // A modal window whose process ended is lifted first, as on destroy.
        g_windows[i].flags &= ~GFX_WINDOW_FLAG_SYSTEM_MODAL;
        modal_sync();
        if (g_focused_window_id == g_windows[i].window_id) {
            // A transient window whose process ended gives the focus back.
            focus_parent_or_blur(i);
            if (g_focused_window_id == g_windows[i].window_id) g_focused_window_id = 0;
        }
        if (window_is_fullscreen(g_windows[i])) {
            fs_spaces[fs_count] = g_windows[i].space;
            fs_count += 1;
        }
        g_windows[i] = .{};
        changed = true;
    }
    // Highest first: ending a space renumbers only the spaces after it.
    std.mem.sort(u32, fs_spaces[0..fs_count], {}, std.sort.desc(u32));
    for (fs_spaces[0..fs_count]) |pos| fullscreen_space_end(pos);
    refit_if_strip_moved(old_strip);

    i = 0;
    while (i < g_buffers.len) : (i += 1) {
        if (!g_buffers[i].in_use) continue;
        if (endpoint_alive(g_buffers[i].owner_endpoint)) continue;
        // A client that died without detaching still holds one of this
        // service's borrowed mappings (at most ND_BORROW_PER_OWNER_MAX), so
        // reclaiming the slot must drop the mapping too.
        if (g_buffers[i].borrow_id != 0) {
            _ = api().xfer_buffer_unmap_borrowed.?(g_buffers[i].borrow_id);
        }
        g_buffers[i] = .{};
        changed = true;
    }

    prune_events_for_dead_endpoints();
    if (changed) {
        modal_sync();
        sync_console_mode_for_windows();
        request_repaint_full();
    }
}

// TODO: the remaining synchronous request/reply sites (AGENTS.md) are the font
// calls (open_title_font_handle, the measure/raster pairs behind the title
// cache) and the display-mode switch (caps query + FBTEXT_IPC_SET_RESOLUTION_REQ
// in the GFX_IPC_SET_DISPLAY_MODE handler).  Each waits here in a nested poll
// that dispatches other messages re-entrantly, and a dead peer costs the full
// ~5 s wait.  They belong in deferred replies driven from the main loop.
fn ipc_call(destination: u32, request_id: u32, msg_type: u32, arg0: u32, arg1: u32, arg2: u32, arg3: u32, out: *c.nd_ipc_message_t) i32 {
    return ipc_call_budgeted(destination, request_id, msg_type, arg0, arg1, arg2, arg3, out, 1024);
}

// Reply-wait tuning for ipc_call_budgeted.  Each empty poll blocks the reply
// endpoint for up to GFX_CALL_WAIT_MS; callers pass a much larger
// max_empty_polls budget, which is clamped to GFX_CALL_MAX_EMPTY_WAITS so a lost
// reply gives up after ~5 s (250 x 20 ms) instead of tens of seconds.
const GFX_CALL_WAIT_MS: u32 = 20;
const GFX_CALL_MAX_EMPTY_WAITS: u32 = 250;

// TODO(#1034): a synchronous call -- send, then poll g_ipc_loop alone until the
// reply. Nothing else is served meanwhile: a /sys/gfx/pointer render waits it
// out, and an fb mode call (up to ~5 s) can outlast sysfs's render deadline, so
// an OPEN of the node during a mode change fails.
fn ipc_call_budgeted(destination: u32, request_id: u32, msg_type: u32, arg0: u32, arg1: u32, arg2: u32, arg3: u32, out: *c.nd_ipc_message_t, max_empty_polls: u32) i32 {
    const cb_store = struct {
        fn onResolve(user: ?*anyopaque, msg_raw: ?*const anyopaque) callconv(.c) void {
            const state: *struct { done: bool, resp: c.nd_ipc_message_t } = @ptrCast(@alignCast(user.?));
            const msg: *const c.nd_ipc_message_t = @ptrCast(@alignCast(msg_raw.?));
            state.done = true;
            state.resp = msg.*;
        }
    }.onResolve;
    var state = struct { done: bool, resp: c.nd_ipc_message_t }{ .done = false, .resp = undefined };
    if (sys.intentSendWithRequestId(&g_ipc_loop, destination, g_gfx_endpoint, request_id, msg_type, arg0, arg1, arg2, arg3, cb_store, @ptrCast(&state)) != 0) {
        return -1;
    }
    var empty_polls: u32 = 0;
    var total_polls: u32 = 0;
    const poll_limit = if (max_empty_polls == 0) 1 else max_empty_polls;
    const wait_limit = if (poll_limit > GFX_CALL_MAX_EMPTY_WAITS) GFX_CALL_MAX_EMPTY_WAITS else poll_limit;
    // total_limit caps the loop even when continuous non-empty events (e.g. mouse
    // moves) keep preventing empty_polls from incrementing — without this, the
    // loop would spin forever as long as mouse input floods the queue.
    const total_limit: u32 = poll_limit * 64 + 256;
    while (!state.done) {
        const handled = sys.eventLoopPoll(&g_ipc_loop, 8);
        if (handled < 0) {
            sys.intentCancel(&g_ipc_loop, request_id);
            return -1;
        }
        total_polls +%= 1;
        if (handled == 0) {
            if (empty_polls >= wait_limit) {
                sys.intentCancel(&g_ipc_loop, request_id);
                return -1;
            }
            empty_polls +%= 1;
            // Block on the reply endpoint instead of yield-spinning: the CPU
            // reaches idle/hlt until the reply (or another message) arrives,
            // then the poll above dispatches it.
            _ = api().ipc_wait.?(ctxId(), g_gfx_endpoint, GFX_CALL_WAIT_MS);
        }
        if (total_polls >= total_limit) {
            if (GFX_TRACE) {
                logMsg("[gfx-t] ipc_call_budgeted: total limit hit\n");
            }
            sys.intentCancel(&g_ipc_loop, request_id);
            return -1;
        }
    }
    out.* = state.resp;
    return 0;
}

fn font_ipc_call_budgeted(destination: u32, request_id: u32, msg_type: u32, arg0: u32, arg1: u32, arg2: u32, arg3: u32, out: *c.nd_ipc_message_t, max_empty_polls: u32) i32 {
    return ipc_call_budgeted(destination, request_id, msg_type, arg0, arg1, arg2, arg3, out, max_empty_polls);
}

fn clamp_runtime_state_to_framebuffer() void {
    if (!g_fb_info_valid) return;
    const fb_w: i32 = @intCast(g_fb_info.framebuffer_width);
    const fb_h: i32 = @intCast(g_fb_info.framebuffer_height);
    const hi_x = if (fb_w > 0) fb_w - 1 else 0;
    const hi_y = if (fb_h > 0) fb_h - 1 else 0;
    g_pointer_x = clamp(g_pointer_x, 0, hi_x);
    g_pointer_y = clamp(g_pointer_y, 0, hi_y);

    // Fullscreen and maximized windows follow the new geometry; the rest are
    // kept inside it.
    var i: usize = 0;
    while (i < g_windows.len) : (i += 1) {
        if (!g_windows[i].in_use) continue;
        fit_window(i);
    }
}

fn refresh_framebuffer_mapping() i32 {
    var info: c.nd_framebuffer_info_t = undefined;
    if (api().framebuffer_info.?(&info) != 0 or
        info.framebuffer_width == 0 or
        info.framebuffer_height == 0 or
        info.framebuffer_stride == 0)
    {
        return c.WASMOS_ERR_GFX_IO;
    }
    const fb_size_u64: u64 = @as(u64, info.framebuffer_stride) * @as(u64, info.framebuffer_height) * 4;
    if (fb_size_u64 == 0 or fb_size_u64 > 0xFFFF_FFFF) {
        return c.WASMOS_ERR_GFX_IO;
    }
    if (g_fb_pixels != null) {
        _ = api().xfer_buffer_release.?(g_fb_buffer_id);
        g_fb_pixels = null;
        g_fb_buffer_id = 0;
    }
    // The framebuffer is an owned xfer_buffer of kind=framebuffer (backed by the
    // hardware framebuffer); acquire + map it, never borrowed. The buffer_id is
    // retained so a later mode change can release + re-acquire.
    const fb_ptr = api().xfer_buffer_acquire.?(c.ND_BUFFER_KIND_FRAMEBUFFER, @intCast(fb_size_u64), &g_fb_buffer_id);
    if (fb_ptr == null) {
        return c.WASMOS_ERR_GFX_IO;
    }
    g_fb_info = info;
    g_fb_info_valid = true;
    g_fb_pixels = @ptrCast(@alignCast(fb_ptr.?));
    clamp_runtime_state_to_framebuffer();
    return c.WASMOS_ERR_NONE;
}

fn ensure_backbuffer_capacity(required_bytes: u32) i32 {
    if (required_bytes == 0) return c.WASMOS_ERR_GFX_IO;
    if (g_backbuffer_pixels != null and g_backbuffer_capacity_bytes >= required_bytes) return c.WASMOS_ERR_NONE;

    // Release any previous backbuffer first (xfer_buffer_release destroys +
    // unmaps), so a resize reclaims the old one instead of leaking it.
    if (g_backbuffer_buffer_id != 0) {
        _ = api().xfer_buffer_release.?(g_backbuffer_buffer_id);
        g_backbuffer_buffer_id = 0;
        g_backbuffer_pixels = null;
        g_backbuffer_capacity_bytes = 0;
    }

    // The backbuffer is a private owned xfer buffer (kind=transfer): composited
    // into, then blitted to the framebuffer, never shared. Unlike a lent surface it draws
    // from the general physical pool rather than the constrained sub-64 MiB WARP
    // overlay zone.
    var buffer_id: u32 = 0;
    const raw = api().xfer_buffer_acquire.?(c.ND_BUFFER_KIND_XFER, required_bytes, &buffer_id);
    if (raw == null or buffer_id == 0) {
        logMsg("[gfx] backbuffer acquire failed\n");
        return c.WASMOS_ERR_GFX_IO;
    }
    g_backbuffer_buffer_id = buffer_id;
    g_backbuffer_pixels = @ptrCast(@alignCast(raw.?));
    g_backbuffer_capacity_bytes = required_bytes;
    return c.WASMOS_ERR_NONE;
}

/// Ask the vt to show slot 0.  The first client to do so becomes slot 0's
/// key/visibility sink (vt_types.h, "The tty slot model").
fn try_switch_to_gfx_tty() void {
    if (g_vt_endpoint == IPC_ENDPOINT_NONE) return;
    send_oneway(g_vt_endpoint, c.VT_IPC_SWITCH_TTY, 0);
}

fn active_window_count() usize {
    var count: usize = 0;
    var i: usize = 0;
    while (i < g_windows.len) : (i += 1) {
        if (g_windows[i].in_use) count += 1;
    }
    return count;
}

fn active_presented_window_count() usize {
    var count: usize = 0;
    var i: usize = 0;
    while (i < g_windows.len) : (i += 1) {
        if (g_windows[i].in_use and g_windows[i].current_buffer_id != 0) count += 1;
    }
    return count;
}

// Ownership is per owning-process, not per-endpoint: a client may drive its
// window from any endpoint its process owns (e.g. a separate reply endpoint for
// synchronous requests, while events are pushed to the window's owner endpoint).
// Same endpoint is the fast path; otherwise compare owning contexts.
fn same_owner(owner_endpoint: u32, source_endpoint: u32) bool {
    if (owner_endpoint == source_endpoint) return true;
    if (owner_endpoint == IPC_ENDPOINT_NONE or source_endpoint == IPC_ENDPOINT_NONE) return false;
    var oc: u32 = 0;
    var sc: u32 = 0;
    if (api().ipc_endpoint_owner.?(owner_endpoint, &oc) != 0) return false;
    if (api().ipc_endpoint_owner.?(source_endpoint, &sc) != 0) return false;
    return oc != 0 and oc == sc;
}

// Tell every endpoint with events queued that has not been told yet
// (GFX_IPC_EVENTS_PENDING, docs/architecture/20-graphics-framebuffer-and-
// compositor.md "Event Delivery"). It fetches them with GFX_IPC_FETCH_EVENTS.
// A notification a full mailbox refuses is sent on a later pass, and one told
// GFX_EVENTS_RENOTIFY_TICKS ago that has not fetched its queue empty is told
// again: a notification or fetch the client lost delays its events by that
// much rather than ending them. The compositor never waits on a client.
fn notify_pending_events() void {
    const now: u32 = if (api().sched_ticks) |sched_ticks| sched_ticks() else 0;
    g_events.notifyPending({}, now, GFX_EVENTS_RENOTIFY_TICKS, send_events_pending);
}

fn send_events_pending(_: void, endpoint: u32) bool {
    var m: c.nd_ipc_message_t = undefined;
    m.type = c.GFX_IPC_EVENTS_PENDING;
    m.source = g_gfx_endpoint;
    m.destination = endpoint;
    m.request_id = 0;
    m.arg0 = 0;
    m.arg1 = 0;
    m.arg2 = 0;
    m.arg3 = 0;
    return api().ipc_send.?(ctxId(), endpoint, &m) == 0;
}

// GFX_IPC_FETCH_EVENTS: arg0=buffer_id arg1=byte offset arg2=byte size, a
// buffer the CALLER's process owns and lent this service with WRITE. Writes
// the caller's queued events there, oldest first, as gfx_event_record_t
// (event_queue.Event), and replies arg1=records written arg2=records still
// queued.
fn handle_fetch_events(msg: *const c.nd_ipc_message_t) void {
    const buffer_id: u32 = @bitCast(msg.arg0);
    const offset: u32 = @bitCast(msg.arg1);
    const size: u32 = @bitCast(msg.arg2);
    const lent_borrow = api().xfer_buffer_lent_borrow orelse {
        reply_with_status(msg, c.WASMOS_ERR_GFX_UNSUPPORTED, 0, 0, 0);
        return;
    };
    // Only a buffer the caller's own process lent: a buffer id another client
    // lent this service must not receive the caller's events.
    const borrow = lent_borrow(buffer_id, msg.source, c.ND_BUFFER_BORROW_WRITE);
    if (borrow <= 0) {
        reply_with_status(msg, c.WASMOS_ERR_GFX_PERMISSION, 0, 0, 0);
        return;
    }
    const borrow_id: u32 = @intCast(borrow);
    const ptr_raw = api().xfer_buffer_map_borrowed.?(c.ND_BUFFER_KIND_XFER, buffer_id, borrow_id) orelse {
        reply_with_status(msg, c.WASMOS_ERR_GFX_IO, 0, 0, 0);
        return;
    };
    // This service's borrowed mappings are capped (ND_BORROW_PER_OWNER_MAX),
    // so this must not leak on any path.
    defer _ = api().xfer_buffer_unmap_borrowed.?(borrow_id);
    // Never past what the client lent, whatever it claims.
    const lent: usize = api().xfer_buffer_borrowed_size.?(borrow_id);
    const room: usize = if (offset >= lent) 0 else @min(@as(usize, size), lent - offset);
    const fit = room / @sizeOf(event_queue.Event);
    if (fit == 0) {
        reply_with_status(msg, c.WASMOS_ERR_GFX_INVALID, 0, 0, 0);
        return;
    }
    var records: [GFX_EVENTS_PER_CLIENT]event_queue.Event = undefined;
    const fetched = g_events.fetch(msg.source, records[0..@min(fit, records.len)]);
    const dst: [*]u8 = @ptrCast(ptr_raw);
    const bytes = std.mem.sliceAsBytes(records[0..fetched.written]);
    @memcpy(dst[offset .. offset + bytes.len], bytes);
    reply_with_status(msg, c.WASMOS_ERR_NONE, @intCast(fetched.written), @intCast(fetched.remaining), 0);
}

fn event_push(endpoint: u32, event_type: u32, arg1: u32, arg2: u32, window_id: u32) void {
    event_post(endpoint, .{
        .window_id = window_id,
        .event_type = event_type,
        .arg1 = arg1,
        .arg2 = arg2,
    });
}

fn event_post(endpoint: u32, ev: event_queue.Event) void {
    // Only the latest pointer position matters: motion for the window the
    // newest queued motion is for, with the same buttons held, replaces it.
    if (ev.event_type == c.GFX_EVENT_POINTER) {
        _ = g_events.post(endpoint, ev, event_queue.sameMotion(c.GFX_EVENT_POINTER));
    } else {
        _ = g_events.post(endpoint, ev, event_queue.never);
    }
}

const WindowRef = struct { endpoint: u32, window_id: u32 };

fn event_drop_resize_for_window(endpoint: u32, window_id: u32) void {
    g_events.dropIf(WindowRef{ .endpoint = endpoint, .window_id = window_id }, struct {
        fn f(w: WindowRef, ep: u32, ev: event_queue.Event) bool {
            return ep == w.endpoint and ev.event_type == c.GFX_EVENT_RESIZE and ev.arg1 == w.window_id;
        }
    }.f);
}

/// Drop every queued event for window `window_id` of `endpoint`, leaving the
/// endpoint's other windows' events in place.
fn event_drop_for_window(endpoint: u32, window_id: u32) void {
    g_events.dropIf(WindowRef{ .endpoint = endpoint, .window_id = window_id }, struct {
        fn f(w: WindowRef, ep: u32, ev: event_queue.Event) bool {
            return ep == w.endpoint and ev.window_id == w.window_id;
        }
    }.f);
}

fn focus_window(parent_or_window_idx: usize) void {
    // The modal window takes the focus itself: a transient window of its is
    // neither painted nor hit while it is up.
    if (g_modal_window_id != 0 and g_windows[parent_or_window_idx].window_id == g_modal_window_id) {
        focus_window_exact(parent_or_window_idx);
        return;
    }
    const window_idx = visible_child_of(parent_or_window_idx) orelse parent_or_window_idx;
    const win = g_windows[window_idx];
    if (!win.in_use) return;
    // A system-modal window keeps the focus until it goes.
    if (g_modal_window_id != 0 and win.window_id != g_modal_window_id) return;
    focus_window_exact(window_idx);
}

/// Give window `window_idx` itself the focus, not a transient window of its.
fn focus_window_exact(window_idx: usize) void {
    const win = g_windows[window_idx];
    if (!win.in_use) return;
    if (g_focused_window_id == win.window_id) return;

    if (g_focused_window_id != 0) {
        if (window_find_by_id(g_focused_window_id)) |old_idx| {
            const old = g_windows[old_idx];
            event_push(old.owner_endpoint, c.GFX_EVENT_FOCUS_LOST, old.window_id, 0, old.window_id);
        }
    }

    g_focused_window_id = win.window_id;
    event_push(win.owner_endpoint, c.GFX_EVENT_FOCUS_GAINED, win.window_id, 0, win.window_id);
}

fn blur_focused_window() bool {
    if (g_focused_window_id == 0) return false;
    if (window_find_by_id(g_focused_window_id)) |focused_idx| {
        const focused = g_windows[focused_idx];
        event_push(focused.owner_endpoint, c.GFX_EVENT_FOCUS_LOST, focused.window_id, 0, focused.window_id);
    }
    g_focused_window_id = 0;
    return true;
}

fn window_topmost_at(x: i32, y: i32) ?usize {
    // Under a system-modal window nothing else is there to hit.
    if (g_modal_window_id != 0) {
        const m = window_find_by_id(g_modal_window_id) orelse return null;
        const mw = g_windows[m];
        if (x < mw.x or y < mw.y or x >= mw.x + window_outer_width(mw) or y >= mw.y + window_outer_height(mw)) return null;
        return m;
    }
    var best: ?usize = null;
    var i: usize = 0;
    while (i < g_windows.len) : (i += 1) {
        const win = g_windows[i];
        if (!window_shown(win)) continue;
        const wx2 = win.x + window_outer_width(win);
        const wy2 = win.y + window_outer_height(win);
        if (x < win.x or y < win.y or x >= wx2 or y >= wy2) continue;
        if (best == null or stacks_above(win, g_windows[best.?])) {
            best = i;
        }
    }
    return best;
}

/// Whether `a` is drawn over `b`: the higher z, and between windows of one
/// z -- the windows of a layer (TOPMOST, BOTTOM) share theirs -- the newer
/// window id. Painting and hit-testing both order by it.
fn stacks_above(a: window_slot_t, b: window_slot_t) bool {
    if (a.z != b.z) return a.z > b.z;
    return a.window_id > b.window_id;
}

/// Give a window the next z above every other. A window of a layer (TOPMOST,
/// BOTTOM) keeps its layer's z.
fn raise_one(window_idx: usize) void {
    if (window_is_topmost(g_windows[window_idx]) or window_is_bottom(g_windows[window_idx])) return;
    g_next_z +%= 1;
    if (g_next_z == 0) g_next_z = 1;
    g_windows[window_idx].z = g_next_z;
}

/// Raise a window, then the windows transient for it, which stay above it.
fn raise_window(window_idx: usize) void {
    raise_one(window_idx);
    const id = g_windows[window_idx].window_id;
    var i: usize = 0;
    while (i < g_windows.len) : (i += 1) {
        if (i == window_idx or !g_windows[i].in_use) continue;
        if (g_windows[i].parent_window_id == id and !window_is_topmost(g_windows[i])) raise_one(i);
    }
}

/// A focused window that hides or goes: a transient one gives the focus back
/// to its parent, if that is still there and visible; any other loses it.
fn focus_parent_or_blur(window_idx: usize) void {
    const parent_id = g_windows[window_idx].parent_window_id;
    if (parent_id != 0) {
        if (window_find_by_id(parent_id)) |p| {
            if (window_shown(g_windows[p])) {
                // The child no longer counts: it is hiding or going.
                g_windows[window_idx].parent_window_id = 0;
                focus_window(p);
                g_windows[window_idx].parent_window_id = parent_id;
                return;
            }
        }
    }
    _ = blur_focused_window();
}

/// A visible window transient for `window_idx`, which takes the focus the
/// parent would take.
fn visible_child_of(window_idx: usize) ?usize {
    const id = g_windows[window_idx].window_id;
    var i: usize = 0;
    while (i < g_windows.len) : (i += 1) {
        if (i == window_idx or !g_windows[i].in_use) continue;
        if (g_windows[i].parent_window_id == id and window_shown(g_windows[i])) return i;
    }
    return null;
}

fn pack_s16_pair(dx: i32, dy: i32) u32 {
    const dx16: u16 = @bitCast(@as(i16, @truncate(dx)));
    const dy16: u16 = @bitCast(@as(i16, @truncate(dy)));
    return @as(u32, dx16) | (@as(u32, dy16) << 16);
}

fn pack_u16_pair(a: u32, b: u32) u32 {
    const a16: u16 = @intCast(a & 0xFFFF);
    const b16: u16 = @intCast(b & 0xFFFF);
    return @as(u32, a16) | (@as(u32, b16) << 16);
}

fn pack_pointer_event(x: u32, y: u32, buttons: u32) u32 {
    return (x & 0xFFF) | ((y & 0xFFF) << 12) | ((buttons & 0xFF) << 24);
}

/// gfx_wheel_event_pack: x in bits 0..11, y in 12..23, the signed notch count
/// in 24..31.
fn pack_wheel_event(x: u32, y: u32, notches: i8) u32 {
    return (x & 0xFFF) | ((y & 0xFFF) << 12) | (@as(u32, @as(u8, @bitCast(notches))) << 24);
}

fn pack_pointer_gesture(x: u32, y: u32, button: u32, gesture: u32) u32 {
    return (x & 0xFFF) | ((y & 0xFFF) << 12) | ((button & 0xF) << 24) | ((gesture & 0xF) << 28);
}

fn intAbs(v: i32) i32 {
    return if (v < 0) -v else v;
}

fn pointer_button_state_for(button_id: u32) ?*pointer_button_state_t {
    return switch (button_id) {
        c.GFX_POINTER_BUTTON_LEFT => &g_pointer_left_state,
        c.GFX_POINTER_BUTTON_RIGHT => &g_pointer_right_state,
        else => null,
    };
}

fn pointer_button_mask(button_id: u32) u32 {
    return switch (button_id) {
        c.GFX_POINTER_BUTTON_LEFT => 0x1,
        c.GFX_POINTER_BUTTON_RIGHT => 0x2,
        c.GFX_POINTER_BUTTON_MIDDLE => 0x4,
        else => 0,
    };
}

fn pointer_content_target_idx_at(x: i32, y: i32) ?usize {
    if (window_topmost_at(x, y)) |idx| {
        const win = g_windows[idx];
        const cr = window_content_rect(win);
        if (cr.w > 0 and cr.h > 0 and point_in_rect(x, y, cr)) {
            return idx;
        }
    }
    return null;
}

fn pointer_local_coords_for_window(win: window_slot_t, screen_x: i32, screen_y: i32) ?struct { x: i32, y: i32 } {
    const cr = window_content_rect(win);
    if (cr.w <= 0 or cr.h <= 0) return null;
    return .{
        .x = clamp(screen_x - cr.x, 0, cr.w - 1),
        .y = clamp(screen_y - cr.y, 0, cr.h - 1),
    };
}

fn emit_pointer_gesture_for_window(win: window_slot_t, screen_x: i32, screen_y: i32, button_id: u32, gesture: u32) void {
    const rel = pointer_local_coords_for_window(win, screen_x, screen_y) orelse return;
    event_push(win.owner_endpoint, c.GFX_EVENT_POINTER_GESTURE, win.window_id, pack_pointer_gesture(@intCast(rel.x), @intCast(rel.y), button_id, gesture), win.window_id);
}

fn clamp(v: i32, lo: i32, hi: i32) i32 {
    if (v < lo) return lo;
    if (v > hi) return hi;
    return v;
}

fn window_is_topmost(win: window_slot_t) bool {
    return (win.flags & GFX_WINDOW_FLAG_TOPMOST) != 0;
}

fn window_is_bottom(win: window_slot_t) bool {
    return (win.flags & GFX_WINDOW_FLAG_BOTTOM) != 0;
}

/// A fullscreen window has no chrome whatever its NO_CHROME bit says.
fn window_has_no_chrome(win: window_slot_t) bool {
    return (win.flags & (GFX_WINDOW_FLAG_NO_CHROME | GFX_WINDOW_FLAGS_FULLSCREEN)) != 0;
}

fn window_is_fullscreen(win: window_slot_t) bool {
    return (win.flags & GFX_WINDOW_FLAGS_FULLSCREEN) != 0;
}

/// The fullscreen window whose space is at position `pos`, if it is one.
fn space_fullscreen_window(pos: u32) ?usize {
    var i: usize = 0;
    while (i < g_windows.len) : (i += 1) {
        if (g_windows[i].in_use and window_is_fullscreen(g_windows[i]) and g_windows[i].space == pos) return i;
    }
    return null;
}

/// spaces.nearestPlain's view of the window table.
const SpaceKinds = struct {
    pub fn isFullscreen(_: SpaceKinds, pos: u32) bool {
        return space_fullscreen_window(pos) != null;
    }
};

/// Whether the active space is a fullscreen space without the bar, which
/// shows its window alone: the ALL_SPACES windows are not on it.
fn active_space_hides_all_spaces() bool {
    const idx = space_fullscreen_window(g_active_space) orelse return false;
    return (g_windows[idx].flags & GFX_WINDOW_FLAG_FULLSCREEN) != 0;
}

/// Whether a window belongs to what the active space shows: its own windows,
/// the ALL_SPACES windows (unless the active space is a fullscreen one without
/// the bar) and a system-modal window, which is in charge of every space.
fn window_on_active_space(win: window_slot_t) bool {
    if ((win.flags & GFX_WINDOW_FLAG_SYSTEM_MODAL) != 0) return true;
    if ((win.flags & GFX_WINDOW_FLAG_ALL_SPACES) != 0) return !active_space_hides_all_spaces();
    return win.space == g_active_space;
}

/// Whether a window is on screen: in use, not INVISIBLE, and on the active
/// space. Painting, hit-testing and focus hand-offs consider only these.
fn window_shown(win: window_slot_t) bool {
    return win.in_use and !window_is_invisible(win) and window_on_active_space(win);
}

fn window_is_invisible(win: window_slot_t) bool {
    return (win.flags & GFX_WINDOW_FLAG_INVISIBLE) != 0;
}

fn window_uses_zero_passthrough(win: window_slot_t) bool {
    return (win.flags & GFX_WINDOW_FLAG_PASSTHROUGH_ZERO) != 0;
}

fn window_does_not_activate(win: window_slot_t) bool {
    return (win.flags & GFX_WINDOW_FLAG_NO_ACTIVATE) != 0;
}

fn window_has_no_content(win: window_slot_t) bool {
    return (win.flags & GFX_WINDOW_FLAG_NO_CONTENT) != 0;
}

fn window_outer_width_for(content_width: u32, no_chrome: bool) i32 {
    const width: i32 = @intCast(content_width);
    return if (no_chrome) width else width + (CHROME_BORDER * 2);
}

fn window_outer_height_for(content_height: u32, no_chrome: bool) i32 {
    const height: i32 = @intCast(content_height);
    return if (no_chrome) height else height + CHROME_TITLE_H + CHROME_BORDER;
}

fn window_outer_width(win: window_slot_t) i32 {
    return window_outer_width_for(win.width, window_has_no_chrome(win));
}

fn window_outer_height(win: window_slot_t) i32 {
    return window_outer_height_for(win.height, window_has_no_chrome(win));
}

fn content_width_for_outer_limit(outer_width: i32, no_chrome: bool) i32 {
    const content_width = if (no_chrome) outer_width else outer_width - (CHROME_BORDER * 2);
    return if (content_width > 0) content_width else 1;
}

fn content_height_for_outer_limit(outer_height: i32, no_chrome: bool) i32 {
    const content_height = if (no_chrome) outer_height else outer_height - CHROME_TITLE_H - CHROME_BORDER;
    return if (content_height > 0) content_height else 1;
}

fn clamp_window_to_framebuffer(window_idx: usize) void {
    if (!g_fb_info_valid) return;
    const fb_w: i32 = @intCast(g_fb_info.framebuffer_width);
    const fb_h: i32 = @intCast(g_fb_info.framebuffer_height);
    const no_chrome = window_has_no_chrome(g_windows[window_idx]);
    const max_w = content_width_for_outer_limit(if (fb_w > 1) fb_w else 1, no_chrome);
    const max_h = content_height_for_outer_limit(if (fb_h > 1) fb_h else 1, no_chrome);
    const cur_w: i32 = @intCast(g_windows[window_idx].width);
    const cur_h: i32 = @intCast(g_windows[window_idx].height);
    g_windows[window_idx].width = @intCast(clamp(cur_w, @intCast(GFX_WINDOW_MIN_DIM), max_w));
    g_windows[window_idx].height = @intCast(clamp(cur_h, @intCast(GFX_WINDOW_MIN_DIM), max_h));
    const outer_w = window_outer_width(g_windows[window_idx]);
    const outer_h = window_outer_height(g_windows[window_idx]);
    const pos_hi_x = if (fb_w > outer_w) fb_w - outer_w else 0;
    const pos_hi_y = if (fb_h > outer_h) fb_h - outer_h else 0;
    g_windows[window_idx].x = clamp(g_windows[window_idx].x, 0, pos_hi_x);
    g_windows[window_idx].y = clamp(g_windows[window_idx].y, 0, pos_hi_y);
}

fn rect_union(a: c.gfx_rect_t, b: c.gfx_rect_t) c.gfx_rect_t {
    const x0 = if (a.x < b.x) a.x else b.x;
    const y0 = if (a.y < b.y) a.y else b.y;
    const a_x1 = a.x + a.w;
    const a_y1 = a.y + a.h;
    const b_x1 = b.x + b.w;
    const b_y1 = b.y + b.h;
    const x1 = if (a_x1 > b_x1) a_x1 else b_x1;
    const y1 = if (a_y1 > b_y1) a_y1 else b_y1;
    return .{ .x = x0, .y = y0, .w = x1 - x0, .h = y1 - y0 };
}

fn request_repaint_rect(r: c.gfx_rect_t) void {
    if (r.w <= 0 or r.h <= 0) return;
    if (g_dirty_full) return;
    if (!g_dirty_pending) {
        g_dirty_rect = r;
        g_dirty_pending = true;
        return;
    }
    g_dirty_rect = rect_union(g_dirty_rect, r);
}

fn request_repaint_full() void {
    g_dirty_pending = true;
    g_dirty_full = true;
}

fn flush_repaint_if_pending() void {
    if (!g_dirty_pending) return;
    if (GFX_TRACE) {
        if (g_dirty_full) {
            logMsg("[gfx-t] repaint full\n");
        } else {
            logMsg("[gfx-t] repaint rect\n");
        }
    }
    // Taken and cleared before composing: composing can dispatch other
    // messages (the title font calls wait in a nested poll), and a repaint one
    // of them asks for must survive to the next flush.
    const full = g_dirty_full;
    const rect = g_dirty_rect;
    g_dirty_pending = false;
    g_dirty_full = false;
    g_dirty_rect = .{ .x = 0, .y = 0, .w = 0, .h = 0 };
    if (full) {
        _ = compose_full();
    } else {
        _ = compose_region(rect);
    }
}

fn pointer_update_position(dx: i32, dy: i32) void {
    if (!g_fb_info_valid) return;
    const max_x: i32 = @intCast(g_fb_info.framebuffer_width);
    const max_y: i32 = @intCast(g_fb_info.framebuffer_height);
    const hi_x = if (max_x > 0) max_x - 1 else 0;
    const hi_y = if (max_y > 0) max_y - 1 else 0;
    g_pointer_x = clamp(g_pointer_x + dx, 0, hi_x);
    g_pointer_y = clamp(g_pointer_y + dy, 0, hi_y);
}

fn handle_mouse_resize(dx: i32, dy: i32, left_down_now: bool) void {
    if (!left_down_now or g_resize_window_id == 0 or (dx == 0 and dy == 0)) return;
    if (window_find_by_id(g_resize_window_id)) |resize_idx| {
        const old_wr = rect_from_window(g_windows[resize_idx]);
        var new_w: i32 = @as(i32, @intCast(g_windows[resize_idx].width)) + dx;
        var new_h: i32 = @as(i32, @intCast(g_windows[resize_idx].height)) + dy;
        const min_w: i32 = @intCast(GFX_WINDOW_MIN_DIM);
        const min_h: i32 = @intCast(GFX_WINDOW_MIN_DIM);
        var max_w: i32 = @intCast(GFX_WINDOW_MAX_DIM);
        var max_h: i32 = @intCast(GFX_WINDOW_MAX_DIM);
        if (g_fb_info_valid) {
            const fb_w: i32 = @intCast(g_fb_info.framebuffer_width);
            const fb_h: i32 = @intCast(g_fb_info.framebuffer_height);
            const bound_w = fb_w - g_windows[resize_idx].x;
            const bound_h = fb_h - g_windows[resize_idx].y;
            if (bound_w < max_w) max_w = bound_w;
            if (bound_h < max_h) max_h = bound_h;
            max_w = content_width_for_outer_limit(max_w, window_has_no_chrome(g_windows[resize_idx]));
            max_h = content_height_for_outer_limit(max_h, window_has_no_chrome(g_windows[resize_idx]));
        }
        if (max_w < min_w) max_w = min_w;
        if (max_h < min_h) max_h = min_h;
        new_w = clamp(new_w, min_w, max_w);
        new_h = clamp(new_h, min_h, max_h);
        const old_w = g_windows[resize_idx].width;
        const old_h = g_windows[resize_idx].height;
        g_windows[resize_idx].width = @intCast(new_w);
        g_windows[resize_idx].height = @intCast(new_h);
        const new_wr = rect_from_window(g_windows[resize_idx]);
        request_repaint_rect(old_wr);
        request_repaint_rect(new_wr);
        if (g_windows[resize_idx].width != old_w or g_windows[resize_idx].height != old_h) {
            g_windows[resize_idx].is_maximized = false;
            const win = g_windows[resize_idx];
            event_push(win.owner_endpoint, c.GFX_EVENT_RESIZE, win.window_id, pack_u16_pair(win.width, win.height), win.window_id);
        }
    } else {
        g_resize_window_id = 0;
    }
}

fn handle_mouse_drag(dx: i32, dy: i32, left_down_now: bool) void {
    if (!left_down_now or g_drag_window_id == 0 or (dx == 0 and dy == 0)) return;
    if (window_find_by_id(g_drag_window_id)) |drag_idx| {
        const old_wr = rect_from_window(g_windows[drag_idx]);
        if (g_fb_info_valid) {
            const max_x: i32 = @intCast(g_fb_info.framebuffer_width);
            const max_y: i32 = @intCast(g_fb_info.framebuffer_height);
            const ww = window_outer_width(g_windows[drag_idx]);
            const wh = window_outer_height(g_windows[drag_idx]);
            const hi_x = if (max_x > ww) max_x - ww else 0;
            const hi_y = if (max_y > wh) max_y - wh else 0;
            g_windows[drag_idx].x = clamp(g_windows[drag_idx].x + dx, 0, hi_x);
            g_windows[drag_idx].y = clamp(g_windows[drag_idx].y + dy, 0, hi_y);
        } else {
            g_windows[drag_idx].x += dx;
            g_windows[drag_idx].y += dy;
        }
        const new_wr = rect_from_window(g_windows[drag_idx]);
        request_repaint_rect(old_wr);
        request_repaint_rect(new_wr);
    } else {
        g_drag_window_id = 0;
    }
}

fn handle_mouse_press_transition(left_down_now: bool, left_down_prev: bool) void {
    if (!left_down_now or left_down_prev) return;
    if (window_topmost_at(g_pointer_x, g_pointer_y)) |idx| {
        if (!window_is_topmost(g_windows[idx])) {
            raise_window(idx);
        }
        if (!window_does_not_activate(g_windows[idx])) {
            focus_window(idx);
        }
        if (window_has_no_chrome(g_windows[idx])) {
            g_drag_window_id = 0;
            g_resize_window_id = 0;
        } else {
            const hit_close = point_in_rect(g_pointer_x, g_pointer_y, window_close_hit_rect(g_windows[idx]));
            const hit_max = point_in_rect(g_pointer_x, g_pointer_y, window_max_hit_rect(g_windows[idx]));
            const hit_resize = point_in_rect(g_pointer_x, g_pointer_y, window_resize_rect(g_windows[idx]));
            const hit_title = point_in_rect(g_pointer_x, g_pointer_y, window_title_rect(g_windows[idx]));
            g_chrome_press = hit_close or hit_max or hit_resize or hit_title;
            if (hit_close) {
                const win = g_windows[idx];
                g_drag_window_id = 0;
                g_resize_window_id = 0;
                event_drop_for_window(win.owner_endpoint, win.window_id);
                event_push(win.owner_endpoint, c.GFX_EVENT_CLOSE_REQUEST, win.window_id, 0, win.window_id);
            } else if (hit_max) {
                g_drag_window_id = 0;
                g_resize_window_id = 0;
                _ = try_toggle_maximize(idx);
            } else if (hit_resize) {
                g_resize_window_id = g_windows[idx].window_id;
                g_drag_window_id = 0;
            } else if (hit_title) {
                g_drag_window_id = g_windows[idx].window_id;
                g_resize_window_id = 0;
            }
        }
        request_repaint_full();
    } else {
        // A press outside a system-modal window changes nothing: the modal
        // window keeps the focus.
        if (g_modal_window_id == 0 and blur_focused_window()) {
            request_repaint_full();
        }
        g_drag_window_id = 0;
        g_resize_window_id = 0;
    }
}

fn maybe_emit_pointer_event(dx: i32, dy: i32, buttons: u32, prev_buttons: u32) void {
    var target_idx_opt: ?usize = null;
    if (window_topmost_at(g_pointer_x, g_pointer_y)) |idx| {
        const win = g_windows[idx];
        const cr = window_content_rect(win);
        if (cr.w > 0 and cr.h > 0 and point_in_rect(g_pointer_x, g_pointer_y, cr)) {
            target_idx_opt = idx;
        }
    }

    if (target_idx_opt == null) {
        // Outside content: only deliver button-up transitions so the app can
        // reset pressed state; suppress pure movement and button-down events.
        const any_button_released = (prev_buttons & ~buttons) != 0;
        if (!any_button_released) return;
        if (g_focused_window_id != 0) {
            target_idx_opt = window_find_by_id(g_focused_window_id);
        }
    }

    if (target_idx_opt) |target_idx| {
        const target = g_windows[target_idx];
        const cr = window_content_rect(target);
        if (cr.w <= 0 or cr.h <= 0) return;
        if (dx == 0 and dy == 0 and buttons == prev_buttons) return;
        const rel_x = clamp(g_pointer_x - cr.x, 0, cr.w - 1);
        const rel_y = clamp(g_pointer_y - cr.y, 0, cr.h - 1);
        if (GFX_TRACE and (buttons & 0x1) != 0 and (prev_buttons & 0x1) == 0) {
            logMsg("[dbg-gfx] pointer btn-push queued\n");
        }
        event_push(target.owner_endpoint, c.GFX_EVENT_POINTER, target.window_id, pack_pointer_event(@intCast(rel_x), @intCast(rel_y), buttons), target.window_id);
    }
}

fn maybe_emit_click_gesture(win: window_slot_t, screen_x: i32, screen_y: i32, now_tick: u32) void {
    emit_pointer_gesture_for_window(win, screen_x, screen_y, c.GFX_POINTER_BUTTON_LEFT, c.GFX_POINTER_GESTURE_CLICK);
    if (g_last_left_click.valid and
        g_last_left_click.window_id == win.window_id and
        (now_tick - g_last_left_click.tick) <= POINTER_GESTURE_DOUBLE_TICKS and
        intAbs(screen_x - g_last_left_click.x) <= POINTER_GESTURE_SLOP and
        intAbs(screen_y - g_last_left_click.y) <= POINTER_GESTURE_SLOP)
    {
        emit_pointer_gesture_for_window(win, screen_x, screen_y, c.GFX_POINTER_BUTTON_LEFT, c.GFX_POINTER_GESTURE_DOUBLE_CLICK);
        g_last_left_click.valid = false;
        return;
    }
    g_last_left_click = .{
        .valid = true,
        .window_id = win.window_id,
        .x = screen_x,
        .y = screen_y,
        .tick = now_tick,
    };
}

fn handle_pointer_button_down(button_id: u32, now_tick: u32) void {
    const state = pointer_button_state_for(button_id) orelse return;
    state.* = .{};
    const target_idx = pointer_content_target_idx_at(g_pointer_x, g_pointer_y) orelse return;
    const win = g_windows[target_idx];
    state.* = .{
        .active = true,
        .dragging = false,
        .window_id = win.window_id,
        .down_x = g_pointer_x,
        .down_y = g_pointer_y,
        .last_x = g_pointer_x,
        .last_y = g_pointer_y,
        .down_tick = now_tick,
    };
    emit_pointer_gesture_for_window(win, g_pointer_x, g_pointer_y, button_id, c.GFX_POINTER_GESTURE_DOWN);
}

fn handle_pointer_button_up(button_id: u32, now_tick: u32) void {
    const state = pointer_button_state_for(button_id) orelse return;
    if (!state.active) return;
    const win_idx = window_find_by_id(state.window_id);
    if (win_idx) |idx| {
        const win = g_windows[idx];
        if (state.dragging) {
            emit_pointer_gesture_for_window(win, g_pointer_x, g_pointer_y, button_id, c.GFX_POINTER_GESTURE_DRAG_END);
        }
        emit_pointer_gesture_for_window(win, g_pointer_x, g_pointer_y, button_id, c.GFX_POINTER_GESTURE_UP);

        const release_target = pointer_content_target_idx_at(g_pointer_x, g_pointer_y);
        const release_on_same_window = release_target != null and g_windows[release_target.?].window_id == state.window_id;
        const within_slop = intAbs(g_pointer_x - state.down_x) <= POINTER_GESTURE_SLOP and
            intAbs(g_pointer_y - state.down_y) <= POINTER_GESTURE_SLOP and
            (now_tick - state.down_tick) <= POINTER_GESTURE_CLICK_TICKS;
        if (!state.dragging and release_on_same_window and within_slop) {
            if (button_id == c.GFX_POINTER_BUTTON_LEFT) {
                maybe_emit_click_gesture(win, g_pointer_x, g_pointer_y, now_tick);
            } else {
                emit_pointer_gesture_for_window(win, g_pointer_x, g_pointer_y, button_id, c.GFX_POINTER_GESTURE_CLICK);
            }
        }
    }
    state.* = .{};
}

fn maybe_emit_pointer_drag_gestures(button_id: u32, buttons: u32) void {
    const state = pointer_button_state_for(button_id) orelse return;
    if (!state.active) return;
    if ((buttons & pointer_button_mask(button_id)) == 0) return;
    const win_idx = window_find_by_id(state.window_id) orelse {
        state.* = .{};
        return;
    };
    const win = g_windows[win_idx];
    const drag_dx = g_pointer_x - state.down_x;
    const drag_dy = g_pointer_y - state.down_y;
    if (!state.dragging) {
        if (intAbs(drag_dx) <= POINTER_GESTURE_SLOP and intAbs(drag_dy) <= POINTER_GESTURE_SLOP) {
            return;
        }
        state.dragging = true;
        state.last_x = g_pointer_x;
        state.last_y = g_pointer_y;
        emit_pointer_gesture_for_window(win, g_pointer_x, g_pointer_y, button_id, c.GFX_POINTER_GESTURE_DRAG_START);
        return;
    }
    if (state.last_x == g_pointer_x and state.last_y == g_pointer_y) return;
    state.last_x = g_pointer_x;
    state.last_y = g_pointer_y;
    emit_pointer_gesture_for_window(win, g_pointer_x, g_pointer_y, button_id, c.GFX_POINTER_GESTURE_DRAG_MOVE);
}

fn maybe_emit_pointer_gestures(dx: i32, dy: i32, buttons: u32, prev_buttons: u32) void {
    const now_tick: u32 = if (api().sched_ticks) |sched_ticks| sched_ticks() else 0;
    const left_now = (buttons & pointer_button_mask(c.GFX_POINTER_BUTTON_LEFT)) != 0;
    const left_prev = (prev_buttons & pointer_button_mask(c.GFX_POINTER_BUTTON_LEFT)) != 0;
    const right_now = (buttons & pointer_button_mask(c.GFX_POINTER_BUTTON_RIGHT)) != 0;
    const right_prev = (prev_buttons & pointer_button_mask(c.GFX_POINTER_BUTTON_RIGHT)) != 0;

    if (left_now and !left_prev) handle_pointer_button_down(c.GFX_POINTER_BUTTON_LEFT, now_tick);
    if (right_now and !right_prev) handle_pointer_button_down(c.GFX_POINTER_BUTTON_RIGHT, now_tick);

    if (dx != 0 or dy != 0) {
        maybe_emit_pointer_drag_gestures(c.GFX_POINTER_BUTTON_LEFT, buttons);
        maybe_emit_pointer_drag_gestures(c.GFX_POINTER_BUTTON_RIGHT, buttons);
    }

    if (!left_now and left_prev) handle_pointer_button_up(c.GFX_POINTER_BUTTON_LEFT, now_tick);
    if (!right_now and right_prev) handle_pointer_button_up(c.GFX_POINTER_BUTTON_RIGHT, now_tick);
}

fn handle_mouse_notify(msg: *const c.nd_ipc_message_t) void {
    // Pointer motion and buttons are the mouse driver's to report: a forged
    // notify would move the pointer and click for the user (#589).
    if (g_mouse_endpoint == IPC_ENDPOINT_NONE or !same_owner(g_mouse_endpoint, msg.source)) return;
    const old_x = g_pointer_x;
    const old_y = g_pointer_y;
    const dx8: i8 = @bitCast(@as(u8, @truncate(msg.arg0)));
    const dy8: i8 = @bitCast(@as(u8, @truncate(msg.arg1)));
    const dx: i32 = @as(i32, dx8);
    const dy: i32 = @as(i32, dy8);
    const buttons: u32 = msg.arg2 & 0x7;

    pointer_update_position(dx, dy);

    if (g_overlay_locked and (old_x != g_pointer_x or old_y != g_pointer_y)) {
        if (GFX_TRACE) {
            logMsg("[gfx-t] cursor move\n");
        }
        request_repaint_rect(cursor_rect_at(old_x, old_y));
        request_repaint_rect(cursor_rect_at(g_pointer_x, g_pointer_y));
    }

    const prev_buttons = g_pointer_buttons;
    const left_down_now = (buttons & 0x1) != 0;
    const left_down_prev = (prev_buttons & 0x1) != 0;

    if (!left_down_now and left_down_prev) {
        g_drag_window_id = 0;
        g_resize_window_id = 0;
    }

    handle_mouse_resize(dx, dy, left_down_now);
    handle_mouse_drag(dx, dy, left_down_now);
    handle_mouse_press_transition(left_down_now, left_down_prev);
    g_pointer_buttons = buttons;
    // The left button of a chrome press is hidden from the window; the other
    // buttons keep their transitions, so a gesture they began still ends.
    const window_mask: u32 = if (g_chrome_press) ~@as(u32, 0x1) else ~@as(u32, 0);
    maybe_emit_pointer_event(dx, dy, buttons & window_mask, prev_buttons & window_mask);
    maybe_emit_pointer_gestures(dx, dy, buttons & window_mask, prev_buttons & window_mask);
    if (g_chrome_press and !left_down_now) g_chrome_press = false;
    maybe_emit_wheel(@bitCast(@as(u8, @truncate(msg.arg3))));
}

/// Wheel travel goes to the window whose content is under the pointer, with
/// the pointer's content-local position; over chrome or the desktop it goes
/// nowhere, as a wheel over no scrollable thing does.
fn maybe_emit_wheel(notches: i8) void {
    if (notches == 0) return;
    const idx = window_topmost_at(g_pointer_x, g_pointer_y) orelse return;
    const win = g_windows[idx];
    const cr = window_content_rect(win);
    if (cr.w <= 0 or cr.h <= 0 or !point_in_rect(g_pointer_x, g_pointer_y, cr)) return;
    const rel_x: u32 = @intCast(g_pointer_x - cr.x);
    const rel_y: u32 = @intCast(g_pointer_y - cr.y);
    event_push(win.owner_endpoint, c.GFX_EVENT_WHEEL, win.window_id, pack_wheel_event(rel_x, rel_y, notches), win.window_id);
}

fn fb_set_overlay_lock(lock: bool) void {
    if (g_fb_endpoint == IPC_ENDPOINT_NONE) return;
    send_oneway(g_fb_endpoint, c.FBTEXT_IPC_GFX_OVERLAY_REQ, if (lock) 1 else 0);
}

fn sync_console_mode_for_windows() void {
    // One-time: take the framebuffer for the GUI when the first window appears.
    // After this the compositor never auto-grabs vt-0 again — if the user
    // switches to a text slot it stays there until an explicit switch back
    // (the vt drives g_overlay_locked via VT_IPC_VIS_NOTIFY).  Re-grabbing vt-0
    // whenever windows are present would fight a user switch-away.
    if (g_did_startup_switch) return;
    if (active_presented_window_count() == 0) return;
    if (GFX_TRACE) {
        logMsg("[gfx-t] sync: startup lock\n");
    }
    try_switch_to_gfx_tty();
    // The vt locks the overlay as part of switching to vt-0, but at startup it
    // is already on vt-0 (a no-op switch that does not touch the overlay), so
    // lock it explicitly here for that first grab.
    fb_set_overlay_lock(true);
    g_overlay_locked = true;
    g_did_startup_switch = true;
    request_repaint_full();
}

fn reply_with_status(msg: *const c.nd_ipc_message_t, status: i32, arg1: u32, arg2: u32, arg3: u32) void {
    var resp: c.nd_ipc_message_t = undefined;
    if (msg.source == IPC_ENDPOINT_NONE or msg.request_id == 0) return;
    resp.type = c.GFX_IPC_RESP;
    resp.source = g_gfx_endpoint;
    resp.destination = msg.source;
    resp.request_id = msg.request_id;
    resp.arg0 = @bitCast(status);
    resp.arg1 = arg1;
    resp.arg2 = arg2;
    resp.arg3 = arg3;
    // Retry hard: a dropped reply leaves the client blocked forever.  The client
    // is blocked receiving on its endpoint, so the endpoint is empty and the
    // send normally succeeds on the first try; the loop only covers a transient
    // IPC_ERR_FULL burst, and gives up after the guard below. Any other failure
    // is final: an endpoint that is gone (its process ended with the request in
    // flight) never takes the reply, and retrying would stall the compositor
    // for every client (#590).
    var tries: u32 = 0;
    while (true) {
        const rc = api().ipc_send.?(ctxId(), msg.source, &resp);
        if (rc != c.WASMOS_FULL) break; // sent (0), or never will be
        tries +%= 1;
        if (GFX_TRACE and tries == 64) {
            logMsg("[gfx-t] reply_with_status: 64 retries — may hang\n");
        }
        api().sched_yield.?();
        if (tries > 4096) break; // last-resort guard against truly broken endpoints
    }
}

fn reply_unsupported(msg: *const c.nd_ipc_message_t) void {
    reply_with_status(msg, c.WASMOS_ERR_GFX_UNSUPPORTED, 0, 0, 0);
}

fn gfx_header_valid(magic: u32, ver_opcode: u32) bool {
    const version: u16 = @intCast(ver_opcode >> 16);
    return magic == c.GFX_IPC_ABI_MAGIC and version == c.GFX_IPC_ABI_VERSION;
}

fn gfx_header_opcode(ver_opcode: u32) u16 {
    return @intCast(ver_opcode & 0xFFFF);
}

fn window_find_by_id(id: u32) ?usize {
    var i: usize = 0;
    while (i < g_windows.len) : (i += 1) {
        if (g_windows[i].in_use and g_windows[i].window_id == id) return i;
    }
    return null;
}

fn window_alloc(owner_endpoint: u32, width: u32, height: u32) ?usize {
    var i: usize = 0;
    while (i < g_windows.len) : (i += 1) {
        if (g_windows[i].in_use) continue;
        g_windows[i].in_use = true;
        g_windows[i].owner_endpoint = owner_endpoint;
        g_windows[i].window_id = g_next_window_id;
        g_windows[i].width = width;
        g_windows[i].height = height;
        g_windows[i].z = g_next_z;
        g_windows[i].generation = 1;
        g_windows[i].current_buffer_id = 0;
        // A new window opens on the space the user is looking at.
        g_windows[i].space = g_active_space;
        g_title_run_cache[i] = .{};

        if (g_fb_info_valid) {
            const off = @as(i32, @intCast((g_windows[i].z & 0xF) * 20));
            const max_x: i32 = @intCast(g_fb_info.framebuffer_width);
            const max_y: i32 = @intCast(g_fb_info.framebuffer_height);
            g_windows[i].x = @min(24 + off, if (max_x > 1) max_x - 1 else 0);
            g_windows[i].y = @min(24 + off, if (max_y > 1) max_y - 1 else 0);
        } else {
            g_windows[i].x = 16;
            g_windows[i].y = 16;
        }

        g_next_window_id +%= 1;
        if (g_next_window_id == 0) g_next_window_id = 1;
        g_next_z +%= 1;
        if (g_next_z == 0) g_next_z = 1;
        return i;
    }
    return null;
}

fn buffer_find_by_id(buffer_id: u32) ?usize {
    var i: usize = 0;
    while (i < g_buffers.len) : (i += 1) {
        if (g_buffers[i].in_use and g_buffers[i].buffer_id == buffer_id) return i;
    }
    return null;
}

fn detach_buffer_from_windows(buffer_id: u32) bool {
    var changed = false;
    var i: usize = 0;
    while (i < g_windows.len) : (i += 1) {
        if (!g_windows[i].in_use) continue;
        if (g_windows[i].current_buffer_id == buffer_id) {
            g_windows[i].current_buffer_id = 0;
            changed = true;
        }
    }
    return changed;
}

fn buffer_generate_id() ?u32 {
    var attempts: u32 = 0;
    while (attempts < 64) : (attempts += 1) {
        const id = rand_u32();
        if (id == 0) continue;
        if (buffer_find_by_id(id) == null) return id;
    }
    return null;
}

fn window_buffer_in_use(buffer_id: u32) bool {
    var i: usize = 0;
    while (i < g_windows.len) : (i += 1) {
        if (g_windows[i].in_use and g_windows[i].current_buffer_id == buffer_id) return true;
    }
    return false;
}

fn fill_rect(x0: i32, y0: i32, w: i32, h: i32, color: u32) void {
    if (!g_fb_info_valid or g_backbuffer_pixels == null or w <= 0 or h <= 0) return;
    var sx = x0;
    var sy = y0;
    var ex = x0 + w;
    var ey = y0 + h;
    const max_x: i32 = @intCast(g_fb_info.framebuffer_width);
    const max_y: i32 = @intCast(g_fb_info.framebuffer_height);
    if (sx < 0) sx = 0;
    if (sy < 0) sy = 0;
    if (ex > max_x) ex = max_x;
    if (ey > max_y) ey = max_y;
    if (sx >= ex or sy >= ey) return;

    const stride: usize = @intCast(g_fb_info.framebuffer_stride);
    const fb = g_backbuffer_pixels.?;
    const row_w: usize = @intCast(ex - sx);
    var y = sy;
    while (y < ey) : (y += 1) {
        const row_base: usize = @as(usize, @intCast(y)) * stride + @as(usize, @intCast(sx));
        var col: usize = 0;
        while (col + 4 <= row_w) : (col += 4) {
            fb[row_base + col] = color;
            fb[row_base + col + 1] = color;
            fb[row_base + col + 2] = color;
            fb[row_base + col + 3] = color;
        }
        while (col < row_w) : (col += 1) {
            fb[row_base + col] = color;
        }
    }
}

fn rect_intersects(a: c.gfx_rect_t, b: c.gfx_rect_t) bool {
    const a_x2 = a.x + a.w;
    const a_y2 = a.y + a.h;
    const b_x2 = b.x + b.w;
    const b_y2 = b.y + b.h;
    return a.x < b_x2 and b.x < a_x2 and a.y < b_y2 and b.y < a_y2;
}

fn rect_from_window(slot: window_slot_t) c.gfx_rect_t {
    return .{ .x = slot.x, .y = slot.y, .w = window_outer_width(slot), .h = window_outer_height(slot) };
}

fn cursor_rect_at(x: i32, y: i32) c.gfx_rect_t {
    return .{ .x = x, .y = y, .w = CURSOR_W, .h = CURSOR_H };
}

fn draw_cursor_overlay(region: c.gfx_rect_t) void {
    if (!g_fb_info_valid or g_backbuffer_pixels == null) return;
    const cr = cursor_rect_at(g_pointer_x, g_pointer_y);
    if (!rect_intersects(region, cr)) {
        if (GFX_TRACE) {
            logMsg("[gfx-t] cursor no-intersect\n");
        }
        return;
    }

    var y: i32 = 0;
    while (y < CURSOR_H) : (y += 1) {
        var x: i32 = 0;
        while (x < CURSOR_W) : (x += 1) {
            if (x > y) continue;
            const px = g_pointer_x + x;
            const py = g_pointer_y + y;
            if (px < region.x or py < region.y or px >= region.x + region.w or py >= region.y + region.h) continue;
            const edge = (x == 0 or y == 0 or x == y);
            const color: u32 = if (edge) 0xFF000000 else 0xFFFFFFFF;
            fill_rect(px, py, 1, 1, color);
        }
    }
}

fn draw_window_placeholder(win: window_slot_t, clip: c.gfx_rect_t) void {
    const tone = @as(u32, (win.window_id * 37) & 0x7F);
    const body_color = 0x203040 | (tone << 16) | ((tone >> 1) << 8);
    fill_rect(clip.x, clip.y, clip.w, clip.h, body_color);
}

fn window_close_rect(win: window_slot_t) c.gfx_rect_t {
    const ww = window_outer_width(win);
    const close_y = win.y + (CHROME_TITLE_H - CHROME_CLOSE_SZ) / 2;
    return .{
        .x = win.x + ww - CHROME_CLOSE_PAD - CHROME_CLOSE_SZ,
        .y = close_y,
        .w = CHROME_CLOSE_SZ,
        .h = CHROME_CLOSE_SZ,
    };
}

fn window_max_rect(win: window_slot_t) c.gfx_rect_t {
    const ww = window_outer_width(win);
    const max_y = win.y + (CHROME_TITLE_H - CHROME_MAX_SZ) / 2;
    return .{
        .x = win.x + ww - CHROME_CLOSE_PAD - CHROME_CLOSE_SZ - CHROME_BTN_GAP - CHROME_MAX_PAD - CHROME_MAX_SZ,
        .y = max_y,
        .w = CHROME_MAX_SZ,
        .h = CHROME_MAX_SZ,
    };
}

fn window_close_hit_rect(win: window_slot_t) c.gfx_rect_t {
    const ww = window_outer_width(win);
    // Starts at the left edge of the inter-button gap so the zone never
    // overlaps the visual maximize button, regardless of padding constants.
    const hit_x = win.x + ww - CHROME_CLOSE_PAD - CHROME_CLOSE_SZ - CHROME_BTN_GAP;
    return .{
        .x = hit_x,
        .y = win.y,
        .w = (win.x + ww) - hit_x,
        .h = CHROME_TITLE_H,
    };
}

fn window_max_hit_rect(win: window_slot_t) c.gfx_rect_t {
    const ww = window_outer_width(win);
    const close_x = win.x + ww - CHROME_CLOSE_PAD - CHROME_CLOSE_SZ - CHROME_BTN_GAP;
    return .{
        .x = close_x - CHROME_MAX_HIT_W,
        .y = win.y,
        .w = CHROME_MAX_HIT_W,
        .h = CHROME_TITLE_H,
    };
}

fn window_title_rect(win: window_slot_t) c.gfx_rect_t {
    const ww = window_outer_width(win);
    const close_x = ww - CHROME_CLOSE_PAD - CHROME_CLOSE_SZ - CHROME_BTN_GAP;
    const title_w = close_x - CHROME_MAX_HIT_W - CHROME_BORDER;
    return .{
        .x = win.x + CHROME_BORDER,
        .y = win.y,
        .w = if (title_w > 0) title_w else 0,
        .h = CHROME_TITLE_H,
    };
}

fn window_resize_rect(win: window_slot_t) c.gfx_rect_t {
    const ww = window_outer_width(win);
    const wh = window_outer_height(win);
    return .{
        .x = win.x + ww - CHROME_RESIZE_HANDLE_SZ,
        .y = win.y + wh - CHROME_RESIZE_HANDLE_SZ,
        .w = CHROME_RESIZE_HANDLE_SZ,
        .h = CHROME_RESIZE_HANDLE_SZ,
    };
}

fn window_content_rect(win: window_slot_t) c.gfx_rect_t {
    if (window_has_no_content(win)) {
        return .{
            .x = win.x + (if (window_has_no_chrome(win)) 0 else CHROME_BORDER),
            .y = win.y + (if (window_has_no_chrome(win)) 0 else CHROME_TITLE_H),
            .w = 0,
            .h = 0,
        };
    }
    if (window_has_no_chrome(win)) {
        return .{ .x = win.x, .y = win.y, .w = @intCast(win.width), .h = @intCast(win.height) };
    }
    return .{
        .x = win.x + CHROME_BORDER,
        .y = win.y + CHROME_TITLE_H,
        .w = @intCast(win.width),
        .h = @intCast(win.height),
    };
}

fn point_in_rect(x: i32, y: i32, r: c.gfx_rect_t) bool {
    return x >= r.x and y >= r.y and x < r.x + r.w and y < r.y + r.h;
}

/// fill_rect restricted to `clip`.
fn fill_rect_in(clip: c.gfx_rect_t, x0: i32, y0: i32, w: i32, h: i32, color: u32) void {
    const x1 = @max(x0, clip.x);
    const y1 = @max(y0, clip.y);
    const x2 = @min(x0 + w, clip.x + clip.w);
    const y2 = @min(y0 + h, clip.y + clip.h);
    if (x1 >= x2 or y1 >= y2) return;
    fill_rect(x1, y1, x2 - x1, y2 - y1, color);
}

/// The frame color of a chromed window: its border, and the arc its rounded
/// corners follow (paint_window).
fn chrome_border_color(focused: bool) u32 {
    return if (focused) 0xFF7EC8FF else 0xFF5A6A7A;
}

/// The backbuffer as pixels, with `clip` cut to it; null before a framebuffer.
fn backbuffer_view(clip: c.gfx_rect_t) ?struct { px: []u32, stride: usize, clip: blit.Rect } {
    const pixels = g_backbuffer_pixels orelse return null;
    if (!g_fb_info_valid) return null;
    const fw: i32 = @intCast(g_fb_info.framebuffer_width);
    const fh: i32 = @intCast(g_fb_info.framebuffer_height);
    const x0 = @max(clip.x, 0);
    const y0 = @max(clip.y, 0);
    const x1 = @min(clip.x + clip.w, fw);
    const y1 = @min(clip.y + clip.h, fh);
    if (x0 >= x1 or y0 >= y1) return null;
    return .{
        .px = pixels[0 .. g_backbuffer_capacity_bytes / 4],
        .stride = @intCast(g_fb_info.framebuffer_stride),
        .clip = .{ .x = x0, .y = y0, .w = x1 - x0, .h = y1 - y0 },
    };
}

fn draw_window_chrome(win: window_slot_t, clip: c.gfx_rect_t, focused: bool) void {
    const wr = rect_from_window(win);
    if (!rect_intersects(clip, wr)) return;

    const border_color = chrome_border_color(focused);
    const title_color: u32 = if (focused) 0xFF173A53 else 0xFF202A33;
    const close_bg: u32 = 0xFFE05252;
    const max_bg: u32 = 0xFF4C9A57;
    const glyph_fg: u32 = 0xFFFFFFFF;

    const ww = window_outer_width(win);
    const wh = window_outer_height(win);
    fill_rect_in(clip, win.x, win.y, ww, CHROME_BORDER, border_color);
    fill_rect_in(clip, win.x, win.y, CHROME_BORDER, wh, border_color);
    fill_rect_in(clip, win.x + ww - CHROME_BORDER, win.y, CHROME_BORDER, wh, border_color);
    fill_rect_in(clip, win.x, win.y + wh - CHROME_BORDER, ww, CHROME_BORDER, border_color);
    fill_rect_in(clip, win.x + CHROME_BORDER, win.y + CHROME_BORDER, ww - (CHROME_BORDER * 2), CHROME_TITLE_H - CHROME_BORDER, title_color);

    // Round buttons with thin symbols (blit.zig glyph masks), anti-aliased
    // against the title bar.
    if (backbuffer_view(clip)) |bb| {
        const cr = window_close_rect(win);
        const mr = window_max_rect(win);
        blit.drawGlyph(bb.px, bb.stride, .disc, cr.x, cr.y, close_bg, bb.clip);
        blit.drawGlyph(bb.px, bb.stride, .close, cr.x, cr.y, glyph_fg, bb.clip);
        blit.drawGlyph(bb.px, bb.stride, .disc, mr.x, mr.y, max_bg, bb.clip);
        blit.drawGlyph(bb.px, bb.stride, if (win.is_maximized) .restore else .maximize, mr.x, mr.y, glyph_fg, bb.clip);
    }
}

fn resize_window_and_notify(window_idx: usize, x: i32, y: i32, width: u32, height: u32) void {
    const old_wr = rect_from_window(g_windows[window_idx]);
    g_windows[window_idx].generation +%= 1;
    if (g_windows[window_idx].generation == 0) g_windows[window_idx].generation = 1;
    g_windows[window_idx].current_buffer_id = 0;
    g_windows[window_idx].x = x;
    g_windows[window_idx].y = y;
    g_windows[window_idx].width = width;
    g_windows[window_idx].height = height;
    const new_wr = rect_from_window(g_windows[window_idx]);
    request_repaint_rect(old_wr);
    request_repaint_rect(new_wr);
    const win = g_windows[window_idx];
    event_drop_resize_for_window(win.owner_endpoint, win.window_id);
    event_push(win.owner_endpoint, c.GFX_EVENT_RESIZE, win.window_id, pack_u16_pair(win.width, win.height), win.window_id);
}

/// The height of the strip RESERVE_TOP windows keep at the top of the
/// screen: the lowest bottom edge among them that are not hidden, whichever
/// space is active (the strip is the layout's, not the scene's). 0 for none.
fn reserved_top_strip() i32 {
    var strip: i32 = 0;
    var i: usize = 0;
    while (i < g_windows.len) : (i += 1) {
        const win = g_windows[i];
        if (!win.in_use or window_is_invisible(win) or (win.flags & GFX_WINDOW_FLAG_RESERVE_TOP) == 0) continue;
        strip = @max(strip, win.y + window_outer_height(win));
    }
    return strip;
}

/// After anything that can move the strip (a RESERVE_TOP window's flags,
/// geometry or end), refit what fills the area below it when it did move.
fn refit_if_strip_moved(old_strip: i32) void {
    if (reserved_top_strip() == old_strip) return;
    var i: usize = 0;
    while (i < g_windows.len) : (i += 1) {
        if (g_windows[i].in_use) fit_window(i);
    }
}

/// What a maximized window fills: the display below the reserved strip.
fn work_area() spaces.Rect {
    return spaces.workArea(@intCast(g_fb_info.framebuffer_width), @intCast(g_fb_info.framebuffer_height), reserved_top_strip());
}

/// The outer rect a window's state gives it, or null when it is placed
/// freely: a FULLSCREEN window fills the display, a FULLSCREEN_WITH_BAR or
/// maximized one the work area.
fn window_fitted_rect(win: window_slot_t) ?spaces.Rect {
    if (!g_fb_info_valid) return null;
    if ((win.flags & GFX_WINDOW_FLAG_FULLSCREEN) != 0) {
        return .{ .x = 0, .y = 0, .w = @intCast(g_fb_info.framebuffer_width), .h = @intCast(g_fb_info.framebuffer_height) };
    }
    if ((win.flags & GFX_WINDOW_FLAG_FULLSCREEN_WITH_BAR) != 0 or win.is_maximized) return work_area();
    return null;
}

/// Give a fullscreen or maximized window the rect its state asks for, with a
/// RESIZE event when that changes its geometry; any other window is clamped
/// to the framebuffer. Run when the flags, the display mode or the strip
/// change.
fn fit_window(window_idx: usize) void {
    const r = window_fitted_rect(g_windows[window_idx]) orelse {
        clamp_window_to_framebuffer(window_idx);
        return;
    };
    const no_chrome = window_has_no_chrome(g_windows[window_idx]);
    const w: u32 = @intCast(content_width_for_outer_limit(r.w, no_chrome));
    const h: u32 = @intCast(content_height_for_outer_limit(r.h, no_chrome));
    const win = g_windows[window_idx];
    if (win.x == r.x and win.y == r.y and win.width == w and win.height == h) return;
    resize_window_and_notify(window_idx, r.x, r.y, w, h);
}

fn try_toggle_maximize(window_idx: usize) bool {
    if (!g_fb_info_valid) return false;
    const fb_w = g_fb_info.framebuffer_width;
    const fb_h = g_fb_info.framebuffer_height;
    if (fb_w == 0 or fb_h == 0) return false;

    if (!g_windows[window_idx].is_maximized) {
        g_windows[window_idx].restore_x = g_windows[window_idx].x;
        g_windows[window_idx].restore_y = g_windows[window_idx].y;
        g_windows[window_idx].restore_w = g_windows[window_idx].width;
        g_windows[window_idx].restore_h = g_windows[window_idx].height;
        g_windows[window_idx].is_maximized = true;
        fit_window(window_idx);
        return true;
    }

    var restore_w = g_windows[window_idx].restore_w;
    var restore_h = g_windows[window_idx].restore_h;
    if (restore_w < GFX_WINDOW_MIN_DIM or restore_h < GFX_WINDOW_MIN_DIM) return false;
    if (restore_w > GFX_WINDOW_MAX_DIM) restore_w = GFX_WINDOW_MAX_DIM;
    if (restore_h > GFX_WINDOW_MAX_DIM) restore_h = GFX_WINDOW_MAX_DIM;
    const no_chrome = window_has_no_chrome(g_windows[window_idx]);
    const restore_max_w: u32 = @intCast(content_width_for_outer_limit(@intCast(fb_w), no_chrome));
    const restore_max_h: u32 = @intCast(content_height_for_outer_limit(@intCast(fb_h), no_chrome));
    if (restore_w > restore_max_w) restore_w = restore_max_w;
    if (restore_h > restore_max_h) restore_h = restore_max_h;

    const restore_outer_w = window_outer_width_for(restore_w, no_chrome);
    const restore_outer_h = window_outer_height_for(restore_h, no_chrome);
    const max_x: i32 = if (@as(i32, @intCast(fb_w)) > restore_outer_w) @as(i32, @intCast(fb_w)) - restore_outer_w else 0;
    const max_y: i32 = if (@as(i32, @intCast(fb_h)) > restore_outer_h) @as(i32, @intCast(fb_h)) - restore_outer_h else 0;
    const restore_x = clamp(g_windows[window_idx].restore_x, 0, max_x);
    const restore_y = clamp(g_windows[window_idx].restore_y, 0, max_y);
    g_windows[window_idx].is_maximized = false;
    resize_window_and_notify(window_idx, restore_x, restore_y, restore_w, restore_h);
    return true;
}

fn blend_u8(dst: u32, src: u32, alpha: u8) u32 {
    if (alpha == 0) return dst;
    if (alpha == 255) return src;
    const a: u32 = alpha;
    const inv: u32 = 255 - a;
    const dr: u32 = (dst >> 16) & 0xFF;
    const dg: u32 = (dst >> 8) & 0xFF;
    const db: u32 = dst & 0xFF;
    const sr: u32 = (src >> 16) & 0xFF;
    const sg: u32 = (src >> 8) & 0xFF;
    const sb: u32 = src & 0xFF;
    const r: u32 = (sr * a + dr * inv) / 255;
    const g: u32 = (sg * a + dg * inv) / 255;
    const b: u32 = (sb * a + db * inv) / 255;
    return 0xFF000000 | (r << 16) | (g << 8) | b;
}

fn draw_glyph_mask(dst_x: i32, dst_y: i32, glyph_w: i32, glyph_h: i32, mask: [*]const u8, clip: c.gfx_rect_t, color: u32) void {
    if (g_backbuffer_pixels == null or !g_fb_info_valid) return;
    const fb = g_backbuffer_pixels.?;
    const stride: usize = @intCast(g_fb_info.framebuffer_stride);
    var y: i32 = 0;
    while (y < glyph_h) : (y += 1) {
        const py = dst_y + y;
        if (py < clip.y or py >= clip.y + clip.h) continue;
        if (py < 0 or py >= @as(i32, @intCast(g_fb_info.framebuffer_height))) continue;
        var x: i32 = 0;
        while (x < glyph_w) : (x += 1) {
            const px = dst_x + x;
            if (px < clip.x or px >= clip.x + clip.w) continue;
            if (px < 0 or px >= @as(i32, @intCast(g_fb_info.framebuffer_width))) continue;
            const a = mask[@as(usize, @intCast(y * glyph_w + x))];
            if (a == 0) continue;
            const idx: usize = @as(usize, @intCast(py)) * stride + @as(usize, @intCast(px));
            fb[idx] = blend_u8(fb[idx], color, a);
        }
    }
}

fn glyph_cache_lookup(codepoint: u32) ?usize {
    var i: usize = 0;
    while (i < g_glyph_cache.len) : (i += 1) {
        if (g_glyph_cache[i].valid and g_glyph_cache[i].codepoint == codepoint) return i;
    }
    return null;
}

fn glyph_cache_slot_for_new() ?usize {
    var i: usize = 0;
    while (i < g_glyph_cache.len) : (i += 1) {
        if (!g_glyph_cache[i].valid) return i;
    }
    return null;
}

// A transfer buffer this service OWNS and lends to the font service for the
// call. Growing releases the old one, which cascade-revokes its borrow, so no
// explicit unborrow is needed and nothing is stranded.
fn ensure_font_buffer(buffer_id: *u32, borrow_id: *u32, mapped_ptr: *?[*]u8, cap: *usize, need_bytes: usize, grant_flags: u32) bool {
    if (need_bytes == 0) return false;
    if (buffer_id.* != 0 and mapped_ptr.* != null and cap.* >= need_bytes) return true;
    const pages: usize = (need_bytes + 4095) / 4096;
    const bytes = pages * 4096;
    var new_id: u32 = 0;
    const raw = api().xfer_buffer_acquire.?(c.ND_BUFFER_KIND_XFER, @intCast(bytes), &new_id);
    if (raw == null or new_id == 0) return false;
    const new_borrow = api().xfer_buffer_borrow.?(g_font_endpoint, new_id, grant_flags);
    if (new_borrow <= 0) {
        _ = api().xfer_buffer_release.?(new_id);
        return false;
    }
    if (buffer_id.* != 0) {
        _ = api().xfer_buffer_release.?(buffer_id.*);
    }
    buffer_id.* = new_id;
    borrow_id.* = @intCast(new_borrow);
    mapped_ptr.* = @ptrCast(@alignCast(raw.?));
    cap.* = bytes;
    return true;
}

// Fill the request descriptor at the head of the text buffer. The UTF-8 run
// follows it in the same buffer, so one buffer and one borrow carry the whole
// request; the mask fields stay zero for a measure.
fn font_fill_request(text_len: i32, mask_buffer_id: u32, mask_borrow_id: u32) void {
    const desc: *c.font_raster_request_t = @ptrCast(@alignCast(g_font_text_ptr.?));
    desc.handle_id = @bitCast(g_font_title_handle);
    desc.text_len = text_len;
    desc.mask_buffer_id = @bitCast(mask_buffer_id);
    desc.mask_borrow_id = @bitCast(mask_borrow_id);
}

fn font_measure_and_raster_text(text: []const u8, out_w: *i32, out_h: *i32, out_x0: *i16, out_y0: *i16, out_adv: *i32) bool {
    if (g_font_endpoint == IPC_ENDPOINT_NONE or g_font_title_handle == 0) return false;
    if (text.len == 0) return false;
    if (!ensure_font_buffer(&g_font_text_buffer_id, &g_font_text_borrow_id, &g_font_text_ptr, &g_font_text_cap, @sizeOf(c.font_raster_request_t) + text.len + 1, c.ND_BUFFER_BORROW_READ)) return false;
    // The run follows the descriptor in the same buffer.
    const text_off = @sizeOf(c.font_raster_request_t);
    var i: usize = 0;
    while (i < text.len) : (i += 1) g_font_text_ptr.?[text_off + i] = text[i];
    g_font_text_ptr.?[text_off + text.len] = 0;

    var reply: c.nd_ipc_message_t = undefined;
    const req_id_measure = g_runtime_lookup_req_id;
    g_runtime_lookup_req_id +%= 1;
    font_fill_request(@intCast(text.len), 0, 0);
    if (font_ipc_call_budgeted(g_font_endpoint, req_id_measure, c.FONT_IPC_MEASURE_GLYPH_REQ, @bitCast(g_font_text_buffer_id), 0, @intCast(@sizeOf(c.font_raster_request_t) + text.len), @bitCast(g_font_text_borrow_id), &reply, 32) != 0) {
        return false;
    }
    if (reply.type != c.FONT_IPC_RESP or @as(i32, @bitCast(reply.arg0)) != c.WASMOS_ERR_NONE) {
        return false;
    }
    const packed_wh = reply.arg1;
    const packed_xy = reply.arg2;
    const w: i32 = @as(i32, @intCast(packed_wh & 0xFFFF));
    const h: i32 = @as(i32, @intCast((packed_wh >> 16) & 0xFFFF));
    const x0: i16 = @bitCast(@as(u16, @truncate(packed_xy & 0xFFFF)));
    const y0: i16 = @bitCast(@as(u16, @truncate((packed_xy >> 16) & 0xFFFF)));
    const adv: i32 = @bitCast(reply.arg3);

    out_w.* = w;
    out_h.* = h;
    out_x0.* = x0;
    out_y0.* = y0;
    out_adv.* = adv;

    if (w <= 0 or h <= 0) return true;
    const pixel_count_i32 = w * h;
    if (pixel_count_i32 <= 0) return false;
    const pixel_count: usize = @intCast(pixel_count_i32);
    if (pixel_count > GFX_MAX_GLYPH_BYTES) return false;
    if (!ensure_font_buffer(&g_font_mask_buffer_id, &g_font_mask_borrow_id, &g_font_mask_ptr, &g_font_mask_cap, pixel_count, c.ND_BUFFER_BORROW_WRITE)) return false;

    const req_id_into = g_runtime_lookup_req_id;
    g_runtime_lookup_req_id +%= 1;
    font_fill_request(@intCast(text.len), g_font_mask_buffer_id, g_font_mask_borrow_id);
    if (font_ipc_call_budgeted(g_font_endpoint, req_id_into, c.FONT_IPC_RASTER_GLYPH_INTO_REQ, @bitCast(g_font_text_buffer_id), 0, @intCast(@sizeOf(c.font_raster_request_t) + text.len), @bitCast(g_font_text_borrow_id), &reply, 32) != 0) {
        return false;
    }
    if (reply.type != c.FONT_IPC_RESP or @as(i32, @bitCast(reply.arg0)) != c.WASMOS_ERR_NONE) {
        return false;
    }
    return true;
}

fn build_window_title_label(slot_idx: usize, out: *[GFX_MAX_TITLE_LABEL]u8) usize {
    const win = g_windows[slot_idx];
    if (win.title_len > 0) {
        const n = @min(@as(usize, win.title_len), out.len);
        @memcpy(out[0..n], win.title[0..n]);
        return n;
    }
    // fall back to "win N"
    const prefix = "win ";
    var n: usize = 0;
    while (n < prefix.len) : (n += 1) out[n] = prefix[n];
    var id = win.window_id;
    var tmp: [10]u8 = undefined;
    var digits: usize = 0;
    while (true) {
        tmp[digits] = @intCast('0' + (id % 10));
        digits += 1;
        id /= 10;
        if (id == 0 or digits == tmp.len) break;
    }
    var d: usize = 0;
    while (d < digits and n < out.len) : (d += 1) {
        out[n] = tmp[digits - 1 - d];
        n += 1;
    }
    return n;
}

fn title_cache_valid_for_window(slot_idx: usize, win: window_slot_t, label: []const u8) bool {
    const e = g_title_run_cache[slot_idx];
    if (!e.valid) return false;
    if (e.window_id != win.window_id or e.window_generation != win.generation) return false;
    if (e.label_len != label.len) return false;
    var i: usize = 0;
    while (i < label.len) : (i += 1) {
        if (e.label[i] != label[i]) return false;
    }
    return true;
}

fn refresh_title_cache(slot_idx: usize, win: window_slot_t, label: []const u8) bool {
    var w: i32 = 0;
    var h: i32 = 0;
    var x0: i16 = 0;
    var y0: i16 = 0;
    var adv: i32 = 0;
    if (!font_measure_and_raster_text(label, &w, &h, &x0, &y0, &adv)) return false;

    var entry = title_run_cache_entry_t{
        .valid = true,
        .window_id = win.window_id,
        .window_generation = win.generation,
        .label_len = label.len,
        .w = w,
        .h = h,
        .x0 = x0,
        .y0 = y0,
        .advance_x = adv,
        .mask_len = 0,
    };
    var i: usize = 0;
    while (i < label.len) : (i += 1) entry.label[i] = label[i];

    if (w > 0 and h > 0) {
        const pixel_count_i32 = w * h;
        if (pixel_count_i32 <= 0) return false;
        const pixel_count: usize = @intCast(pixel_count_i32);
        if (pixel_count > entry.mask_data.len or g_font_mask_ptr == null) return false;
        const src = g_font_mask_ptr.?;
        var j: usize = 0;
        while (j < pixel_count) : (j += 1) entry.mask_data[j] = src[j];
        entry.mask_len = pixel_count;
    }
    g_title_run_cache[slot_idx] = entry;
    return true;
}

fn codepoint_to_utf8(cp: u32, buf: [*]u8) usize {
    if (cp < 0x80) {
        buf[0] = @intCast(cp);
        return 1;
    } else if (cp < 0x800) {
        buf[0] = @intCast(0xC0 | (cp >> 6));
        buf[1] = @intCast(0x80 | (cp & 0x3F));
        return 2;
    } else if (cp < 0x10000) {
        buf[0] = @intCast(0xE0 | (cp >> 12));
        buf[1] = @intCast(0x80 | ((cp >> 6) & 0x3F));
        buf[2] = @intCast(0x80 | (cp & 0x3F));
        return 3;
    } else {
        buf[0] = @intCast(0xF0 | (cp >> 18));
        buf[1] = @intCast(0x80 | ((cp >> 12) & 0x3F));
        buf[2] = @intCast(0x80 | ((cp >> 6) & 0x3F));
        buf[3] = @intCast(0x80 | (cp & 0x3F));
        return 4;
    }
}

fn glyph_cache_insert_from_font(codepoint: u32) bool {
    if (glyph_cache_lookup(codepoint) != null) return true;
    if (g_font_endpoint == IPC_ENDPOINT_NONE or g_font_title_handle == 0) return false;
    const slot = glyph_cache_slot_for_new() orelse return false;
    if (!ensure_font_buffer(&g_font_text_buffer_id, &g_font_text_borrow_id, &g_font_text_ptr, &g_font_text_cap, @sizeOf(c.font_raster_request_t) + 5, c.ND_BUFFER_BORROW_READ)) return false;
    const text_off = @sizeOf(c.font_raster_request_t);
    const utf8_len = codepoint_to_utf8(codepoint, g_font_text_ptr.? + text_off);
    g_font_text_ptr.?[text_off + utf8_len] = 0;

    var reply: c.nd_ipc_message_t = undefined;
    const req_id = g_runtime_lookup_req_id;
    g_runtime_lookup_req_id +%= 1;
    font_fill_request(@intCast(utf8_len), 0, 0);
    if (font_ipc_call_budgeted(g_font_endpoint, req_id, c.FONT_IPC_MEASURE_GLYPH_REQ, @bitCast(g_font_text_buffer_id), 0, @intCast(@sizeOf(c.font_raster_request_t) + utf8_len), @bitCast(g_font_text_borrow_id), &reply, 32) != 0) {
        return false;
    }
    if (reply.type != c.FONT_IPC_RESP or @as(i32, @bitCast(reply.arg0)) != c.WASMOS_ERR_NONE) {
        return false;
    }

    const packed_wh = reply.arg1;
    const packed_xy = reply.arg2;
    const w: i32 = @as(i32, @intCast(packed_wh & 0xFFFF));
    const h: i32 = @as(i32, @intCast((packed_wh >> 16) & 0xFFFF));
    const x0: i16 = @bitCast(@as(u16, @truncate(packed_xy & 0xFFFF)));
    const y0: i16 = @bitCast(@as(u16, @truncate((packed_xy >> 16) & 0xFFFF)));
    var entry = glyph_cache_entry_t{
        .valid = true,
        .codepoint = codepoint,
        .w = w,
        .h = h,
        .x0 = x0,
        .y0 = y0,
        .mask_len = 0,
    };
    if (w > 0 and h > 0) {
        const pixel_count_i32 = w * h;
        if (pixel_count_i32 < 0) {
            return false;
        }
        const pixel_count: usize = @intCast(pixel_count_i32);
        if (pixel_count > GFX_MAX_GLYPH_BYTES) {
            return false;
        }
        if (!ensure_font_buffer(&g_font_mask_buffer_id, &g_font_mask_borrow_id, &g_font_mask_ptr, &g_font_mask_cap, pixel_count, c.ND_BUFFER_BORROW_WRITE)) return false;
        const req_id_into = g_runtime_lookup_req_id;
        g_runtime_lookup_req_id +%= 1;
        font_fill_request(@intCast(utf8_len), g_font_mask_buffer_id, g_font_mask_borrow_id);
        if (font_ipc_call_budgeted(g_font_endpoint, req_id_into, c.FONT_IPC_RASTER_GLYPH_INTO_REQ, @bitCast(g_font_text_buffer_id), 0, @intCast(@sizeOf(c.font_raster_request_t) + utf8_len), @bitCast(g_font_text_borrow_id), &reply, 32) != 0) {
            return false;
        }
        if (reply.type != c.FONT_IPC_RESP or @as(i32, @bitCast(reply.arg0)) != c.WASMOS_ERR_NONE) {
            return false;
        }
        const mask_src: [*]const u8 = g_font_mask_ptr.?;
        var j: usize = 0;
        while (j < pixel_count) : (j += 1) {
            entry.mask_data[j] = mask_src[j];
        }
        entry.mask_len = pixel_count;
    }
    g_glyph_cache[slot] = entry;
    return true;
}

fn glyph_cache_get(codepoint: u32) ?*const glyph_cache_entry_t {
    if (glyph_cache_lookup(codepoint)) |idx| return &g_glyph_cache[idx];
    return null;
}

// TODO: glyph pre-priming is not implemented — title runs are rasterised on
// demand by refresh_title_cache, so the first paint of a new title blocks on two
// synchronous font-service calls.  TITLE_GLYPHS and the per-codepoint glyph
// cache exist for the priming path that would fill it in the idle loop.
fn prime_title_glyph_step() void {
    _ = TITLE_GLYPHS;
}

fn draw_window_title_text(win: window_slot_t, clip: c.gfx_rect_t) void {
    _ = clip;
    if (g_font_endpoint == IPC_ENDPOINT_NONE or g_font_title_handle == 0) return;
    const slot_idx = window_find_by_id(win.window_id) orelse return;
    const cr = window_close_rect(win);
    const title_clip = window_title_rect(win);
    const pen_x: i32 = win.x + CHROME_BORDER + 4;
    const base_y: i32 = win.y + CHROME_TITLE_H - 7;
    var label: [GFX_MAX_TITLE_LABEL]u8 = undefined;
    const n = build_window_title_label(slot_idx, &label);
    if (n == 0) return;

    if (!title_cache_valid_for_window(slot_idx, win, label[0..n])) {
        if (!refresh_title_cache(slot_idx, win, label[0..n])) return;
    }
    const entry = g_title_run_cache[slot_idx];
    if (entry.w <= 0 or entry.h <= 0 or entry.mask_len == 0) return;
    draw_glyph_mask(
        pen_x + @as(i32, entry.x0),
        base_y + @as(i32, entry.y0),
        entry.w,
        entry.h,
        @ptrCast(&entry.mask_data[0]),
        title_clip,
        0xFFFFFFFF,
    );
    if (pen_x >= cr.x - 4) return;
}

fn draw_window_buffer(win: window_slot_t, buf: buffer_slot_t, clip: c.gfx_rect_t) bool {
    const backbuffer = g_backbuffer_pixels orelse return false;
    // Use the permanently-cached mapping set at buffer allocation.
    const src_pixels = buf.mapped_pixels orelse {
        if (GFX_TRACE) {
            logMsg("[gfx-t] draw_window_buffer: mapped_pixels null!\n");
        }
        return false;
    };
    const buf_w: usize = @intCast(buf.width);
    const buf_h: usize = @intCast(buf.height);
    const cr = window_content_rect(win);
    // Some no-chrome overlay windows may intentionally leave pixels at zero.
    // When the caller opts in, treat those pixels as transparent passthrough
    // instead of compositing opaque black. Framebuffer format 1 is BGRX, the
    // byte layout of the clients' 0xAARRGGBB pixels; any other needs R<->B
    // swapped.
    blit.drawSurface(
        src_pixels[0 .. buf_w * buf_h],
        buf_w,
        buf_h,
        backbuffer[0 .. g_backbuffer_capacity_bytes / 4],
        @intCast(g_fb_info.framebuffer_stride),
        .{ .x = cr.x, .y = cr.y, .w = cr.w, .h = cr.h },
        .{ .x = clip.x, .y = clip.y, .w = clip.w, .h = clip.h },
        (g_fb_info.framebuffer_gop_pixel_format & 0xF) != 1,
        window_uses_zero_passthrough(win),
    );
    return true;
}

/// Paint every visible window that meets `region` into the backbuffer, bottom
/// to top, over the desktop colour -- leaving out window `skip_id` (0: none).
fn paint_scene(region: c.gfx_rect_t, skip_id: u32) void {
    fill_rect(region.x, region.y, region.w, region.h, 0x101820);

    var order: [GFX_MAX_WINDOWS]usize = undefined;
    var count: usize = 0;
    var i: usize = 0;
    while (i < g_windows.len) : (i += 1) {
        if (!g_windows[i].in_use) continue;
        order[count] = i;
        count += 1;
    }
    var a: usize = 0;
    while (a < count) : (a += 1) {
        var b: usize = a + 1;
        while (b < count) : (b += 1) {
            if (stacks_above(g_windows[order[a]], g_windows[order[b]])) {
                const t = order[a];
                order[a] = order[b];
                order[b] = t;
            }
        }
    }

    var k: usize = 0;
    while (k < count) : (k += 1) {
        const win = g_windows[order[k]];
        if (win.window_id == skip_id) continue;
        paint_window(win, region);
    }
}

/// Paint one window's content and chrome where it meets `region`.
fn paint_window(win: window_slot_t, region: c.gfx_rect_t) void {
    if (!window_shown(win)) return;
    var clip = region;
    const wr = rect_from_window(win);
    if (!rect_intersects(clip, wr)) return;
    const x0 = if (clip.x > wr.x) clip.x else wr.x;
    const y0 = if (clip.y > wr.y) clip.y else wr.y;
    const x1 = if (clip.x + clip.w < wr.x + wr.w) clip.x + clip.w else wr.x + wr.w;
    const y1 = if (clip.y + clip.h < wr.y + wr.h) clip.y + clip.h else wr.y + wr.h;
    if (x0 >= x1 or y0 >= y1) return;
    clip = .{ .x = x0, .y = y0, .w = x1 - x0, .h = y1 - y0 };

    // A chromed window that is not maximized has rounded corners: what lies
    // under its corner boxes is saved first and blended back over the
    // window once it is painted (blit.saveCorners / roundCorners). Nothing
    // between the two polls the event loop, so the backbuffer `bb` views
    // stays the one in place; the title text, whose font requests do poll
    // (and may meet a display mode change that replaces the backbuffer),
    // is drawn after the corners.
    const rounded = !window_has_no_chrome(win) and !win.is_maximized;
    var corners: blit.Corners = .{};
    const bb = if (rounded) backbuffer_view(clip) else null;
    const frame: blit.Rect = .{ .x = wr.x, .y = wr.y, .w = wr.w, .h = wr.h };
    if (bb) |v| blit.saveCorners(v.px, v.stride, frame, v.clip, &corners);

    var rendered = false;
    if (!window_has_no_content(win) and win.current_buffer_id != 0) {
        if (buffer_find_by_id(win.current_buffer_id)) |buf_idx| {
            const buf = g_buffers[buf_idx];
            rendered = draw_window_buffer(win, buf, clip);
        }
    }
    if (!window_has_no_content(win) and !rendered) {
        draw_window_placeholder(win, clip);
    }
    if (!window_has_no_chrome(win)) {
        const focused = g_focused_window_id == win.window_id;
        draw_window_chrome(win, clip, focused);
        if (bb) |v| blit.roundCorners(v.px, v.stride, frame, &corners, chrome_border_color(focused));
        if (GFX_TITLE_TEXT_ENABLED) draw_window_title_text(win, clip);
    }
}

/// The visible window carrying GFX_WINDOW_FLAG_SYSTEM_MODAL, if any (the flag
/// is granted to one window at a time, handle_set_window_flags).
fn modal_window_idx() ?usize {
    var i: usize = 0;
    while (i < g_windows.len) : (i += 1) {
        const win = g_windows[i];
        if (win.in_use and (win.flags & GFX_WINDOW_FLAG_SYSTEM_MODAL) != 0 and !window_is_invisible(win)) return i;
    }
    return null;
}

/// Bring the modal state in line with the windows after anything that can
/// change it: a flag change, a window going, its process ending. A window
/// becoming modal takes the focus and freezes the scene beneath it; when it
/// goes (hidden, flag cleared, destroyed, its process gone) the backdrop is
/// dropped and the focus returns to the window that had it before.
fn modal_sync() void {
    const current: u32 = if (modal_window_idx()) |i| g_windows[i].window_id else 0;
    if (current == g_modal_window_id) return;
    if (current != 0) {
        if (g_modal_window_id == 0) {
            g_modal_prev_focus_id = g_focused_window_id;
        }
        g_modal_window_id = current;
        // Nothing the pointer started before stays live: a press, drag or
        // resize in progress would keep reporting to the window beneath.
        g_drag_window_id = 0;
        g_resize_window_id = 0;
        g_chrome_press = false;
        g_pointer_left_state = .{};
        g_pointer_right_state = .{};
        backdrop_release();
        if (window_find_by_id(current)) |m| {
            raise_one(m);
            // The modal window itself, never a transient window of its, which
            // is neither painted nor hit while it is up.
            focus_window_exact(m);
        }
        logHex32("[gfx] system modal window ", current);
    } else {
        g_modal_window_id = 0;
        backdrop_release();
        const prev = g_modal_prev_focus_id;
        g_modal_prev_focus_id = 0;
        if (window_find_by_id(prev)) |p| {
            if (window_shown(g_windows[p]) and !window_does_not_activate(g_windows[p])) {
                focus_window(p);
            }
        }
        logMsg("[gfx] system modal lifted\n");
    }
    request_repaint_full();
}

fn backdrop_release() void {
    if (g_backdrop_buffer_id != 0) {
        _ = api().xfer_buffer_release.?(g_backdrop_buffer_id);
    }
    g_backdrop_failed = false;
    g_backdrop_buffer_id = 0;
    g_backdrop_pixels = null;
    g_backdrop_width = 0;
    g_backdrop_height = 0;
    g_backdrop_stride = 0;
}

/// Make the backdrop for the current geometry if there is none: paint the
/// scene without the modal window into the backbuffer, copy it out, blur and
/// shade it. It is not updated afterwards -- windows beneath a modal window
/// are not shown changing -- except that a display mode change makes it anew.
/// Without memory for it, compose_region falls back to a flat shade.
fn backdrop_ensure() void {
    if (!g_fb_info_valid or g_backbuffer_pixels == null) return;
    const w: u32 = @intCast(g_fb_info.framebuffer_width);
    const h: u32 = @intCast(g_fb_info.framebuffer_height);
    const stride: u32 = @intCast(g_fb_info.framebuffer_stride);
    const same_geometry = g_backdrop_width == w and g_backdrop_height == h and g_backdrop_stride == stride;
    if (same_geometry and (g_backdrop_pixels != null or g_backdrop_failed)) return;
    backdrop_release();
    const bytes: u32 = stride * h * 4;
    if (bytes == 0) return;
    const modal_id = g_modal_window_id;

    // Painting can dispatch other messages (the title font calls wait in a
    // nested poll), and one of them can lift the modal window or change the
    // display: paint first, and make no backdrop from a scene either changed
    // (compose_region then sees the change and repaints).
    paint_scene(.{ .x = 0, .y = 0, .w = @intCast(w), .h = @intCast(h) }, modal_id);
    if (g_modal_window_id != modal_id or !g_fb_info_valid or g_backbuffer_pixels == null or
        g_fb_info.framebuffer_width != w or g_fb_info.framebuffer_height != h or
        g_fb_info.framebuffer_stride != stride) return;

    g_backdrop_width = w;
    g_backdrop_height = h;
    g_backdrop_stride = stride;
    var buffer_id: u32 = 0;
    const raw = api().xfer_buffer_acquire.?(c.ND_BUFFER_KIND_XFER, bytes, &buffer_id);
    if (raw == null or buffer_id == 0) {
        g_backdrop_failed = true;
        logMsg("[gfx] system modal backdrop acquire failed\n");
        return;
    }
    g_backdrop_buffer_id = buffer_id;
    const dst: [*]u32 = @ptrCast(@alignCast(raw.?));
    g_backdrop_pixels = dst;
    const src = g_backbuffer_pixels.?;
    const total: usize = @as(usize, stride) * @as(usize, h);
    @memcpy(dst[0..total], src[0..total]);
    if (w <= BLUR_LINE_MAX and h <= BLUR_LINE_MAX) {
        var pass: usize = 0;
        while (pass < BLUR_PASSES) : (pass += 1) {
            blur_rows(dst, w, h, stride);
            blur_columns(dst, w, h, stride);
        }
    }
    shade(dst, w, h, stride);
}

/// Copy the backdrop over `region` of the backbuffer; false without one.
fn backdrop_copy(region: c.gfx_rect_t) bool {
    const bd = g_backdrop_pixels orelse return false;
    const bb = g_backbuffer_pixels orelse return false;
    var sx = region.x;
    var sy = region.y;
    var ex = region.x + region.w;
    var ey = region.y + region.h;
    if (sx < 0) sx = 0;
    if (sy < 0) sy = 0;
    if (ex > @as(i32, @intCast(g_backdrop_width))) ex = @intCast(g_backdrop_width);
    if (ey > @as(i32, @intCast(g_backdrop_height))) ey = @intCast(g_backdrop_height);
    if (sx >= ex or sy >= ey) return true;
    const stride: usize = g_backdrop_stride;
    const cols: usize = @intCast(ex - sx);
    var y = sy;
    while (y < ey) : (y += 1) {
        const off = @as(usize, @intCast(y)) * stride + @as(usize, @intCast(sx));
        @memcpy(bb[off .. off + cols], bd[off .. off + cols]);
    }
    return true;
}

/// One box-blur pass of radius BLUR_RADIUS along a line of `n` pixels, edges
/// replicated; channels are summed separately (the X/alpha byte is dropped).
fn blur_line(n: usize) void {
    const r = BLUR_RADIUS;
    const width: u32 = @intCast(2 * r + 1);
    var sr: u32 = 0;
    var sg: u32 = 0;
    var sb: u32 = 0;
    var k: usize = 0;
    while (k < 2 * r + 1) : (k += 1) {
        const idx = if (k < r) 0 else @min(k - r, n - 1);
        const p = g_blur_in[idx];
        sr += (p >> 16) & 0xFF;
        sg += (p >> 8) & 0xFF;
        sb += p & 0xFF;
    }
    var i: usize = 0;
    while (i < n) : (i += 1) {
        g_blur_out[i] = ((sr / width) << 16) | ((sg / width) << 8) | (sb / width);
        const add = g_blur_in[@min(i + r + 1, n - 1)];
        const sub = g_blur_in[if (i >= r) i - r else 0];
        sr = sr + ((add >> 16) & 0xFF) - ((sub >> 16) & 0xFF);
        sg = sg + ((add >> 8) & 0xFF) - ((sub >> 8) & 0xFF);
        sb = sb + (add & 0xFF) - (sub & 0xFF);
    }
}

fn blur_rows(px: [*]u32, w: u32, h: u32, stride: u32) void {
    var y: usize = 0;
    while (y < h) : (y += 1) {
        const row = px + y * @as(usize, stride);
        @memcpy(g_blur_in[0..w], row[0..w]);
        blur_line(w);
        @memcpy(row[0..w], g_blur_out[0..w]);
    }
}

fn blur_columns(px: [*]u32, w: u32, h: u32, stride: u32) void {
    var x: usize = 0;
    while (x < w) : (x += 1) {
        var y: usize = 0;
        while (y < h) : (y += 1) g_blur_in[y] = px[y * @as(usize, stride) + x];
        blur_line(h);
        y = 0;
        while (y < h) : (y += 1) px[y * @as(usize, stride) + x] = g_blur_out[y];
    }
}

fn shade(px: [*]u32, w: u32, h: u32, stride: u32) void {
    var y: usize = 0;
    while (y < h) : (y += 1) {
        const row = px + y * @as(usize, stride);
        var x: usize = 0;
        while (x < w) : (x += 1) {
            const p = row[x];
            const r = (((p >> 16) & 0xFF) * BACKDROP_SHADE) >> 8;
            const g = (((p >> 8) & 0xFF) * BACKDROP_SHADE) >> 8;
            const b = ((p & 0xFF) * BACKDROP_SHADE) >> 8;
            row[x] = (r << 16) | (g << 8) | b;
        }
    }
}

fn compose_region(region: c.gfx_rect_t) i32 {
    if (!g_fb_info_valid or g_fb_pixels == null or region.w <= 0 or region.h <= 0) return c.WASMOS_ERR_NONE;
    // The framebuffer belongs to the vt's text render whenever vt-0 is not the
    // visible slot; do not paint over it.  Window state still updates; a full
    // repaint is issued when vt-0 becomes visible again (VT_IPC_VIS_NOTIFY).
    if (!g_overlay_locked) return c.WASMOS_ERR_NONE;

    if (window_find_by_id(g_modal_window_id)) |m| {
        const modal_id = g_modal_window_id;
        backdrop_ensure();
        // Making the backdrop can dispatch other messages; if one lifted the
        // modal window, this pass composes a scene that is gone, and the lift
        // has asked for the full repaint that shows the new one.
        if (g_modal_window_id != modal_id or window_find_by_id(modal_id) != m) {
            request_repaint_full();
            return c.WASMOS_ERR_NONE;
        }
        if (!backdrop_copy(region)) fill_rect(region.x, region.y, region.w, region.h, 0x080C10);
        paint_window(g_windows[m], region);
    } else {
        paint_scene(region, 0);
    }

    if (g_overlay_locked) {
        draw_cursor_overlay(region);
    }

    const src = g_backbuffer_pixels orelse return c.WASMOS_ERR_NONE;
    const dst = g_fb_pixels.?;
    const stride: usize = @intCast(g_fb_info.framebuffer_stride);
    const max_x: i32 = @intCast(g_fb_info.framebuffer_width);
    const max_y: i32 = @intCast(g_fb_info.framebuffer_height);
    var sx = region.x;
    var sy = region.y;
    var ex = region.x + region.w;
    var ey = region.y + region.h;
    if (sx < 0) sx = 0;
    if (sy < 0) sy = 0;
    if (ex > max_x) ex = max_x;
    if (ey > max_y) ey = max_y;
    if (sx >= ex or sy >= ey) return c.WASMOS_ERR_NONE;

    const width_pixels: usize = @intCast(ex - sx);
    const col_off: usize = @intCast(sx);

    if (col_off == 0 and width_pixels == stride) {
        // Full-width region: entire rows are contiguous — single bulk copy.
        const off: usize = @as(usize, @intCast(sy)) * stride;
        const len: usize = @as(usize, @intCast(ey - sy)) * stride;
        @memcpy(dst[off .. off + len], src[off .. off + len]);
    } else {
        // Partial-width region: one @memcpy per row (still a bulk copy vs per-pixel).
        var y: i32 = sy;
        while (y < ey) : (y += 1) {
            const row_base: usize = @as(usize, @intCast(y)) * stride;
            const off = row_base + col_off;
            @memcpy(dst[off .. off + width_pixels], src[off .. off + width_pixels]);
        }
    }

    display_report(.{ .x = sx, .y = sy, .w = ex - sx, .h = ey - sy });
    return c.WASMOS_ERR_NONE;
}

fn compose_full() i32 {
    if (!g_fb_info_valid) return c.WASMOS_ERR_GFX_IO;
    return compose_region(.{
        .x = 0,
        .y = 0,
        .w = @intCast(g_fb_info.framebuffer_width),
        .h = @intCast(g_fb_info.framebuffer_height),
    });
}

// ---- spaces (docs/architecture/20-graphics-framebuffer-and-compositor.md, "Spaces") ----

/// Log the active space and the count (1-based, `[gfx] space <n> of <count>`,
/// which tests observe) and tell the shell: a GFX_EVENT_SPACES for each
/// ALL_SPACES window, to its owner. Called once after every change of either.
fn spaces_changed() void {
    var buf: [48]u8 = undefined;
    if (std.fmt.bufPrint(&buf, "[gfx] space {d} of {d}\n", .{ g_active_space + 1, g_space_count })) |line| {
        logMsg(line);
    } else |_| {}
    var i: usize = 0;
    while (i < g_windows.len) : (i += 1) {
        const win = g_windows[i];
        if (!win.in_use or (win.flags & GFX_WINDOW_FLAG_ALL_SPACES) == 0) continue;
        event_push(win.owner_endpoint, c.GFX_EVENT_SPACES, g_active_space, g_space_count, win.window_id);
    }
}

/// Insert an empty space at position `at`, renumbering the windows' spaces
/// and the active one (spaces.afterInsert).
fn space_insert(at: u32) void {
    var i: usize = 0;
    while (i < g_windows.len) : (i += 1) {
        if (g_windows[i].in_use) g_windows[i].space = spaces.afterInsert(g_windows[i].space, at);
    }
    g_active_space = spaces.afterInsert(g_active_space, at);
    g_space_count += 1;
}

/// Remove the space at `pos`, its windows moving to the space at `target`
/// (a position before the removal), and renumber (spaces.afterRemove). The
/// active space, if it was `pos`, becomes `target` -- without being shown:
/// the caller shows it.
fn space_remove(pos: u32, target: u32) void {
    var i: usize = 0;
    while (i < g_windows.len) : (i += 1) {
        if (g_windows[i].in_use) g_windows[i].space = spaces.afterRemove(g_windows[i].space, pos, target);
    }
    g_active_space = spaces.afterRemove(g_active_space, pos, target);
    g_space_count -= 1;
}

/// Make the space at `pos` the active one and show it. Nothing the pointer
/// started stays live (a press, drag or resize would go on reporting to a
/// window no longer shown), the topmost window of the space that may take the
/// focus takes it, and the shell hears of the change.
fn space_show(pos: u32) void {
    g_active_space = pos;
    g_drag_window_id = 0;
    g_resize_window_id = 0;
    g_chrome_press = false;
    g_pointer_left_state = .{};
    g_pointer_right_state = .{};
    focus_top_of_active_space();
    request_repaint_full();
    spaces_changed();
}

/// Focus the topmost window on the active space itself (not an ALL_SPACES
/// one) that may take the focus. A space without one keeps a focused window
/// that is still shown (the bar, the desktop) and otherwise blurs. A
/// system-modal window keeps the focus throughout.
fn focus_top_of_active_space() void {
    if (g_modal_window_id != 0) return;
    var best: ?usize = null;
    var i: usize = 0;
    while (i < g_windows.len) : (i += 1) {
        const win = g_windows[i];
        if (!window_shown(win) or (win.flags & GFX_WINDOW_FLAG_ALL_SPACES) != 0 or window_does_not_activate(win)) continue;
        if (best == null or stacks_above(win, g_windows[best.?])) best = i;
    }
    if (best) |b| {
        focus_window(b);
        return;
    }
    if (window_find_by_id(g_focused_window_id)) |f| {
        if (window_shown(g_windows[f])) return;
    }
    _ = blur_focused_window();
}

/// Window `idx` has just been given a fullscreen flag: remember its geometry,
/// give it a space of its own right after the one it is on, fit it, and show
/// that space.
fn fullscreen_enter(idx: usize) void {
    g_windows[idx].fs_restore_x = g_windows[idx].x;
    g_windows[idx].fs_restore_y = g_windows[idx].y;
    g_windows[idx].fs_restore_w = g_windows[idx].width;
    g_windows[idx].fs_restore_h = g_windows[idx].height;
    const at = g_windows[idx].space + 1;
    space_insert(at);
    g_windows[idx].space = at;
    raise_window(idx);
    fit_window(idx);
    space_show(at);
}

/// Window `idx` has just lost its fullscreen flag: give it back the geometry
/// it had, then end its space.
fn fullscreen_leave(idx: usize) void {
    const pos = g_windows[idx].space;
    var w = g_windows[idx].fs_restore_w;
    var h = g_windows[idx].fs_restore_h;
    if (w < GFX_WINDOW_MIN_DIM or h < GFX_WINDOW_MIN_DIM) {
        w = g_windows[idx].width;
        h = g_windows[idx].height;
    }
    resize_window_and_notify(idx, g_windows[idx].fs_restore_x, g_windows[idx].fs_restore_y, w, h);
    fit_window(idx);
    raise_window(idx);
    fullscreen_space_end(pos);
}

/// End the fullscreen space at `pos`, whose window left fullscreen or went:
/// the windows on it move to the nearest plain space before it (after it,
/// when there is none before), which is shown if `pos` was. With no other
/// plain space -- which a fullscreen window's space always has -- it simply
/// stays, as a plain space.
fn fullscreen_space_end(pos: u32) void {
    const target = spaces.nearestPlain(pos, g_space_count, SpaceKinds{}) orelse return;
    const was_active = g_active_space == pos;
    space_remove(pos, target);
    if (was_active) {
        space_show(g_active_space);
    } else {
        request_repaint_full();
        spaces_changed();
    }
}

/// Whether the requester holds system.control, asked of the request's
/// source endpoint: the capability the shell's requests take.
fn has_system_control(source: u32) bool {
    const has_cap = api().ipc_endpoint_has_cap orelse return false;
    return has_cap(source, c.WASMOS_CAP_SYSTEM_CONTROL) == 1;
}

fn fullscreen_window_count() u32 {
    var n: u32 = 0;
    var i: usize = 0;
    while (i < g_windows.len) : (i += 1) {
        if (g_windows[i].in_use and window_is_fullscreen(g_windows[i])) n += 1;
    }
    return n;
}

fn handle_space_info(msg: *const c.nd_ipc_message_t) void {
    reply_with_status(msg, c.WASMOS_ERR_NONE, g_active_space, g_space_count, 0);
}

fn handle_space_create(msg: *const c.nd_ipc_message_t) void {
    if (!has_system_control(msg.source)) {
        reply_with_status(msg, c.WASMOS_ERR_GFX_PERMISSION, 0, 0, 0);
        return;
    }
    if (g_space_count == std.math.maxInt(u32)) {
        reply_with_status(msg, c.WASMOS_ERR_GFX_BUSY, 0, 0, 0);
        return;
    }
    g_space_count += 1;
    spaces_changed();
    reply_with_status(msg, c.WASMOS_ERR_NONE, g_space_count - 1, g_space_count, 0);
}

fn handle_space_remove(msg: *const c.nd_ipc_message_t) void {
    if (!has_system_control(msg.source)) {
        reply_with_status(msg, c.WASMOS_ERR_GFX_PERMISSION, 0, 0, 0);
        return;
    }
    const pos: u32 = @bitCast(msg.arg0);
    // A fullscreen space ends with its window's flag, and the last plain
    // space is where everything else lives.
    if (pos >= g_space_count or space_fullscreen_window(pos) != null or
        g_space_count - fullscreen_window_count() <= 1)
    {
        reply_with_status(msg, c.WASMOS_ERR_GFX_INVALID, 0, 0, 0);
        return;
    }
    const was_active = g_active_space == pos;
    // Never onto a fullscreen space, whose window is alone on it; the plain
    // count above guarantees one.
    const target = spaces.nearestPlain(pos, g_space_count, SpaceKinds{}) orelse spaces.heir(pos);
    space_remove(pos, target);
    if (was_active) {
        space_show(g_active_space);
    } else {
        request_repaint_full();
        spaces_changed();
    }
    reply_with_status(msg, c.WASMOS_ERR_NONE, g_active_space, g_space_count, 0);
}

fn handle_space_switch(msg: *const c.nd_ipc_message_t) void {
    if (!has_system_control(msg.source)) {
        reply_with_status(msg, c.WASMOS_ERR_GFX_PERMISSION, 0, 0, 0);
        return;
    }
    const pos: u32 = @bitCast(msg.arg0);
    if (pos >= g_space_count) {
        reply_with_status(msg, c.WASMOS_ERR_GFX_INVALID, 0, 0, 0);
        return;
    }
    // A system-modal question is answered before anything else is looked at.
    if (g_modal_window_id != 0) {
        reply_with_status(msg, c.WASMOS_ERR_GFX_BUSY, 0, 0, 0);
        return;
    }
    if (pos != g_active_space) space_show(pos);
    reply_with_status(msg, c.WASMOS_ERR_NONE, g_active_space, g_space_count, 0);
}

/// Ctrl+Left / Ctrl+Right (extended, with Ctrl, down or up) switch to the
/// space before or after the active one, unless the focused window grabbed
/// them (GRAB_SPACE_KEYS) or a system-modal window is up -- then they are
/// keys like any other. Returns whether the key was taken here; both its
/// press and its release are -- the release even when Ctrl went up first --
/// so no window sees half of it.
fn take_space_key(scancode: u32, flags: u32) bool {
    if ((flags & 0x2) == 0 or (scancode != SCANCODE_LEFT and scancode != SCANCODE_RIGHT)) return false;
    if ((flags & 0x1) == 0 and g_space_key_down == scancode) {
        g_space_key_down = 0;
        return true;
    }
    if ((flags & 0x8) == 0) return false;
    if (g_modal_window_id != 0) return false;
    if (window_find_by_id(g_focused_window_id)) |f| {
        if ((g_windows[f].flags & GFX_WINDOW_FLAG_GRAB_SPACE_KEYS) != 0) return false;
    }
    if ((flags & 0x1) != 0) {
        g_space_key_down = scancode;
        const step: i32 = if (scancode == SCANCODE_LEFT) -1 else 1;
        if (spaces.neighbour(g_active_space, g_space_count, step)) |pos| space_show(pos);
    }
    return true;
}

fn validate_window_dims(width: u32, height: u32) bool {
    return width >= GFX_WINDOW_MIN_DIM and height >= GFX_WINDOW_MIN_DIM and
        width <= GFX_WINDOW_MAX_DIM and height <= GFX_WINDOW_MAX_DIM;
}

fn handle_create_window(msg: *const c.nd_ipc_message_t) void {
    const width = msg.arg0;
    const height = msg.arg1;
    if (!validate_window_dims(width, height)) {
        reply_with_status(msg, c.WASMOS_ERR_GFX_INVALID, 0, 0, 0);
        return;
    }
    const slot_idx = window_alloc(msg.source, width, height) orelse {
        reply_with_status(msg, c.WASMOS_ERR_GFX_BUSY, 0, 0, 0);
        return;
    };
    const win = g_windows[slot_idx];
    reply_with_status(msg, c.WASMOS_ERR_NONE, win.window_id, win.width, win.height);
}

fn handle_destroy_window(msg: *const c.nd_ipc_message_t) void {
    const window_id = msg.arg0;
    if (window_id == 0) {
        reply_with_status(msg, c.WASMOS_ERR_GFX_INVALID, 0, 0, 0);
        return;
    }
    const slot_idx = window_find_by_id(window_id) orelse {
        reply_with_status(msg, c.WASMOS_ERR_GFX_INVALID, 0, 0, 0);
        return;
    };
    if (!same_owner(g_windows[slot_idx].owner_endpoint, msg.source)) {
        if (!g_window_owner_deny_logged) {
            g_window_owner_deny_logged = true;
            logMsg("[test] gfx window owner deny ok\n");
        }
        reply_with_status(msg, c.WASMOS_ERR_GFX_PERMISSION, 0, 0, 0);
        return;
    }
    // A modal window going is lifted first (the focus returns to the window
    // that had it), so the handoff below is not refused on its behalf.
    g_windows[slot_idx].flags &= ~GFX_WINDOW_FLAG_SYSTEM_MODAL;
    modal_sync();
    if (g_focused_window_id == window_id) {
        focus_parent_or_blur(slot_idx);
        if (g_focused_window_id == window_id) g_focused_window_id = 0;
    }
    const fs_space: ?u32 = if (window_is_fullscreen(g_windows[slot_idx])) g_windows[slot_idx].space else null;
    const old_strip = reserved_top_strip();
    // Its queued events go with it, so an endpoint whose windows are gone
    // holds no client slot (event_queue.zig) for events nobody will act on.
    event_drop_for_window(g_windows[slot_idx].owner_endpoint, window_id);
    g_windows[slot_idx] = .{};
    // A fullscreen window takes its space along.
    if (fs_space) |pos| fullscreen_space_end(pos);
    refit_if_strip_moved(old_strip);
    sync_console_mode_for_windows();
    request_repaint_full();
    reply_with_status(msg, c.WASMOS_ERR_NONE, 0, 0, 0);
}

fn handle_resize_window(msg: *const c.nd_ipc_message_t) void {
    const window_id = msg.arg0;
    const width = msg.arg1;
    const height = msg.arg2;
    if (window_id == 0 or !validate_window_dims(width, height)) {
        reply_with_status(msg, c.WASMOS_ERR_GFX_INVALID, 0, 0, 0);
        return;
    }
    const slot_idx = window_find_by_id(window_id) orelse {
        reply_with_status(msg, c.WASMOS_ERR_GFX_INVALID, 0, 0, 0);
        return;
    };
    if (!same_owner(g_windows[slot_idx].owner_endpoint, msg.source)) {
        if (!g_window_owner_deny_logged) {
            g_window_owner_deny_logged = true;
            logMsg("[test] gfx window owner deny ok\n");
        }
        reply_with_status(msg, c.WASMOS_ERR_GFX_PERMISSION, 0, 0, 0);
        return;
    }
    g_windows[slot_idx].is_maximized = false;
    const old_strip = reserved_top_strip();
    resize_window_and_notify(slot_idx, g_windows[slot_idx].x, g_windows[slot_idx].y, width, height);
    refit_if_strip_moved(old_strip);
    reply_with_status(msg, c.WASMOS_ERR_NONE, width, height, 0);
}

// Reply the constraints a surface for `window_id` must satisfy, allocating
// nothing. The client acquires a transfer buffer of at least `byte_size`,
// borrows it here, and names it with GFX_IPC_ATTACH_SURFACE.
//
// A resize bumps the window generation, so the spec a client holds is only
// valid for the extent it was read at: the answer to a resize is a new surface
// at the new spec, never a mutation of the borrowed one.
fn handle_get_surface_spec(msg: *const c.nd_ipc_message_t) void {
    const window_id = msg.arg0;
    const window_idx = window_find_by_id(window_id) orelse {
        reply_with_status(msg, c.WASMOS_ERR_GFX_INVALID, 0, 0, 0);
        return;
    };
    if (!same_owner(g_windows[window_idx].owner_endpoint, msg.source)) {
        reply_with_status(msg, c.WASMOS_ERR_GFX_PERMISSION, 0, 0, 0);
        return;
    }
    if (window_has_no_content(g_windows[window_idx])) {
        reply_with_status(msg, c.WASMOS_ERR_GFX_UNSUPPORTED, 0, 0, 0);
        return;
    }
    const width = g_windows[window_idx].width;
    const height = g_windows[window_idx].height;
    const stride_u64 = @as(u64, width) * 4;
    const bytes_u64 = stride_u64 * @as(u64, height);
    if (stride_u64 == 0 or bytes_u64 == 0 or bytes_u64 > 0xFFFF_FFFF) {
        reply_with_status(msg, c.WASMOS_ERR_GFX_INVALID, 0, 0, 0);
        return;
    }
    reply_with_status(msg, c.WASMOS_ERR_NONE, @intCast(stride_u64), @intCast(bytes_u64), (width << 16) | height);
}

// Register a surface the CLIENT owns and has borrowed to this service. Both ids
// are required: xfer_buffer_borrow returns borrow_id to the owner, so this side
// can derive neither, and the mapping call validates that the pair names one
// live grant rather than a borrow of an unrelated object.
//
// The mapping is taken once here and held until GFX_IPC_DETACH_SURFACE, which
// matches what the allocate-side path does and keeps a map/unmap off every
// composite. The cost is one of this service's borrowed mappings per attached
// surface, and the kernel caps those per service (ND_BORROW_PER_OWNER_MAX, 64):
// a client that attaches surfaces without detaching them therefore starves
// every other client's windows, not just its own -- which is what makes DETACH
// part of the contract rather than an optimisation.
fn handle_attach_surface(msg: *const c.nd_ipc_message_t) void {
    const window_id = msg.arg0;
    const buffer_id = msg.arg1;
    const borrow_id = msg.arg2;
    if (window_id == 0 or buffer_id == 0 or borrow_id == 0) {
        reply_with_status(msg, c.WASMOS_ERR_GFX_INVALID, 0, 0, 0);
        return;
    }
    const window_idx = window_find_by_id(window_id) orelse {
        reply_with_status(msg, c.WASMOS_ERR_GFX_INVALID, 0, 0, 0);
        return;
    };
    if (!same_owner(g_windows[window_idx].owner_endpoint, msg.source)) {
        reply_with_status(msg, c.WASMOS_ERR_GFX_PERMISSION, 0, 0, 0);
        return;
    }
    if (buffer_find_by_id(buffer_id) != null) {
        reply_with_status(msg, c.WASMOS_ERR_GFX_INVALID, 0, 0, 0);
        return;
    }
    if (window_has_no_content(g_windows[window_idx])) {
        reply_with_status(msg, c.WASMOS_ERR_GFX_UNSUPPORTED, 0, 0, 0);
        return;
    }

    var slot_idx: ?usize = null;
    var i: usize = 0;
    while (i < g_buffers.len) : (i += 1) {
        if (!g_buffers[i].in_use) {
            slot_idx = i;
            break;
        }
    }
    const idx = slot_idx orelse {
        reply_with_status(msg, c.WASMOS_ERR_GFX_BUSY, 0, 0, 0);
        return;
    };

    const width = g_windows[window_idx].width;
    const height = g_windows[window_idx].height;
    const stride_u64 = @as(u64, width) * 4;
    const ptr_raw = api().xfer_buffer_map_borrowed.?(c.ND_BUFFER_KIND_XFER, buffer_id, borrow_id) orelse {
        reply_with_status(msg, c.WASMOS_ERR_GFX_IO, 0, 0, 0);
        return;
    };
    // Every composite reads stride x height bytes of the surface, in ring 0:
    // a buffer that does not hold them is refused here, never read past.
    if (@as(u64, api().xfer_buffer_borrowed_size.?(borrow_id)) < stride_u64 * @as(u64, height)) {
        _ = api().xfer_buffer_unmap_borrowed.?(borrow_id);
        reply_with_status(msg, c.WASMOS_ERR_GFX_INVALID, 0, 0, 0);
        return;
    }

    g_buffers[idx] = .{
        .in_use = true,
        .owner_endpoint = msg.source,
        .buffer_id = buffer_id,
        .borrow_id = borrow_id,
        .width = width,
        .height = height,
        .stride_bytes = @intCast(stride_u64),
        .state = .allocated,
        .bound_window_id = window_id,
        .bound_window_generation = g_windows[window_idx].generation,
        .mapped_pixels = @ptrCast(@alignCast(ptr_raw)),
    };
    reply_with_status(msg, c.WASMOS_ERR_NONE, buffer_id, @intCast(stride_u64), 0);
}

// Withdraw a surface the client lent. The client must land this BEFORE
// releasing the buffer: there is no unborrow notification, so a release while
// this mapping is live leaves a stale pointer that the next composite would
// read (wasmos_native_driver.h).
fn handle_detach_surface(msg: *const c.nd_ipc_message_t) void {
    const buffer_id = msg.arg1;
    if (buffer_id == 0) {
        reply_with_status(msg, c.WASMOS_ERR_GFX_INVALID, 0, 0, 0);
        return;
    }
    const buf_idx = buffer_find_by_id(buffer_id) orelse {
        reply_with_status(msg, c.WASMOS_ERR_GFX_INVALID, 0, 0, 0);
        return;
    };
    if (!same_owner(g_buffers[buf_idx].owner_endpoint, msg.source)) {
        reply_with_status(msg, c.WASMOS_ERR_GFX_PERMISSION, 0, 0, 0);
        return;
    }
    if (g_buffers[buf_idx].borrow_id == 0) {
        // An allocated buffer is not a lent surface; it goes through
        // GFX_IPC_RELEASE_SHARED_BUFFER.
        reply_with_status(msg, c.WASMOS_ERR_GFX_INVALID, 0, 0, 0);
        return;
    }
    if (window_buffer_in_use(buffer_id)) {
        reply_with_status(msg, c.WASMOS_ERR_GFX_BUSY, 0, 0, 0);
        return;
    }

    const changed = detach_buffer_from_windows(buffer_id);
    _ = api().xfer_buffer_unmap_borrowed.?(g_buffers[buf_idx].borrow_id);
    g_buffers[buf_idx] = .{};
    if (changed) {
        request_repaint_full();
    }
    reply_with_status(msg, c.WASMOS_ERR_NONE, 0, 0, 0);
}

fn handle_present_window(msg: *const c.nd_ipc_message_t) void {
    const window_id = msg.arg0;
    const buffer_id = msg.arg1;
    const damage_count = msg.arg2;
    const damage_offset = msg.arg3;

    if (window_id == 0 or buffer_id == 0) {
        reply_with_status(msg, c.WASMOS_ERR_GFX_INVALID, 0, 0, 0);
        return;
    }

    const window_idx = window_find_by_id(window_id) orelse {
        reply_with_status(msg, c.WASMOS_ERR_GFX_INVALID, 0, 0, 0);
        return;
    };
    if (!same_owner(g_windows[window_idx].owner_endpoint, msg.source)) {
        if (!g_window_owner_deny_logged) {
            g_window_owner_deny_logged = true;
            logMsg("[test] gfx window owner deny ok\n");
        }
        reply_with_status(msg, c.WASMOS_ERR_GFX_PERMISSION, 0, 0, 0);
        return;
    }

    const buf_idx = buffer_find_by_id(buffer_id) orelse {
        reply_with_status(msg, c.WASMOS_ERR_GFX_INVALID, 0, 0, 0);
        return;
    };
    const buf = g_buffers[buf_idx];
    if (!same_owner(buf.owner_endpoint, msg.source)) {
        if (!g_buffer_owner_deny_logged) {
            g_buffer_owner_deny_logged = true;
            logMsg("[test] gfx buffer owner deny ok\n");
        }
        reply_with_status(msg, c.WASMOS_ERR_GFX_PERMISSION, 0, 0, 0);
        return;
    }

    if (buf.width < g_windows[window_idx].width or buf.height < g_windows[window_idx].height) {
        reply_with_status(msg, c.WASMOS_ERR_GFX_INVALID, 0, 0, 0);
        return;
    }

    if (buf.bound_window_id != 0) {
        if (buf.bound_window_id != window_id or
            buf.bound_window_generation != g_windows[window_idx].generation)
        {
            reply_with_status(msg, c.WASMOS_ERR_GFX_INVALID, 0, 0, 0);
            return;
        }
    }

    if (buf.state == .acquired and g_windows[window_idx].current_buffer_id != buffer_id) {
        reply_with_status(msg, c.WASMOS_ERR_GFX_BUSY, 0, 0, 0);
        return;
    }

    if (window_has_no_content(g_windows[window_idx])) {
        reply_with_status(msg, c.WASMOS_ERR_GFX_UNSUPPORTED, 0, 0, 0);
        return;
    }

    const was_no_buffer = g_windows[window_idx].current_buffer_id == 0;
    // The buffer this one replaces is no longer read; it may be presented
    // again (a client flipping between two surfaces) or detached.
    const previous_id = g_windows[window_idx].current_buffer_id;
    if (previous_id != 0 and previous_id != buffer_id) {
        if (buffer_find_by_id(previous_id)) |prev_idx| g_buffers[prev_idx].state = .allocated;
    }
    g_windows[window_idx].current_buffer_id = buffer_id;
    g_buffers[buf_idx].state = .acquired;
    g_buffers[buf_idx].bound_window_id = window_id;
    g_buffers[buf_idx].bound_window_generation = g_windows[window_idx].generation;
    if (GFX_TRACE) {
        if (g_overlay_locked) logMsg("[gfx-t] present win ok locked\n") else logMsg("[gfx-t] present win ok UNLOCKED\n");
    }
    // Only auto-focus on first present (no prior buffer).  Subsequent presents
    // from dirty render cycles must not steal focus from an open popup window.
    // A BOTTOM window (the desktop) is focused only by a click or on request:
    // one coming up must not take the focus from the windows above it.
    if (was_no_buffer and window_shown(g_windows[window_idx]) and
        !window_does_not_activate(g_windows[window_idx]) and !window_is_bottom(g_windows[window_idx]))
    {
        focus_window(window_idx);
    }
    sync_console_mode_for_windows();

    if (damage_count == 0 or damage_count > GFX_MAX_DAMAGE_RECTS) {
        request_repaint_full();
        if (GFX_TRACE) {
            logMsg("[gfx-t] present-reply OK\n");
        }
        reply_with_status(msg, c.WASMOS_ERR_NONE, 0, 0, 0);
        return;
    }

    // The damage list rides in the surface the client already lent, at
    // `damage_offset` bytes from its start, so it needs no buffer, borrow or
    // mapping of its own -- this side already holds the surface mapped. An
    // offset that would run the list past the surface degrades to a full
    // repaint rather than reading out of bounds.
    // TODO(#560): clients place the list just past the pixels, so this bound
    // (the pixels alone) makes every damaged present a full repaint.
    const dmg_bytes = @as(u64, damage_count) * @sizeOf(c.gfx_rect_t);
    const surface_bytes = @as(u64, buf.stride_bytes) * @as(u64, buf.height);
    if (buf.mapped_pixels == null or damage_offset <= 0 or
        @as(u64, @intCast(damage_offset)) + dmg_bytes > surface_bytes)
    {
        request_repaint_full();
        reply_with_status(msg, c.WASMOS_ERR_NONE, 0, 0, 0);
        return;
    }
    const surface_base: [*]const u8 = @ptrCast(buf.mapped_pixels.?);
    const dmg_rects: [*]const c.gfx_rect_t =
        @ptrCast(@alignCast(surface_base + @as(usize, @intCast(damage_offset))));

    var i: u32 = 0;
    while (i < damage_count) : (i += 1) {
        const r = dmg_rects[@intCast(i)];
        if (r.w <= 0 or r.h <= 0 or r.x < 0 or r.y < 0) {
            request_repaint_full();
            reply_with_status(msg, c.WASMOS_ERR_NONE, 0, 0, 0);
            return;
        }
        const rw: u32 = @intCast(r.w);
        const rh: u32 = @intCast(r.h);
        const rx: u32 = @intCast(r.x);
        const ry: u32 = @intCast(r.y);
        if (rx >= g_windows[window_idx].width or ry >= g_windows[window_idx].height or
            rw > (g_windows[window_idx].width - rx) or rh > (g_windows[window_idx].height - ry))
        {
            request_repaint_full();
            reply_with_status(msg, c.WASMOS_ERR_NONE, 0, 0, 0);
            return;
        }

        const cr = window_content_rect(g_windows[window_idx]);
        const screen_rect = c.gfx_rect_t{
            .x = cr.x + r.x,
            .y = cr.y + r.y,
            .w = r.w,
            .h = r.h,
        };
        request_repaint_rect(screen_rect);
    }

    if (!g_damage_marker_logged) {
        g_damage_marker_logged = true;
        logMsg("[test] gfx damage present path ok\n");
    }
    reply_with_status(msg, c.WASMOS_ERR_NONE, 0, 0, 0);
}

fn handle_set_display_mode(msg: *const c.nd_ipc_message_t) void {
    if (g_fb_endpoint == IPC_ENDPOINT_NONE) {
        reply_with_status(msg, c.WASMOS_ERR_GFX_IO, 0, 0, 0);
        return;
    }
    const width = msg.arg0;
    const height = msg.arg1;
    if (width == 0 or height == 0) {
        reply_with_status(msg, c.WASMOS_ERR_GFX_INVALID, 0, 0, 0);
        return;
    }

    var caps_reply: c.nd_ipc_message_t = undefined;
    const caps_req_id: u32 = GFX_REQUEST_BASE + GFX_FIXED_REQ_OFFSET + 11;
    if (ipc_call(g_fb_endpoint, caps_req_id, c.FBTEXT_IPC_QUERY_CAPS_REQ, 0, 0, 0, 0, &caps_reply) != 0 or
        caps_reply.type != c.FBTEXT_IPC_RESP)
    {
        reply_with_status(msg, c.WASMOS_ERR_GFX_IO, 0, 0, 0);
        return;
    }
    if ((caps_reply.arg0 & c.FBTEXT_CAP_SET_RESOLUTION) == 0) {
        reply_with_status(msg, c.WASMOS_ERR_GFX_UNSUPPORTED, 0, 0, 0);
        return;
    }

    var mode_reply: c.nd_ipc_message_t = undefined;
    const mode_req_id: u32 = GFX_REQUEST_BASE + GFX_FIXED_REQ_OFFSET + 12;
    if (ipc_call(g_fb_endpoint, mode_req_id, c.FBTEXT_IPC_SET_RESOLUTION_REQ, width, height, 0, 0, &mode_reply) != 0) {
        reply_with_status(msg, c.WASMOS_ERR_GFX_IO, 0, 0, 0);
        return;
    }
    if (mode_reply.type != c.FBTEXT_IPC_RESP) {
        const fb_status: i32 = @bitCast(mode_reply.arg0);
        if (fb_status == c.WASMOS_ERR_GFX_UNSUPPORTED or fb_status == -3) {
            reply_with_status(msg, c.WASMOS_ERR_GFX_UNSUPPORTED, 0, 0, 0);
            return;
        }
        reply_with_status(msg, c.WASMOS_ERR_GFX_INVALID, 0, 0, 0);
        return;
    }

    const refresh_rc = refresh_framebuffer_mapping();
    if (refresh_rc != c.WASMOS_ERR_NONE) {
        reply_with_status(msg, refresh_rc, 0, 0, 0);
        return;
    }
    const fb_bytes_u64: u64 = @as(u64, g_fb_info.framebuffer_stride) * @as(u64, g_fb_info.framebuffer_height) * 4;
    if (fb_bytes_u64 == 0 or fb_bytes_u64 > 0xFFFF_FFFF or
        ensure_backbuffer_capacity(@intCast(fb_bytes_u64)) != c.WASMOS_ERR_NONE)
    {
        reply_with_status(msg, c.WASMOS_ERR_GFX_IO, 0, 0, 0);
        return;
    }
    request_repaint_full();
    reply_with_status(msg, c.WASMOS_ERR_NONE, g_fb_info.framebuffer_width, g_fb_info.framebuffer_height, g_fb_info.framebuffer_stride);
}

fn handle_list_windows(msg: *const c.nd_ipc_message_t) void {
    const idx_req: usize = @intCast(if (msg.arg0 >= 0) @as(u32, @intCast(msg.arg0)) else 0);
    var count: usize = 0;
    var k: usize = 0;
    while (k < g_windows.len) : (k += 1) {
        if (!g_windows[k].in_use) continue;
        if ((g_windows[k].flags & GFX_WINDOW_FLAG_NO_TASK_LIST) != 0) continue;
        if (count == idx_req) {
            var total: usize = count + 1;
            var m: usize = k + 1;
            while (m < g_windows.len) : (m += 1) {
                if (g_windows[m].in_use and
                    (g_windows[m].flags & GFX_WINDOW_FLAG_NO_TASK_LIST) == 0) total += 1;
            }
            reply_with_status(msg, c.WASMOS_ERR_NONE, @intCast(g_windows[k].window_id), @intCast(g_windows[k].owner_endpoint), @intCast(total));
            return;
        }
        count += 1;
    }
    reply_with_status(msg, c.WASMOS_ERR_NONE, 0, 0, @intCast(count));
}

fn handle_focus_window(msg: *const c.nd_ipc_message_t) void {
    const window_id: u32 = @intCast(if (msg.arg0 > 0) @as(u32, @intCast(msg.arg0)) else 0);
    const slot_idx = window_find_by_id(window_id) orelse {
        reply_with_status(msg, c.WASMOS_ERR_GFX_INVALID, 0, 0, 0);
        return;
    };
    // A system-modal window holds the focus until it goes.
    if (g_modal_window_id != 0 and window_id != g_modal_window_id) {
        reply_with_status(msg, c.WASMOS_ERR_GFX_BUSY, 0, 0, 0);
        return;
    }
    // A window on another space is gone to: its space is shown (a task
    // list's entry for it, like the workbench's Windows menu). Switching
    // spaces is the shell's or the window owner's to ask for: anyone else is
    // refused, as GFX_IPC_SPACE_SWITCH would refuse them. An ALL_SPACES window
    // has no space to go to; a fullscreen space without the bar keeps it
    // hidden.
    const elsewhere = !window_on_active_space(g_windows[slot_idx]) and
        (g_windows[slot_idx].flags & GFX_WINDOW_FLAG_ALL_SPACES) == 0;
    if (elsewhere and !same_owner(g_windows[slot_idx].owner_endpoint, msg.source) and
        !has_system_control(msg.source))
    {
        reply_with_status(msg, c.WASMOS_ERR_GFX_PERMISSION, 0, 0, 0);
        return;
    }
    if (!window_is_topmost(g_windows[slot_idx])) {
        raise_window(slot_idx);
    }
    if (elsewhere) space_show(g_windows[slot_idx].space);
    focus_window(slot_idx);
    request_repaint_full();
    reply_with_status(msg, c.WASMOS_ERR_NONE, 0, 0, 0);
}

fn handle_set_window_flags(msg: *const c.nd_ipc_message_t) void {
    const window_id: u32 = @intCast(if (msg.arg0 > 0) @as(u32, @intCast(msg.arg0)) else 0);
    const flags: u32 = @bitCast(msg.arg1);
    const slot_idx = window_find_by_id(window_id) orelse {
        reply_with_status(msg, c.WASMOS_ERR_GFX_INVALID, 0, 0, 0);
        return;
    };
    if (!same_owner(g_windows[slot_idx].owner_endpoint, msg.source)) {
        reply_with_status(msg, c.WASMOS_ERR_GFX_PERMISSION, 0, 0, 0);
        return;
    }
    // The bottom layer is the opposite of the top one, and a system-modal
    // window is raised above everything.
    if ((flags & GFX_WINDOW_FLAG_BOTTOM) != 0 and (flags & (GFX_WINDOW_FLAG_TOPMOST | GFX_WINDOW_FLAG_SYSTEM_MODAL)) != 0) {
        reply_with_status(msg, c.WASMOS_ERR_GFX_INVALID, 0, 0, 0);
        return;
    }
    // A fullscreen window has a space of its own: it is in no layer, not on
    // every space, and not the system's question; and it has one variant.
    const fullscreen = flags & GFX_WINDOW_FLAGS_FULLSCREEN;
    if (fullscreen == GFX_WINDOW_FLAGS_FULLSCREEN or
        (fullscreen != 0 and (flags & (GFX_WINDOW_FLAG_TOPMOST | GFX_WINDOW_FLAG_BOTTOM |
            GFX_WINDOW_FLAG_SYSTEM_MODAL | GFX_WINDOW_FLAG_ALL_SPACES)) != 0))
    {
        reply_with_status(msg, c.WASMOS_ERR_GFX_INVALID, 0, 0, 0);
        return;
    }
    // Being on every space and keeping a strip of the screen arrange the
    // whole screen, which is the shell's to do.
    const shell_flags: u32 = GFX_WINDOW_FLAG_ALL_SPACES | GFX_WINDOW_FLAG_RESERVE_TOP;
    if ((flags & shell_flags & ~g_windows[slot_idx].flags) != 0 and !has_system_control(msg.source)) {
        reply_with_status(msg, c.WASMOS_ERR_GFX_PERMISSION, 0, 0, 0);
        return;
    }
    if ((flags & GFX_WINDOW_FLAG_SYSTEM_MODAL) != 0 and (g_windows[slot_idx].flags & GFX_WINDOW_FLAG_SYSTEM_MODAL) == 0) {
        // Taking every input and blanking the screen is the system's to do:
        // only a holder of system.control may, and one window at a time.
        if (!has_system_control(msg.source)) {
            reply_with_status(msg, c.WASMOS_ERR_GFX_PERMISSION, 0, 0, 0);
            return;
        }
        var i: usize = 0;
        while (i < g_windows.len) : (i += 1) {
            if (i != slot_idx and g_windows[i].in_use and (g_windows[i].flags & GFX_WINDOW_FLAG_SYSTEM_MODAL) != 0) {
                reply_with_status(msg, c.WASMOS_ERR_GFX_BUSY, 0, 0, 0);
                return;
            }
        }
    }
    const old_no_content = window_has_no_content(g_windows[slot_idx]);
    const old_flags = g_windows[slot_idx].flags;
    const old_fullscreen = old_flags & GFX_WINDOW_FLAGS_FULLSCREEN;
    const old_strip = reserved_top_strip();
    g_windows[slot_idx].flags = flags;
    // A modal window that hides or drops the flag is lifted before the focus
    // moves below, so the handoff is not refused on its behalf.
    modal_sync();
    if (old_fullscreen == 0 and fullscreen != 0) {
        fullscreen_enter(slot_idx);
    } else if (old_fullscreen != 0 and fullscreen == 0) {
        fullscreen_leave(slot_idx);
    } else {
        fit_window(slot_idx);
    }
    // A window leaving every space stays on the one shown.
    if ((old_flags & GFX_WINDOW_FLAG_ALL_SPACES) != 0 and (flags & GFX_WINDOW_FLAG_ALL_SPACES) == 0) {
        g_windows[slot_idx].space = g_active_space;
    }
    refit_if_strip_moved(old_strip);
    if (window_is_topmost(g_windows[slot_idx])) {
        g_windows[slot_idx].z = GFX_WINDOW_Z_SYSTEM;
    } else if (window_is_bottom(g_windows[slot_idx])) {
        g_windows[slot_idx].z = GFX_WINDOW_Z_DESKTOP;
    } else if (g_windows[slot_idx].z == GFX_WINDOW_Z_SYSTEM or g_windows[slot_idx].z == GFX_WINDOW_Z_DESKTOP) {
        // Out of a layer: stacked like a window just raised.
        raise_window(slot_idx);
    }
    if ((flags & GFX_WINDOW_FLAG_INVISIBLE) != 0 and g_focused_window_id == window_id) {
        focus_parent_or_blur(slot_idx);
    }
    if ((flags & GFX_WINDOW_FLAG_NO_ACTIVATE) != 0 and g_focused_window_id == window_id) {
        _ = blur_focused_window();
    }
    if (!old_no_content and window_has_no_content(g_windows[slot_idx]) and g_windows[slot_idx].current_buffer_id != 0) {
        g_windows[slot_idx].current_buffer_id = 0;
        sync_console_mode_for_windows();
    }
    modal_sync();
    request_repaint_full();
    reply_with_status(msg, c.WASMOS_ERR_NONE, 0, 0, 0);
}

fn handle_get_display_info(msg: *const c.nd_ipc_message_t) void {
    if (!g_fb_info_valid) {
        reply_with_status(msg, c.WASMOS_ERR_GFX_IO, 0, 0, 0);
        return;
    }
    reply_with_status(msg, c.WASMOS_ERR_NONE, @intCast(g_fb_info.framebuffer_width), @intCast(g_fb_info.framebuffer_height), 0);
}

/// GFX_IPC_SET_WINDOW_PARENT: the caller's window arg0 becomes transient for
/// window arg1 (0 clears): centred over it now, kept above it, and taking its
/// focus while visible. The parent may belong to another process -- that is
/// the point, a dialog for someone else's window -- so it is only looked up,
/// never changed. A window cannot be its own ancestor.
fn handle_set_window_parent(msg: *const c.nd_ipc_message_t) void {
    const window_id: u32 = @bitCast(msg.arg0);
    const parent_id: u32 = @bitCast(msg.arg1);
    const slot_idx = window_find_by_id(window_id) orelse {
        reply_with_status(msg, c.WASMOS_ERR_GFX_INVALID, 0, 0, 0);
        return;
    };
    if (!same_owner(g_windows[slot_idx].owner_endpoint, msg.source)) {
        reply_with_status(msg, c.WASMOS_ERR_GFX_PERMISSION, 0, 0, 0);
        return;
    }
    if (parent_id == 0) {
        g_windows[slot_idx].parent_window_id = 0;
        reply_with_status(msg, c.WASMOS_ERR_NONE, 0, 0, 0);
        return;
    }
    const parent_idx = window_find_by_id(parent_id) orelse {
        reply_with_status(msg, c.WASMOS_ERR_GFX_INVALID, 0, 0, 0);
        return;
    };
    // A transient window takes the parent's focus, and with it the keys
    // typed into the parent: another process's window takes one only with
    // its owner's leave.
    const grantee = g_windows[parent_idx].transient_grantee;
    if (!same_owner(g_windows[parent_idx].owner_endpoint, msg.source) and
        !(grantee != IPC_ENDPOINT_NONE and same_owner(grantee, msg.source)))
    {
        reply_with_status(msg, c.WASMOS_ERR_GFX_PERMISSION, 0, 0, 0);
        return;
    }
    var up: u32 = parent_id;
    var depth: usize = 0;
    while (up != 0 and depth < g_windows.len) : (depth += 1) {
        if (up == window_id) {
            reply_with_status(msg, c.WASMOS_ERR_GFX_INVALID, 0, 0, 0);
            return;
        }
        const idx = window_find_by_id(up) orelse break;
        up = g_windows[idx].parent_window_id;
    }
    g_windows[slot_idx].parent_window_id = parent_id;
    const p = g_windows[parent_idx];
    const w = g_windows[slot_idx];
    const x = p.x + @divTrunc(@as(i32, @intCast(p.width)) - @as(i32, @intCast(w.width)), 2);
    const y = p.y + @divTrunc(@as(i32, @intCast(p.height)) - @as(i32, @intCast(w.height)), 2);
    resize_window_and_notify(slot_idx, @max(x, 0), @max(y, 0), w.width, w.height);
    if (!window_is_topmost(g_windows[slot_idx]) and g_windows[slot_idx].z <= p.z) raise_one(slot_idx);
    request_repaint_full();
    reply_with_status(msg, c.WASMOS_ERR_NONE, 0, 0, 0);
}

/// GFX_IPC_ALLOW_TRANSIENT: the owner of window arg0 lets the process of
/// endpoint arg1 make its windows transient for it (0 withdraws).
fn handle_allow_transient(msg: *const c.nd_ipc_message_t) void {
    const window_id: u32 = @bitCast(msg.arg0);
    const slot_idx = window_find_by_id(window_id) orelse {
        reply_with_status(msg, c.WASMOS_ERR_GFX_INVALID, 0, 0, 0);
        return;
    };
    if (!same_owner(g_windows[slot_idx].owner_endpoint, msg.source)) {
        reply_with_status(msg, c.WASMOS_ERR_GFX_PERMISSION, 0, 0, 0);
        return;
    }
    g_windows[slot_idx].transient_grantee = if (msg.arg1 > 0) @bitCast(msg.arg1) else IPC_ENDPOINT_NONE;
    reply_with_status(msg, c.WASMOS_ERR_NONE, 0, 0, 0);
}

/// GFX_IPC_GET_WINDOW_POSITION: the screen position of the content's top-left
/// pixel of window arg0, which must be the caller's. Pointer coordinates are
/// relative to that pixel, so a client adds it to one to place a window of its
/// own at the pointer (a context menu).
fn handle_get_window_position(msg: *const c.nd_ipc_message_t) void {
    const window_id: u32 = @bitCast(msg.arg0);
    const slot_idx = window_find_by_id(window_id) orelse {
        reply_with_status(msg, c.WASMOS_ERR_GFX_INVALID, 0, 0, 0);
        return;
    };
    if (!same_owner(g_windows[slot_idx].owner_endpoint, msg.source)) {
        reply_with_status(msg, c.WASMOS_ERR_GFX_PERMISSION, 0, 0, 0);
        return;
    }
    const cr = window_content_rect(g_windows[slot_idx]);
    reply_with_status(msg, c.WASMOS_ERR_NONE, @bitCast(cr.x), @bitCast(cr.y), 0);
}

fn handle_move_window(msg: *const c.nd_ipc_message_t) void {
    const window_id: u32 = @bitCast(msg.arg0);
    const x: i32 = @intCast(msg.arg1);
    const y: i32 = @intCast(msg.arg2);
    const slot_idx = window_find_by_id(window_id) orelse {
        reply_with_status(msg, c.WASMOS_ERR_GFX_INVALID, 0, 0, 0);
        return;
    };
    if (!same_owner(g_windows[slot_idx].owner_endpoint, msg.source)) {
        reply_with_status(msg, c.WASMOS_ERR_GFX_PERMISSION, 0, 0, 0);
        return;
    }
    var nx = x;
    var ny = y;
    // A system-modal window off screen would leave a blocked screen with
    // nothing to answer: it stays inside the framebuffer.
    if (g_windows[slot_idx].window_id == g_modal_window_id and g_fb_info_valid) {
        const fb_w: i32 = @intCast(g_fb_info.framebuffer_width);
        const fb_h: i32 = @intCast(g_fb_info.framebuffer_height);
        const ow = window_outer_width(g_windows[slot_idx]);
        const oh = window_outer_height(g_windows[slot_idx]);
        nx = clamp(nx, 0, if (fb_w > ow) fb_w - ow else 0);
        ny = clamp(ny, 0, if (fb_h > oh) fb_h - oh else 0);
    }
    const old_strip = reserved_top_strip();
    resize_window_and_notify(slot_idx, nx, ny, g_windows[slot_idx].width, g_windows[slot_idx].height);
    refit_if_strip_moved(old_strip);
    reply_with_status(msg, c.WASMOS_ERR_NONE, 0, 0, 0);
}

// The title arrives in a transfer buffer the CLIENT owns and has borrowed READ
// to this service; arg1 names the buffer and arg2 the borrow, neither of which
// is derivable here. Read-only is all this needs, and all the client grants.
fn handle_set_window_title(msg: *const c.nd_ipc_message_t) void {
    const window_id: u32 = @bitCast(msg.arg0);
    const buffer_id: u32 = @bitCast(msg.arg1);
    const borrow_id: u32 = @bitCast(msg.arg2);
    const title_len: u32 = @bitCast(msg.arg3);
    if (title_len == 0 or title_len > GFX_WINDOW_TITLE_MAX) {
        reply_with_status(msg, c.WASMOS_ERR_GFX_INVALID, 0, 0, 0);
        return;
    }
    const slot_idx = window_find_by_id(window_id) orelse {
        reply_with_status(msg, c.WASMOS_ERR_GFX_INVALID, 0, 0, 0);
        return;
    };
    if (!same_owner(g_windows[slot_idx].owner_endpoint, msg.source)) {
        reply_with_status(msg, c.WASMOS_ERR_GFX_PERMISSION, 0, 0, 0);
        return;
    }
    if (buffer_id == 0 or borrow_id == 0) {
        reply_with_status(msg, c.WASMOS_ERR_GFX_INVALID, 0, 0, 0);
        return;
    }
    const ptr_raw = api().xfer_buffer_map_borrowed.?(c.ND_BUFFER_KIND_XFER, buffer_id, borrow_id) orelse {
        reply_with_status(msg, c.WASMOS_ERR_GFX_IO, 0, 0, 0);
        return;
    };
    // This service's borrowed mappings are capped (ND_BORROW_PER_OWNER_MAX),
    // so this must not leak on any path.
    defer _ = api().xfer_buffer_unmap_borrowed.?(borrow_id);
    const src: [*]const u8 = @ptrCast(@alignCast(ptr_raw));
    // Never past what the client lent.
    const lent: usize = api().xfer_buffer_borrowed_size.?(borrow_id);
    const n = @min(@min(@as(usize, title_len), GFX_WINDOW_TITLE_MAX), lent);
    @memcpy(g_windows[slot_idx].title[0..n], src[0..n]);
    g_windows[slot_idx].title[n] = 0;
    g_windows[slot_idx].title_len = @intCast(n);
    g_title_run_cache[slot_idx].valid = false;
    reply_with_status(msg, c.WASMOS_ERR_NONE, 0, 0, 0);
}

// The destination is a transfer buffer the CLIENT owns and has borrowed WRITE to
// this service, per the ownership rule in docs/architecture/12-dma-transfers.md:
// the caller of an exchange owns the buffer and the server is a transient
// grantee. arg1 names the buffer, arg2 the borrow -- both are needed and neither
// is derivable here, since xfer_buffer_borrow returns the borrow_id to the owner.
//
// No flush follows the copy. The mapping IS the buffer's frames
// (tests/test_xfer_map_alias.py pins it), so a write-back would copy those pages
// onto themselves -- the pattern this path replaces.
fn handle_get_window_title(msg: *const c.nd_ipc_message_t) void {
    const window_id: u32 = @bitCast(msg.arg0);
    const buffer_id: u32 = @bitCast(msg.arg1);
    const borrow_id: u32 = @bitCast(msg.arg2);
    const slot_idx = window_find_by_id(window_id) orelse {
        reply_with_status(msg, c.WASMOS_ERR_GFX_INVALID, 0, 0, 0);
        return;
    };
    const tlen = g_windows[slot_idx].title_len;
    if (buffer_id == 0 or borrow_id == 0 or tlen == 0) {
        reply_with_status(msg, c.WASMOS_ERR_NONE, @as(u32, tlen), 0, 0);
        return;
    }
    const ptr_raw = api().xfer_buffer_map_borrowed.?(c.ND_BUFFER_KIND_XFER, buffer_id, borrow_id) orelse {
        reply_with_status(msg, c.WASMOS_ERR_GFX_IO, 0, 0, 0);
        return;
    };
    // This service's borrowed mappings are capped (ND_BORROW_PER_OWNER_MAX),
    // so this must not leak on any path.
    defer _ = api().xfer_buffer_unmap_borrowed.?(borrow_id);
    const dst: [*]u8 = @ptrCast(@alignCast(ptr_raw));
    // Never past what the client lent: the title and its NUL fit in it.
    const lent: usize = api().xfer_buffer_borrowed_size.?(borrow_id);
    if (lent == 0) {
        reply_with_status(msg, c.WASMOS_ERR_GFX_INVALID, 0, 0, 0);
        return;
    }
    const n = @min(@min(@as(usize, tlen), GFX_WINDOW_TITLE_MAX), lent - 1);
    @memcpy(dst[0..n], g_windows[slot_idx].title[0..n]);
    dst[n] = 0;
    reply_with_status(msg, c.WASMOS_ERR_NONE, @as(u32, @intCast(n)), 0, 0);
}

fn handle_ipc_dispatch(msg: *const c.nd_ipc_message_t) void {
    var opcode: u16 = @intCast(msg.type & 0xFFFF);
    if (gfx_header_valid(msg.arg2, msg.arg3)) {
        opcode = gfx_header_opcode(msg.arg3);
    }
    switch (opcode) {
        c.VT_IPC_KEY_FORWARD => {
            // Keys are the vt's to forward, and nobody else's: any process can
            // send to this endpoint, and a forged key would type into the
            // focused window -- a system-modal question included (#589).
            if (g_vt_endpoint == IPC_ENDPOINT_NONE or !same_owner(g_vt_endpoint, msg.source)) return;
            // The vt is the system's single scancode decoder; it forwards
            // decoded key events for vt-0.  arg0=the code point (0 for none),
            // arg1=scancode, arg2=flags (bit0=down, bit1=extended,
            // bit2=shift, bit3=ctrl, bit4=altgr).  Release events arrive
            // too — bit0 distinguishes them.
            const code_point: u32 = msg.arg0;
            const scancode: u32 = msg.arg1 & 0xFF;
            const flags: u32 = msg.arg2;
            if (take_space_key(scancode, flags)) return;
            if (g_focused_window_id != 0) {
                if (window_find_by_id(g_focused_window_id)) |focused_idx| {
                    const focused = g_windows[focused_idx];
                    // GFX_EVENT_KEY (gfx_ipc.h): the code point, the flags
                    // and the scancode, so apps act on extended keys
                    // (arrows, function keys) that type no character.
                    event_post(focused.owner_endpoint, .{
                        .window_id = focused.window_id,
                        .event_type = c.GFX_EVENT_KEY,
                        .arg1 = if (code_point <= 0x10FFFF) code_point else 0,
                        .arg2 = flags,
                        .arg3 = scancode,
                    });
                }
            }
        },
        c.VT_IPC_VIS_NOTIFY => {
            // The visible slot changed.  The compositor owns the framebuffer only
            // while vt-0 is visible: it relinquishes (stops drawing) when hidden,
            // and repaints the whole screen on becoming visible again, because the
            // vt's text render left console content in the framebuffer.  Only the
            // bound vt says which slot is visible: a forged hide would blank the
            // desktop.
            if (g_vt_endpoint == IPC_ENDPOINT_NONE or !same_owner(g_vt_endpoint, msg.source)) return;
            const visible = (msg.arg0 != 0);
            if (visible != g_overlay_locked) {
                g_overlay_locked = visible;
                if (visible) {
                    request_repaint_full();
                }
            }
            // Every frame composed before this notify is in the framebuffer and
            // no further one will be: the vt repaints its text slot over them
            // (VT_IPC_VIS_RELEASED, arg0 = the notify's switch generation).
            if (!visible) send_oneway(g_vt_endpoint, c.VT_IPC_VIS_RELEASED, msg.arg1);
        },
        c.MOUSE_IPC_MOVE_NOTIFY => handle_mouse_notify(msg),
        c.GFX_IPC_CREATE_WINDOW => handle_create_window(msg),
        c.GFX_IPC_DESTROY_WINDOW => handle_destroy_window(msg),
        c.GFX_IPC_RESIZE_WINDOW => handle_resize_window(msg),
        c.GFX_IPC_GET_SURFACE_SPEC => handle_get_surface_spec(msg),
        c.GFX_IPC_ATTACH_SURFACE => handle_attach_surface(msg),
        c.GFX_IPC_DETACH_SURFACE => handle_detach_surface(msg),
        c.GFX_IPC_PRESENT_WINDOW => handle_present_window(msg),
        c.GFX_IPC_SET_DISPLAY_MODE => handle_set_display_mode(msg),
        c.GFX_IPC_LIST_WINDOWS => handle_list_windows(msg),
        c.GFX_IPC_FOCUS_WINDOW => handle_focus_window(msg),
        c.GFX_IPC_SET_WINDOW_FLAGS => handle_set_window_flags(msg),
        c.GFX_IPC_GET_DISPLAY_INFO => handle_get_display_info(msg),
        c.GFX_IPC_MOVE_WINDOW => handle_move_window(msg),
        c.GFX_IPC_SET_WINDOW_PARENT => handle_set_window_parent(msg),
        c.GFX_IPC_ALLOW_TRANSIENT => handle_allow_transient(msg),
        c.GFX_IPC_SET_WINDOW_TITLE => handle_set_window_title(msg),
        c.GFX_IPC_GET_WINDOW_TITLE => handle_get_window_title(msg),
        c.GFX_IPC_SPACE_INFO => handle_space_info(msg),
        c.GFX_IPC_SPACE_CREATE => handle_space_create(msg),
        c.GFX_IPC_SPACE_REMOVE => handle_space_remove(msg),
        c.GFX_IPC_SPACE_SWITCH => handle_space_switch(msg),
        c.GFX_IPC_FETCH_EVENTS => handle_fetch_events(msg),
        c.GFX_IPC_GET_WINDOW_POSITION => handle_get_window_position(msg),
        else => reply_unsupported(msg),
    }
}

/// The loop's default handler: a message matching no intent and no
/// registered type. A type in the gfx request block is dispatched, and one
/// the compositor does not serve is answered UNSUPPORTED; anything else -- a
/// reply that came after its intent was cancelled, above all, and the
/// GFX_IPC_EVENTS_PENDING notify, neither of which may be answered -- is dropped.
fn on_gfx_request(user: ?*anyopaque, msg_raw: ?*const anyopaque) callconv(.c) void {
    _ = user;
    const msg = ipc_msg(msg_raw);
    if (msg.type < c.GFX_IPC_CREATE_WINDOW or msg.type >= c.GFX_IPC_RESP or msg.type == c.GFX_IPC_EVENTS_PENDING) return;
    handle_ipc_dispatch(msg);
}

fn register_ipc_handlers() i32 {
    const cb = struct {
        fn onMessage(user: ?*anyopaque, msg_raw: ?*const anyopaque) callconv(.c) void {
            _ = user;
            if (msg_raw) |m| {
                const msg: *const c.nd_ipc_message_t = @ptrCast(@alignCast(m));
                handle_ipc_dispatch(msg);
            }
        }
    }.onMessage;
    if (sys.eventRegister(&g_ipc_loop, c.VT_IPC_KEY_FORWARD, cb, null) != 0) return -1;
    if (sys.eventRegister(&g_ipc_loop, c.VT_IPC_VIS_NOTIFY, cb, null) != 0) return -1;
    if (sys.eventRegister(&g_ipc_loop, c.MOUSE_IPC_MOVE_NOTIFY, cb, null) != 0) return -1;
    if (sys.eventRegister(&g_ipc_loop, c.DISPLAY_IPC_RESP, &on_display_answer, null) != 0) return -1;
    if (sys.eventRegister(&g_ipc_loop, c.DISPLAY_IPC_ERROR, &on_display_answer, null) != 0) return -1;
    // The gfx requests (GFX_IPC_CREATE_WINDOW, the first of the subsystem's
    // block in abi/opcodes.yaml, up to GFX_IPC_RESP) are served by the default
    // handler, one entry for the whole block, so adding a request takes no slot
    // of the loop's handler table (WASMOS_SYS_NATIVE_HANDLER_MAX).
    if (sys.eventSetDefault(&g_ipc_loop, &on_gfx_request, null) != 0) return -1;
    const hangup = struct {
        fn onHangup(user: ?*anyopaque, msg_raw: ?*const anyopaque) callconv(.c) void {
            _ = user;
            handle_peer_hangup(ipc_msg(msg_raw));
        }
    }.onHangup;
    if (sys.eventRegister(&g_ipc_loop, c.WASMOS_IPC_HANGUP, hangup, null) != 0) return -1;
    return 0;
}

/// /sys/gfx/pointer's value: the pointer's screen position as the compositor
/// holds it, "x y\n", read when the file is opened.
fn on_sysfs_render(user: ?*anyopaque, token: u64, out: [*c]u8, cap: u32) callconv(.c) i32 {
    _ = user;
    if (token != SYSFS_TOKEN_POINTER) return c.WASMOS_ERR_SYSFS_NODE_GONE;
    const line = std.fmt.bufPrint(out[0..cap], "{d} {d}\n", .{ g_pointer_x, g_pointer_y }) catch
        return c.WASMOS_ERR_SYSFS_BAD_REQUEST;
    return @intCast(line.len);
}

/// A sysfs appeared: register the whole subtree again.
fn on_sysfs_replay(user: ?*anyopaque, owner: [*c]sys.NativeSysfsOwner) callconv(.c) void {
    _ = user;
    _ = owner;
    _ = sys.sysfsOwnerAdd(&g_sysfs_owner, 0, SYSFS_TOKEN_DIR, @intCast(c.SYSFS_NODE_DIR), "gfx", null);
    _ = sys.sysfsOwnerAdd(&g_sysfs_owner, SYSFS_TOKEN_DIR, SYSFS_TOKEN_POINTER, @intCast(c.SYSFS_NODE_LEAF), "pointer", null);
}

fn on_sysfs_refused(user: ?*anyopaque, status: i32, index: i32) callconv(.c) void {
    _ = user;
    _ = index;
    logHex32("[gfx] sysfs registration refused: ", @bitCast(status));
}

/// Start the sysfs owner on an endpoint and loop of its own, and make the
/// idle wait's select set over both endpoints. A failure is logged and leaves
/// the compositor without its sysfs nodes.
fn start_sysfs_owner() void {
    g_sysfs_endpoint = api().ipc_create_endpoint.?();
    if (g_sysfs_endpoint == IPC_ENDPOINT_NONE) {
        logMsg("[gfx] sysfs owner: no endpoint\n");
        return;
    }
    sys.eventLoopInit(&g_sysfs_loop, api(), g_sysfs_endpoint, SYSFS_REQUEST_BASE);
    const rc = sys.sysfsOwnerInit(&g_sysfs_owner, &g_sysfs_loop, g_proc_endpoint, &on_sysfs_render, &on_sysfs_replay, &on_sysfs_refused, null);
    if (rc != 0) {
        logHex32("[gfx] sysfs owner failed: ", @bitCast(rc));
        return;
    }
    g_sysfs_active = true;
    const eps = [_]u32{ g_gfx_endpoint, g_sysfs_endpoint };
    var sel: u32 = 0;
    if (api().ipc_select_listen.?(ctxId(), &eps, eps.len, &sel) == 0) g_idle_select = sel;
}

/// Sleep until a message reaches the gfx or the sysfs owner endpoint, or
/// `timeout_ms` elapses. Either way the caller polls both loops next.
fn idle_wait(timeout_ms: u32) void {
    if (g_idle_select != 0) {
        var ready: u32 = 0;
        _ = api().ipc_select_wait.?(g_idle_select, ctxId(), &ready, timeout_ms);
        return;
    }
    _ = api().ipc_wait.?(ctxId(), g_gfx_endpoint, timeout_ms);
}

/// Native service entry point, called by the process manager.
///
/// `driver_api` is the native ABI table; it is borrowed for the process's whole
/// lifetime and its magic/version are checked before anything else is touched.
/// The remaining three arguments are part of the fixed entry ABI and carry
/// nothing — the proc endpoint comes from the spawn-info contract instead.
///
/// Startup order: validate the ABI table, read spawn info, create the service
/// endpoint and register its IPC handlers, send the "gfx" registration, start
/// the fb/vt/mouse/font watches and the sysfs owner, map the framebuffer and allocate the
/// backbuffer, then run the loop.  Readiness is signalled from the
/// registration's reply (on_register_reply), so a client woken by it can
/// resolve "gfx".  No peer is awaited: each is used from its bind on, in any
/// order, and the framebuffer mapping comes from the kernel, not from the fb
/// driver.  Without a framebuffer the compositor still serves requests, it
/// just cannot draw.
///
/// Does not return in normal operation — it runs the event loop forever,
/// blocking in idle_wait when idle rather than spinning.  Returns a packed
/// WASMOS_ERR_DRIVER_* code (abi/errors.yaml) on a startup failure or an
/// event-loop error: ABI_MISMATCH for a native ABI table that does not match
/// this build, NO_PROC_ENDPOINT, ENDPOINT_CREATE, EVENT_LOOP for handler or
/// watch-set setup and a failing loop, REGISTER for a "gfx" name registration
/// not sent or refused, and WASMOS_ERR_GFX_IO for a backbuffer it cannot
/// allocate.
pub export fn initialize(driver_api: *c.wasmos_driver_api_t) c_int {
    g_api = driver_api;
    if (driver_api.abi_magic != c.WASMOS_NATIVE_ABI_MAGIC or
        driver_api.abi_version != c.WASMOS_NATIVE_ABI_VERSION)
    {
        return c.WASMOS_ERR_DRIVER_ABI_MISMATCH;
    }

    var si: c.wasmos_spawn_info_t = undefined;
    if (driver_api.spawn_info.?(&si, null, 0) != 0) return c.WASMOS_ERR_DRIVER_NO_PROC_ENDPOINT;
    g_proc_endpoint = si.proc_endpoint;
    if (g_proc_endpoint == IPC_ENDPOINT_NONE) return c.WASMOS_ERR_DRIVER_NO_PROC_ENDPOINT;

    g_rng_state ^= g_proc_endpoint ^ @as(u32, @intCast(@intFromPtr(driver_api)));

    g_gfx_endpoint = api().ipc_create_endpoint.?();
    if (g_gfx_endpoint == IPC_ENDPOINT_NONE) return c.WASMOS_ERR_DRIVER_ENDPOINT_CREATE;
    sys.eventLoopInit(&g_ipc_loop, api(), g_gfx_endpoint, GFX_REQUEST_BASE + 0x8000);
    if (register_ipc_handlers() != 0) return c.WASMOS_ERR_DRIVER_EVENT_LOOP;

    if (sys.svcWatchSetInit(&g_watch_set, &g_ipc_loop, g_proc_endpoint) != 0) return c.WASMOS_ERR_DRIVER_EVENT_LOOP;
    if (!register_gfx_name()) {
        logMsg("[gfx] register failed\n");
        return c.WASMOS_ERR_DRIVER_REGISTER;
    }
    start_peer_watch(&g_watch_fb, "fb", &on_fb_bound);
    // Keyboard input is routed through the vt (the compositor is the slot-0 key
    // sink once it takes slot 0); there is no keyboard-driver subscription.
    start_peer_watch(&g_watch_vt, "vt", &on_vt_bound);
    start_peer_watch(&g_watch_mouse, "mouse", &on_mouse_bound);
    start_peer_watch(&g_watch_font, "font", &on_font_bound);
    start_peer_watch(&g_watch_display, "display", &on_display_bound);
    start_sysfs_owner();

    if (refresh_framebuffer_mapping() == c.WASMOS_ERR_NONE) {
        const fb_bytes_u64: u64 = @as(u64, g_fb_info.framebuffer_stride) * @as(u64, g_fb_info.framebuffer_height) * 4;
        if (fb_bytes_u64 == 0 or fb_bytes_u64 > 0xFFFF_FFFF or
            ensure_backbuffer_capacity(@intCast(fb_bytes_u64)) != c.WASMOS_ERR_NONE)
        {
            logMsg("[gfx] backbuffer init failed\n");
            return c.WASMOS_ERR_GFX_IO;
        }
        g_pointer_x = @intCast(g_fb_info.framebuffer_width / 2);
        g_pointer_y = @intCast(g_fb_info.framebuffer_height / 2);
    } else {
        logMsg("[gfx] framebuffer borrow failed\n");
    }

    // Idle sleep bound: input notifies and client requests wake the wait
    // immediately; this only caps the sleep with nothing to do, so periodic
    // housekeeping (font-title init retry, orphan cleanup) still runs.
    const GFX_IDLE_WAIT_MS: u32 = 100;
    while (true) {
        var handled = sys.eventLoopPoll(&g_ipc_loop, 32);
        if (handled < 0) return c.WASMOS_ERR_DRIVER_EVENT_LOOP;
        if (g_sysfs_active) {
            const owner_handled = sys.eventLoopPoll(&g_sysfs_loop, 8);
            if (owner_handled < 0) return c.WASMOS_ERR_DRIVER_EVENT_LOOP;
            handled += owner_handled;
        }
        if (g_register_failed) return c.WASMOS_ERR_DRIVER_REGISTER;
        apply_font_peer_change();
        // Tell the owners of any events the dispatched messages queued (input,
        // focus, resize, close) that they have events to fetch.
        notify_pending_events();
        // A system-modal window blocks the whole screen, so its owner's end is
        // looked for on every pass, not only at the idle housekeeping, which a
        // busy loop (pointer motion, presents) can put off indefinitely.
        if (g_modal_window_id != 0) {
            if (window_find_by_id(g_modal_window_id)) |m| {
                if (!endpoint_alive(g_windows[m].owner_endpoint)) cleanup_orphaned_state();
            }
        }
        if (handled == 0) {
            if (GFX_TITLE_TEXT_ENABLED) {
                ensure_font_title_ready_lazy();
                prime_title_glyph_step();
            }
            flush_repaint_if_pending();
            notify_pending_events();
            g_idle_housekeeping_counter +%= 1;
            if ((g_idle_housekeeping_counter & 0x3F) == 0) {
                cleanup_orphaned_state();
            }
            // Block instead of yield-spinning: sleep until a message arrives or
            // the housekeeping interval elapses, letting the CPU reach idle/hlt.
            idle_wait(GFX_IDLE_WAIT_MS);
            continue;
        }
        flush_repaint_if_pending();
    }
}
