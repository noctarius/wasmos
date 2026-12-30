/* gfx_ipc.h - IPC message types and pixel-format constants for the GFX compositor.
 * Shared between the compositor service, native framebuffer driver, and any
 * WASM app that wants to send raw draw commands to the compositor. */
#ifndef WASMOS_LIBC_WASMOS_GFX_IPC_H
#define WASMOS_LIBC_WASMOS_GFX_IPC_H

#include <stdint.h>

/* Protocol identity words, sent in a request argument so a peer can reject
 * traffic meant for a different protocol or ABI generation. The magics are the
 * ASCII tags below; the versions are bumped whenever an argument contract in
 * this header changes incompatibly. A CREATE_WINDOW carries the gfx pair as
 * arg2 = GFX_IPC_ABI_MAGIC and the packed version/opcode as arg3. */
#define FB_IPC_ABI_MAGIC 0x46424950u /* FBIP */
#define FB_IPC_ABI_VERSION 1u

#define GFX_IPC_ABI_MAGIC 0x47465850u /* GFXP */
#define GFX_IPC_ABI_VERSION 2u

/* Framebuffer-driver opcode block (0x0100..), reserved for the display-device
 * protocol between the compositor and a framebuffer/scanout driver. Nothing in
 * the tree sends or serves them: the compositor talks to the "fb" service with
 * the generated FBTEXT_IPC_* opcodes and maps the scanout through the
 * framebuffer host calls. */
enum {
    FB_IPC_GET_INFO = 0x0100,
    FB_IPC_SET_MODE = 0x0101,
    FB_IPC_MAP_SCANOUT = 0x0102,
    FB_IPC_ALLOC_BUFFER = 0x0103,
    FB_IPC_PRESENT = 0x0104,
    FB_IPC_WAIT_VBLANK = 0x0105,
    FB_IPC_QUERY_CAPS = 0x0106,
    FB_IPC_QUERY_MODES = 0x0107
};

/* GFX_IPC_* opcodes come from the generated IPC opcode ABI (abi/opcodes.yaml). */
#include "../../../../abi/generated/c/wasmos_opcodes.h"
#include "../../../../abi/generated/c/wasmos_status.h"

/* Provisional v1 message argument contracts:
 * - GFX_IPC_CREATE_WINDOW:  arg0=content_width arg1=content_height arg2=GFX_IPC_ABI_MAGIC
 *                           arg3=gfx_ipc_header_pack(version, opcode)
 * - GFX_IPC_DESTROY_WINDOW: arg0=window_id arg1..arg3 reserved
 * - GFX_IPC_RESIZE_WINDOW:  arg0=window_id arg1=content_width arg2=content_height
 * - GFX_IPC_PRESENT_WINDOW: arg0=window_id arg1=buffer_id
 *                           arg2=damage_count arg3=damage byte offset
 *                           into the attached surface (0 = full repaint)
 * - GFX_IPC_EVENTS_PENDING: server->client, no arguments: the endpoint has
 *                           window events queued. Sent once until a fetch has
 *                           emptied the queue.
 * - GFX_IPC_FETCH_EVENTS:   arg0=buffer_id arg1=byte offset arg2=byte size;
 *                           the CLIENT owns the transfer buffer and lends it
 *                           WRITE. The compositor writes gfx_event_record_t
 *                           records of the caller's queue, oldest first.
 *                           reply: arg1=records written arg2=records still
 *                           queued (fetch again while non-zero). Events go to
 *                           the endpoint the window was created from; one
 *                           endpoint may own several windows and routes by
 *                           window_id.
 * - GFX_IPC_GET_SURFACE_SPEC:
 *                           arg0=window_id arg1..arg3 reserved
 *                           reply: arg1=stride arg2=byte_size
 *                                  arg3=(width<<16)|height; allocates nothing
 * - GFX_IPC_ATTACH_SURFACE: arg0=window_id arg1=buffer_id arg2=borrow_id
 *                           the CLIENT owns the surface and lends it READ
 *                           reply: arg1=buffer_id arg2=stride
 * - GFX_IPC_DETACH_SURFACE: arg0=window_id arg1=buffer_id arg2..arg3 reserved
 *                           withdraw before releasing; refused BUSY while the
 *                           surface is the window's current buffer
 * - GFX_IPC_SET_DISPLAY_MODE:
 *                           arg0=width arg1=height arg2/arg3 reserved
 *                           reply: arg1=width arg2=height
 * - GFX_IPC_LIST_WINDOWS:   arg0=index (0-based)
 *                           reply: arg1=window_id(0=end), arg2=owner_endpoint,
 *                                  arg3=total_active_windows
 * - GFX_IPC_FOCUS_WINDOW:   arg0=window_id; a window on another space shows
 *                           that space, which only its owner or a holder of
 *                           system.control may ask (GFX.PERMISSION)
 * - GFX_IPC_SET_WINDOW_FLAGS: arg0=window_id arg1=flags (GFX_WINDOW_FLAG_*)
 * - GFX_IPC_GET_DISPLAY_INFO: arg0..arg3 reserved
 *                           reply: arg1=width arg2=height
 * - GFX_IPC_MOVE_WINDOW:    arg0=window_id arg1=x arg2=y arg3 reserved
 * - GFX_IPC_GET_WINDOW_POSITION: arg0=window_id (the caller's) arg1..arg3
 *                           reserved; reply: arg1=x arg2=y, the screen
 *                           position of the content's top-left pixel
 * - GFX_IPC_SET_WINDOW_TITLE: arg0=window_id arg1=buffer_id arg2=borrow_id
 *   arg3=title_len(1..47); the CLIENT owns the transfer buffer and lends it READ
 *                           Caller writes the title into its own buffer first.
 *                           Only the window owner may set its title.
 * - GFX_IPC_GET_WINDOW_TITLE: arg0=window_id arg1=buffer_id(0=query-only)
 *   arg2=borrow_id arg3=max_len; the CLIENT owns the transfer buffer and lends it WRITE
 *                           reply arg1=actual_len (0 if no title set).
 *                           If buffer_id==0 only the length is returned.
 * - GFX_IPC_SPACE_INFO:     arg0..arg3 reserved
 *                           reply: arg1=active space position arg2=space count
 * - GFX_IPC_SPACE_CREATE:   arg0..arg3 reserved; appends a plain space
 *                           reply: arg1=new space position arg2=space count
 * - GFX_IPC_SPACE_REMOVE:   arg0=position of a plain space
 *                           reply: arg1=active space position arg2=space count
 * - GFX_IPC_SPACE_SWITCH:   arg0=position
 *                           reply: arg1=active space position arg2=space count
 *                           CREATE, REMOVE and SWITCH require system.control.
 * Window create/resize dimensions are logical content dimensions. Compositor
 * chrome, when enabled, is added outside that content rect.
 */

/* Window flags for GFX_IPC_SET_WINDOW_FLAGS. These bits compose.
 * SET_WINDOW_FLAGS REPLACES the whole word rather than ORing into it, so a
 * caller changing one bit must resend the others, and only the window's owner
 * may set them.
 *   TOPMOST           pins the window to the system z-band, above ordinary
 *                     windows, and stops clicks from re-raising it.
 *   NO_CHROME         no title bar or border: the content rect is the whole
 *                     window rect and there are no move/resize/close targets.
 *   INVISIBLE         skipped when compositing and when hit-testing the
 *                     pointer; setting it drops focus if the window had it.
 *   PASSTHROUGH_ZERO  pixels whose value is 0 composite as transparent instead
 *                     of opaque black (for no-chrome overlays).
 *   NO_ACTIVATE       never takes focus, neither on click nor on first present;
 *                     setting it drops focus if the window had it.
 *   NO_CONTENT        the content rect is empty (chrome only) and any presented
 *                     buffer is dropped.
 *   NO_TASK_LIST      excluded from GFX_IPC_LIST_WINDOWS (and its count).
 *   SYSTEM_MODAL      while visible, the window is the only thing on screen
 *                     that takes input: it holds the focus (FOCUS_WINDOW on
 *                     any other answers GFX.BUSY) and every pointer event.
 *                     The rest of the screen is the scene beneath it as
 *                     first composed with it up, blurred and darkened, and
 *                     not updated (made anew after a display mode change).
 *                     Lifted when it is hidden, the flag cleared, the
 *                     window destroyed or its process gone; the focus then
 *                     returns to the window that had it. Requires the
 *                     owner to hold system.control (GFX.PERMISSION
 *                     otherwise), and one window at a time (GFX.BUSY).
 *   BOTTOM            pins the window below every ordinary window (the
 *                     desktop layer, the mirror of TOPMOST): a click focuses
 *                     it without raising it, and its first frame does not
 *                     take the focus. Refused GFX.INVALID together with
 *                     TOPMOST or SYSTEM_MODAL.
 *   ALL_SPACES        shown on every space instead of the one it opened in
 *                     (the shell's bar and desktop), except a fullscreen
 *                     space without the bar. Requires system.control
 *                     (GFX.PERMISSION otherwise).
 *   RESERVE_TOP       the window's outer extent, from the top of the screen
 *                     to its bottom edge, is a strip kept for it: a maximized
 *                     window and a FULLSCREEN_WITH_BAR one fill the area
 *                     below the lowest such edge (the shell's bar). Requires
 *                     system.control.
 *   FULLSCREEN        the window gets a space of its own, inserted after the
 *   FULLSCREEN_WITH_BAR  space it was on and made active: without chrome,
 *                     filling the display (FULLSCREEN, nothing else shown)
 *                     or the area below the RESERVE_TOP strip, with the
 *                     ALL_SPACES windows still shown (FULLSCREEN_WITH_BAR).
 *                     It follows display mode changes. Clearing the flag
 *                     removes the space and gives the window back its space,
 *                     position and size; the windows opened meanwhile on the
 *                     fullscreen space go along. Switching from one variant
 *                     to the other keeps the space. Refused GFX.INVALID
 *                     together with each other, TOPMOST, BOTTOM,
 *                     SYSTEM_MODAL or ALL_SPACES.
 *   GRAB_SPACE_KEYS   while the window has the focus, Ctrl+Left/Ctrl+Right
 *                     reach it as keys instead of switching spaces (a game
 *                     that fires with Ctrl).
 * Windows of one layer (TOPMOST, BOTTOM) stack among themselves by window
 * id, the newest above. */
#define GFX_WINDOW_FLAG_TOPMOST (1u << 0)
#define GFX_WINDOW_FLAG_NO_CHROME (1u << 1)
#define GFX_WINDOW_FLAG_INVISIBLE (1u << 2)
#define GFX_WINDOW_FLAG_PASSTHROUGH_ZERO (1u << 3)
#define GFX_WINDOW_FLAG_NO_ACTIVATE (1u << 4)
#define GFX_WINDOW_FLAG_NO_CONTENT (1u << 5)
#define GFX_WINDOW_FLAG_NO_TASK_LIST (1u << 6) /* exclude from GFX_IPC_LIST_WINDOWS */
#define GFX_WINDOW_FLAG_SYSTEM_MODAL (1u << 7)
#define GFX_WINDOW_FLAG_BOTTOM (1u << 8)
#define GFX_WINDOW_FLAG_ALL_SPACES (1u << 9)
#define GFX_WINDOW_FLAG_RESERVE_TOP (1u << 10)
#define GFX_WINDOW_FLAG_FULLSCREEN (1u << 11)
#define GFX_WINDOW_FLAG_FULLSCREEN_WITH_BAR (1u << 12)
#define GFX_WINDOW_FLAG_GRAB_SPACE_KEYS (1u << 13)

/* Axis-aligned rectangle in whole pixels: (x, y) is the top-left corner and
 * w/h are extents, so the covered range is [x, x+w) x [y, y+h). Signed, because
 * a window rect may be partly off-screen; an empty rect has w or h <= 0. */
typedef struct {
    int32_t x;
    int32_t y;
    int32_t w;
    int32_t h;
} gfx_rect_t;

/* Request statuses are the packed gfx domain in abi/errors.yaml:
 * WASMOS_ERR_NONE (0) on success, else a negative WASMOS_ERR_GFX_*. */

enum {
    GFX_EVENT_NONE = 0,
    GFX_EVENT_FOCUS_GAINED = 1,
    GFX_EVENT_FOCUS_LOST = 2,
    /* arg1=the Unicode code point the vt decoded with the active keymap,
     * Shift and AltGr applied and Ctrl not (0 when the key types none, e.g.
     * arrows, function keys, modifiers); arg2=flags: bit0=down,
     * bit1=extended, bit2=shift, bit3=ctrl, bit4=altgr; arg3=the raw set-1
     * scancode, without the 0xE0 prefix bit1 stands for. */
    GFX_EVENT_KEY = 3,
    /* arg1=window_id, arg2=gfx_pointer_event_pack(x, y, buttons)
     * where x/y are content-local coordinates and buttons is the low 8-bit
     * button mask. */
    GFX_EVENT_POINTER = 4,
    /* arg1=window_id, arg2 reserved */
    GFX_EVENT_CLOSE_REQUEST = 5,
    /* arg1=window_id, arg2 packs width/height as u16: low16=width high16=height */
    GFX_EVENT_RESIZE = 6,
    /* arg1=window_id, arg2=gfx_pointer_gesture_pack(x, y, button, gesture)
     * where x/y are content-local coordinates, button is one of
     * GFX_POINTER_BUTTON_*, and gesture is one of GFX_POINTER_GESTURE_*.
     * This is the higher-level app-facing pointer contract for click/down/up
     * and drag lifecycle events. */
    GFX_EVENT_POINTER_GESTURE = 7,
    /* arg1=window_id, arg2=gfx_wheel_event_pack(x, y, notches) where x/y are
     * the content-local coordinates of the pointer and notches is the signed
     * wheel travel, positive rotated away from the user (scroll up). Sent to
     * the window whose content is under the pointer. */
    GFX_EVENT_WHEEL = 8,
    /* arg1=active space position, arg2=space count. Sent, after the change,
     * for each GFX_WINDOW_FLAG_ALL_SPACES window (the shell's), to its owner
     * and naming it, whenever the active space or the space list changes; nobody else
     * hears it, and GFX_IPC_SPACE_INFO answers the same pair on request. */
    GFX_EVENT_SPACES = 9
};

/* One queued window event as GFX_IPC_FETCH_EVENTS writes it, 20 bytes,
 * records packed back to back; arg1..arg3 are the payload words the event
 * type defines (enum above), 0 where it defines none. Signed like
 * wasmos_ipc_message_t's argument words; packed payloads are read through
 * the unpack helpers below. */
typedef struct {
    int32_t window_id;  /* the window the event is for */
    int32_t event_type; /* GFX_EVENT_* */
    int32_t arg1;
    int32_t arg2;
    int32_t arg3;
} gfx_event_record_t;

/* Which button a GFX_EVENT_POINTER_GESTURE is about; 0 is reserved for "no
 * button". These are identifiers, not mask bits — the bit mask in
 * GFX_EVENT_POINTER is a separate encoding. */
enum { GFX_POINTER_BUTTON_LEFT = 1, GFX_POINTER_BUTTON_RIGHT = 2, GFX_POINTER_BUTTON_MIDDLE = 3 };

/* Gesture kinds the compositor derives from raw button transitions, delivered to
 * the window under the press. A press emits DOWN; a release emits UP, preceded
 * by DRAG_END if a drag was running. A press/release pair that stays within a
 * few pixels and a short tick window also emits CLICK after the UP; a second
 * left click on the same window soon after emits DOUBLE_CLICK in addition to
 * that CLICK, not instead of it. Moving beyond the slop while a button is held
 * emits DRAG_START and then a DRAG_MOVE per motion. */
enum {
    GFX_POINTER_GESTURE_DOWN = 1,
    GFX_POINTER_GESTURE_UP = 2,
    GFX_POINTER_GESTURE_CLICK = 3,
    GFX_POINTER_GESTURE_DOUBLE_CLICK = 4,
    GFX_POINTER_GESTURE_DRAG_START = 5,
    GFX_POINTER_GESTURE_DRAG_MOVE = 6,
    GFX_POINTER_GESTURE_DRAG_END = 7
};

/* Unpacked form of the protocol header the argument words carry: `magic` is
 * GFX_IPC_ABI_MAGIC, `version`/`opcode` are the two halves of a
 * gfx_ipc_header_pack word, `request_id` correlates a reply with its request,
 * and `status` is WASMOS_ERR_NONE or a negative WASMOS_ERR_GFX_* on a reply. */
typedef struct {
    uint32_t magic;
    uint16_t version;
    uint16_t opcode;
    uint32_t request_id;
    int32_t status;
} gfx_ipc_hdr_t;

/* Pack version (high 16 bits) and opcode (low 16) into the single argument word
 * a request carries alongside GFX_IPC_ABI_MAGIC. */
static inline uint32_t gfx_ipc_header_pack(uint16_t version, uint16_t opcode) {
    return ((uint32_t)version << 16) | (uint32_t)opcode;
}

/* Returns 1 when `magic` is GFX_IPC_ABI_MAGIC and the version half of
 * `ver_opcode` is GFX_IPC_ABI_VERSION, 0 otherwise. The opcode half is not
 * checked — the receiver dispatches on the message type. */
static inline int gfx_ipc_header_valid(uint32_t magic, uint32_t ver_opcode) {
    uint16_t version = (uint16_t)(ver_opcode >> 16);
    return magic == GFX_IPC_ABI_MAGIC && version == GFX_IPC_ABI_VERSION;
}

/* Pack/unpack the GFX_EVENT_POINTER arg2 word: x in bits 0..11, y in bits
 * 12..23, the button mask in bits 24..31. Coordinates are content-local pixels
 * and each field is masked to its width, so a coordinate above 4095 wraps rather
 * than saturating. */
static inline uint32_t gfx_pointer_event_pack(uint32_t x, uint32_t y, uint32_t buttons) {
    return (x & 0xFFFu) | ((y & 0xFFFu) << 12) | ((buttons & 0xFFu) << 24);
}

static inline uint32_t gfx_pointer_event_x(uint32_t packed) {
    return packed & 0xFFFu;
}
static inline uint32_t gfx_pointer_event_y(uint32_t packed) {
    return (packed >> 12) & 0xFFFu;
}
static inline uint32_t gfx_pointer_event_buttons(uint32_t packed) {
    return (packed >> 24) & 0xFFu;
}

/* Pack/unpack the GFX_EVENT_POINTER_GESTURE arg2 word: x in bits 0..11, y in
 * bits 12..23, a single GFX_POINTER_BUTTON_* in bits 24..27 and a
 * GFX_POINTER_GESTURE_* in bits 28..31 — one button per event, unlike the
 * button mask of gfx_pointer_event_pack. Same 12-bit coordinate wrapping. */
static inline uint32_t gfx_pointer_gesture_pack(uint32_t x, uint32_t y, uint32_t button,
                                                uint32_t gesture) {
    return (x & 0xFFFu) | ((y & 0xFFFu) << 12) | ((button & 0xFu) << 24) | ((gesture & 0xFu) << 28);
}

static inline uint32_t gfx_pointer_gesture_x(uint32_t packed) {
    return packed & 0xFFFu;
}
static inline uint32_t gfx_pointer_gesture_y(uint32_t packed) {
    return (packed >> 12) & 0xFFFu;
}
static inline uint32_t gfx_pointer_gesture_button(uint32_t packed) {
    return (packed >> 24) & 0xFu;
}
static inline uint32_t gfx_pointer_gesture_kind(uint32_t packed) {
    return (packed >> 28) & 0xFu;
}

/* Pack/unpack the GFX_EVENT_WHEEL arg2 word: x in bits 0..11, y in bits
 * 12..23, the signed notch count in bits 24..31 (two's complement, -128..127).
 * Same 12-bit coordinate wrapping. */
static inline uint32_t gfx_wheel_event_pack(uint32_t x, uint32_t y, int32_t notches) {
    return (x & 0xFFFu) | ((y & 0xFFFu) << 12) | (((uint32_t)notches & 0xFFu) << 24);
}

static inline uint32_t gfx_wheel_event_x(uint32_t packed) {
    return packed & 0xFFFu;
}
static inline uint32_t gfx_wheel_event_y(uint32_t packed) {
    return (packed >> 12) & 0xFFFu;
}
static inline int32_t gfx_wheel_event_notches(uint32_t packed) {
    return (int32_t)(int8_t)(uint8_t)(packed >> 24);
}

#endif
