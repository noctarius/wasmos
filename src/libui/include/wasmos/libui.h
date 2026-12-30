#ifndef WASMOS_LIBUI_H
#define WASMOS_LIBUI_H

/* libui — retained-mode widget toolkit for WASMOS guest apps.
 *
 * This header and the component headers it includes declare the toolkit; it
 * is defined in the sources under src/libui/src, linked as libui.a (-lui), or loaded as
 * libui.wlp by a -pie main module (docs/architecture/41-dynamic-libraries.md).
 * The component headers are included in the middle of this file, after the
 * core types they use.
 *
 * Component model: every widget is a ui_component_t, a generic base whose
 * component_data points at a per-kind struct chosen by ui_component_alloc().
 * That pointer is type-punned, so an accessor is only valid for the kinds whose
 * data actually carries the field it reads — each function below states which
 * kinds it accepts. Components are addressed by int32_t id, never by pointer
 * across calls: ui_components_reserve() reallocates the component array, which
 * invalidates every ui_component_t* previously returned by ui_component_by_id().
 *
 * Threading: a ui_context_t is owned by one process/thread. Nothing here takes
 * a lock; concurrent use from two threads is not supported.
 */
#include "wasmos_cast.h"

/* Trace switch of libui's own sources, defaulting to the build-wide
 * WASMOS_TRACE (the WASMOS_TRACE Kconfig option). Building libui with
 * -DUI_TRACE=1 turns its tracing on without turning it on tree-wide. */
#ifndef UI_TRACE
#define UI_TRACE WASMOS_TRACE
#endif

/* Write a string literal to the console when tracing is on, and compile to
 * nothing when it is off. `msg` must be a literal or char array — the length is
 * taken as sizeof(msg) - 1, so a `const char*` would measure the pointer. */
#if UI_TRACE
#define UI_DBG(msg)                                                                                \
    ((void)wasmos_console_write(addr_cast(int32_t, (msg)), (int32_t)(sizeof(msg) - 1)))
#else
#define UI_DBG(msg) ((void)0)
#endif

#include <stdint.h>
#include <stddef.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <stdbool.h>

#include "wasmos/api.h"
#include "wasmos/font_ipc.h"
#include "wasmos/gfx_ipc.h"
#include "wasmos/gfx_events.h"
#include "wasmos/ipc.h"
#include "wasmos/libsys.h"

#ifdef __cplusplus
extern "C" {
#endif

/* The allocator libui builds on. Redeclared here because a freestanding guest
 * (the Zig binding's libui_shim.c, for one) supplies its own pair rather than a
 * full <stdlib.h>. Every libui allocation returns NULL-checked memory and libui
 * propagates the failure as -1 rather than aborting. */
void* malloc(size_t size);
void free(void* ptr);

/* Damage rectangles a single present may carry; matches the compositor's own
 * GFX_MAX_DAMAGE_RECTS bound. The array lives at ctx->damage_offset inside the
 * attached surface. */
#define UI_MAX_DAMAGE_RECTS 256

/* UI_PAGE_SIZE      mapping granularity: every shared mapping libui creates is
 *                   rounded up to a multiple of this, matching the kernel's
 *                   4 KiB page.
 * UI_REQ_BASE       first value of ctx->req_id. Request ids only have to be
 *                   unique within one endpoint's in-flight window; a distinct
 *                   base per subsystem keeps libui's traffic recognisable in
 *                   traces next to the app's own requests.
 * *_INITIAL_CAP     first allocation size of the three growable arrays
 *                   (component pool, component text, list items). Each doubles
 *                   on overflow, so these only set the smallest allocation. */
#define UI_PAGE_SIZE 4096
#define UI_REQ_BASE 0x7400
#define UI_COMPONENTS_INITIAL_CAP 16
#define UI_TEXT_INITIAL_CAP 32
#define UI_LIST_INITIAL_CAP 8

/* Result of ui_loop_handle_event(): ERROR for a null
 * argument, IGNORED for an event libui does not act on, CONSUMED when libui
 * processed it. */
enum { UI_MSG_ERROR = -1, UI_MSG_IGNORED = 0, UI_MSG_CONSUMED = 1 };

/* Widget kind. Selects which struct ui_component_alloc() puts in
 * component_data, and which ui_component_ops entry the dispatchers use.
 * NONE (0) is the value of a zeroed component and has no ops of its own; PANEL
 * carries no per-instance data at all. */
typedef enum {
    UI_COMPONENT_NONE = 0,
    UI_COMPONENT_PANEL = 1,
    UI_COMPONENT_ROW = 2,
    UI_COMPONENT_LABEL = 3,
    UI_COMPONENT_BUTTON = 4,
    UI_COMPONENT_CHECKBOX = 5,
    UI_COMPONENT_TEXT_INPUT = 6,
    UI_COMPONENT_SCROLL_VIEW = 7,
    UI_COMPONENT_LIST_VIEW = 8,
    UI_COMPONENT_TREE_VIEW = 9,
    UI_COMPONENT_DROPDOWN = 10,
    UI_COMPONENT_MENU_BAR = 11,
    UI_COMPONENT_MENU_ITEM = 12,
    UI_COMPONENT_BREADCRUMB = 13,
    UI_COMPONENT_CANVAS = 14,
    UI_COMPONENT_SLIDER = 15
} ui_component_type_t;

/* Axis-aligned rectangle in pixels. Coordinates are relative to the window the
 * component belongs to (the popup windows in libui_menu_item.h are their own
 * coordinate space). A rect with w <= 0 or h <= 0 is empty and every drawing
 * helper skips it. */
typedef struct {
    int32_t x;
    int32_t y;
    int32_t w;
    int32_t h;
} ui_rect_t;

struct ui_context;
/* Click/activation callback. `component_id` is the component that fired (for a
 * menu popup row that is the child row, not the item that owns the popup), and
 * `user` is the pointer registered alongside the callback — libui never
 * dereferences or frees it. Callbacks run inside event dispatch, so they may
 * mutate the component tree, but any ui_component_t* held across a call that
 * creates a component is invalidated. */
typedef void (*ui_button_click_cb_t)(struct ui_context* ctx, int32_t component_id, void* user);
/* List/tree row callback. `item_index` is the zero-based row in the component's
 * ui_list_data_t, already stored as the selection before the call. */
typedef void (*ui_list_view_item_cb_t)(struct ui_context* ctx, int32_t component_id,
                                       int32_t item_index, void* user);
/* Breadcrumb callback: `level` is the clicked segment, 0 for the root and n for
 * the path's first n components (libui_breadcrumb.h). */
typedef void (*ui_breadcrumb_cb_t)(struct ui_context* ctx, int32_t component_id, int32_t level,
                                   void* user);
/* CANVAS paint callback (libui_canvas.h): draw the component's content inside
 * `bounds`, window coordinates already shifted by any enclosing scroll, and
 * nowhere outside `clip`, which is already narrowed to `bounds`. Runs inside
 * the render pass: it draws, and must not create components or mark the window
 * dirty. */
typedef void (*ui_canvas_paint_cb_t)(struct ui_context* ctx, int32_t component_id, ui_rect_t bounds,
                                     ui_rect_t clip, void* user);
/* CANVAS key callback: a key pressed while the canvas has keyboard focus.
 * `key` is libui's key code of the GFX_EVENT_KEY; decode it with ui_key_char() /
 * ui_key_scancode(). `flags` is the event's UI_KEY_FLAG_* word: the modifiers
 * held, and whether the scancode is extended. Runs inside event dispatch,
 * like a click callback. */
typedef void (*ui_canvas_key_cb_t)(struct ui_context* ctx, int32_t component_id, uint32_t key,
                                   uint32_t flags, void* user);
/* CANVAS wheel callback: the mouse wheel turned with the pointer over the
 * canvas. `notches` is signed, positive rotated away from the user (scroll
 * up). Runs inside event dispatch, like a click callback. */
typedef void (*ui_canvas_wheel_cb_t)(struct ui_context* ctx, int32_t component_id, int32_t notches,
                                     void* user);
/* CANVAS pointer callback: a GFX_EVENT_POINTER_GESTURE with the pointer over
 * the canvas. `x`/`y` are relative to the canvas's top-left corner; `button`
 * is a GFX_POINTER_BUTTON_* and `gesture` a GFX_POINTER_GESTURE_* (DOWN, UP,
 * CLICK, DOUBLE_CLICK, DRAG_*). Runs inside event dispatch, like a click
 * callback, before libui's own handling of the gesture. */
typedef void (*ui_canvas_pointer_cb_t)(struct ui_context* ctx, int32_t component_id, int32_t x,
                                       int32_t y, uint32_t button, uint32_t gesture, void* user);
/* SLIDER change callback (libui_slider.h): the value the user set, 0..max.
 * `final` is 0 while the pointer is still dragging and 1 when the change is
 * complete (the button came up, or a key stepped it), so an application can
 * follow the knob live and act once at the end. Runs inside event dispatch,
 * like a click callback. */
typedef void (*ui_slider_cb_t)(struct ui_context* ctx, int32_t component_id, int32_t value,
                               int32_t final, void* user);

/* Pure base component. All type-specific state lives in component_data.
 * This keeps the core struct small and stable across added widget kinds. */
typedef struct {
    int32_t in_use;         /* 0 marks a retired slot the walkers skip */
    int32_t id;             /* >= 1, unique within the context, never reused */
    int32_t parent_id;      /* 0 for the root */
    int32_t first_child_id; /* 0 when childless; siblings chain via next_sibling_id */
    int32_t next_sibling_id;
    ui_component_type_t type;
    ui_rect_t bounds; /* window coordinates, rewritten by the layout pass */
    /* Preferred height in pixels, used by the vertical layouts. MENU_BAR
     * reinterprets a child's preferred_h as its preferred WIDTH, and treats 0
     * as "hidden" (the item is skipped and keeps its stale bounds). */
    int32_t preferred_h;
    uint32_t bg_color; /* 0xAARRGGBB; the alpha byte is stored, not blended */
    uint32_t fg_color;
    uint32_t border_color;
    int32_t border_px; /* generic border width; <= 0 draws no border */
    /* Corner radius of the background and border the render pass paints, in
     * pixels; 0 is square. A rounded component's corners show whatever its
     * parent painted there. Kinds that paint their own field over that
     * background stay square: TEXT_INPUT, DROPDOWN and SCROLL_VIEW.
     * TODO: round those fields too; until then their radius has no effect. */
    int32_t radius;
    int32_t padding_px; /* inset applied on all four sides by layout and render */
    int32_t gap_px;     /* spacing a container leaves between children */
    /* The face the component's text is drawn in: a FONT_ID_* and a pixel size,
     * each 0 to take it from the parent, and at the root from the window's own
     * font (ui_component_face, ui_component_set_font). */
    int32_t font_id;
    int32_t font_px;
    int32_t clickable; /* non-zero makes the component answer hit-tests for clicks */
    int32_t pressed;   /* 1 between button-down and button-up over this component */

    ui_button_click_cb_t on_click;
    void* on_click_user;

    void* component_data; /* owned per-type data (see libui_*.h for the concrete structs) */
} ui_component_t;

/* Vtable for component behavior. Components register their implementations
 * so the core can dispatch without giant type switches.
 * Use struct tags to avoid typedef ordering issues (declared before full ui_context_t). */
typedef struct {
    /* Paint the component. `draw_bounds` is c->bounds already shifted by the
     * enclosing scroll offset; `clip` is the rectangle outside which nothing may
     * be drawn; `offset_y` is that same scroll offset, to be passed on when the
     * implementation renders children itself. The background fill has already
     * happened; the generic border and child descent happen afterwards unless
     * the kind is one of the self-contained painters listed in
     * ui_render_component_clip(). */
    void (*render)(struct ui_context* ctx, const ui_component_t* c, ui_rect_t draw_bounds,
                   ui_rect_t clip, int32_t offset_y);
    /* Assign bounds to this component's children. When set, it fully replaces
     * the core's generic vertical layout for that kind and is responsible for
     * recursing into grandchildren. c->bounds is already final on entry. */
    void (*layout)(struct ui_context* ctx, ui_component_t* c);

    /* Pointer went down at (x, y) in window coordinates, on a component this
     * kind's finder selected (list/tree: ui_find_list_view_at). */
    void (*handle_pointer_press)(struct ui_context* ctx, ui_component_t* c, int32_t x, int32_t y);
    /* Pointer came up over a component that was pressed. When set it replaces
     * the core's plain on_click invocation, so an implementation that wants the
     * application callback must call c->on_click itself. */
    void (*handle_pointer_release)(struct ui_context* ctx, ui_component_t* c);
    /* `key` is libui's key code of the GFX_EVENT_KEY: decode it with
     * ui_key_char() / ui_key_scancode(), never compare it against a character
     * directly. */
    void (*handle_key)(struct ui_context* ctx, ui_component_t* c, uint32_t key);
    /* Pointer dragged `dy` pixels vertically while this component was the
     * active scroll target. `dy` is thumb travel, not content travel — convert
     * with ui_scroll_drag_delta(). */
    void (*handle_scroll_drag)(struct ui_context* ctx, ui_component_t* c, int32_t dy);
    /* The pointer moved to (x, y), window coordinates, with the left button
     * still down after a press on this component (its kind's finder:
     * ui_find_draggable_at). A kind with this op captures the pointer from
     * press to release: handle_pointer_press starts the drag and
     * handle_pointer_release ends it, wherever the pointer then is. */
    void (*handle_pointer_drag)(struct ui_context* ctx, ui_component_t* c, int32_t x, int32_t y);

    /* Optional: for hit-testing popups/overlays owned by the component.
     * (x, y) are in the coordinates of the window the core is walking, so a
     * component whose popup lives in a separate compositor window must answer
     * false — see ui_menu_item_popup_contains(). */
    bool (*popup_contains)(const struct ui_context* ctx, const ui_component_t* c, int32_t x,
                           int32_t y);

    /* Free the component_data (and anything it owns). Called once per component
     * from ui_destroy(); when unset, ui_destroy() free()s component_data
     * directly, which is only correct for data that owns no further pointers. */
    void (*destroy_data)(ui_component_t* c);
} ui_component_ops_t;

/* Indexed by ui_component_type_t; filled by ui_init_component_ops(). */
extern ui_component_ops_t ui_component_ops[UI_COMPONENT_SLIDER + 1];

/* Small reusable data blocks for common component aspects.
 * Individual component headers may use these directly as their component_data
 * or define richer per-type structs that contain them. */
/* Owned NUL-terminated string. text_len excludes the terminator; text_cap is
 * the malloc'd size including it. text is NULL until the first set, and the
 * text-bearing kinds all place this struct at offset 0 of their data so the
 * generic accessors can reach it: LABEL, BUTTON, TEXT_INPUT, CHECKBOX,
 * DROPDOWN, MENU_ITEM. */
typedef struct {
    char* text;
    int32_t text_len;
    int32_t text_cap;
} ui_text_data_t;

/* A row's icon (ui_component_list_set_icon): a UI_ICON_* value and the color
 * it is drawn in, 0 for the view's style.icon_fg; and the UI_BADGE_* value
 * drawn over the icon's corners (ui_component_list_set_badge). */
typedef struct {
    uint32_t icon;
    uint32_t color;
    uint32_t badge;
} ui_row_icon_t;

/* Owned array of NUL-terminated strings. Each entry is an individually
 * malloc'd copy of the string the caller appended. `selected` is -1 for "no
 * selection" as allocated, but the layout passes clamp it into [0, count) as
 * soon as the component is laid out with a non-empty list. `icons` is NULL
 * until a row is given an icon or a badge, then grown to `capacity` entries
 * (zero: no icon and no badge). */
typedef struct {
    char** items;
    int32_t count;
    int32_t capacity;
    int32_t selected;
    ui_row_icon_t* icons;
    int32_t icon_capacity;
} ui_list_data_t;

/* How a LIST_VIEW or TREE_VIEW draws its rows (libui_rows.h). Every field left
 * 0 takes the classic default, so a zeroed style is the look libui always had:
 * 20 px striped rows, a square selection, no hover, no icons. Colors are
 * 0xAARRGGBB. ui_row_style_modern() returns the flat preset. */
typedef struct {
    int32_t row_h;           /* row height in pixels (20) */
    int32_t keep_unselected; /* non-zero: "no selection" (-1) is kept, not clamped to row 0 */
    int32_t flat;            /* non-zero: no stripes and no tree guide lines */
    int32_t radius;          /* corner radius of the selection and hover fills (0: square) */
    int32_t inset_px;        /* horizontal inset of a rounded fill from the row's edges */
    int32_t icon_px;         /* > 0: an icon column of this size before the text */
    int32_t scrollbar_w;     /* scrollbar width (10) */
    uint32_t bg;             /* view background */
    uint32_t stripe_even, stripe_odd;
    uint32_t selected_bg;
    uint32_t hover_bg;  /* 0: no hover highlight (the view does not track hover) */
    uint32_t header_bg; /* column header background (0: the view background) */
    uint32_t fg;
    uint32_t selected_fg;
    uint32_t muted_fg;  /* header titles and every column after the first */
    uint32_t icon_fg;   /* icons whose row gave no color */
    uint32_t separator; /* line under the column header */
} ui_row_style_t;

/* One column of a LIST_VIEW (ui_list_view_set_columns). Each item's text is
 * split at '\t' into one cell per column. `width_px` <= 0 shares the width the
 * fixed columns leave; `align_right` right-aligns the cell (sizes, counts). */
typedef struct {
    char* title; /* owned copy */
    int32_t width_px;
    int32_t align_right;
} ui_list_column_t;

/* Per-type component data structs. ui_component_alloc() allocates the correct
 * struct eagerly so all code can cast component_data without size mismatches. */

/* BUTTON data. Starts with ui_text_data_t like every text-bearing kind. `icon`
 * (UI_ICON_*, 0 for none) is drawn in fg_color at icon_px before the label, the
 * two centred together; a button with an icon and no text shows only the icon.
 * `hover_bg` (0: no hover) fills the button while the pointer is over it. */
typedef struct {
    ui_text_data_t text;
    uint32_t icon;
    int32_t icon_px;
    uint32_t hover_bg;
} ui_button_data_t;

/* BREADCRUMB data (libui_breadcrumb.h). The text is the absolute path shown.
 * The root segment is drawn as `root_icon` (UI_ICON_HARD_DRIVE when 0), the
 * deepest segment in fg_color and the others in `muted_fg` (fg_color when 0);
 * `hover_bg` (0: none) fills the segment under the pointer, `hovered_level`. */
typedef struct {
    ui_text_data_t text;
    ui_breadcrumb_cb_t on_segment;
    void* on_segment_user;
    uint32_t root_icon;
    uint32_t muted_fg;
    uint32_t hover_bg;
    int32_t hovered_level;
} ui_breadcrumb_data_t;

typedef struct {
    ui_text_data_t text;
    int32_t checked; /* 0 or 1; toggled by ui_checkbox_toggle() before on_click */
} ui_checkbox_data_t;

/* scroll_y is the content offset in pixels, always clamped to
 * [0, scroll_max]; scroll_max is recomputed each layout as
 * max(0, content_height - viewport_height) and is 0 when everything fits. */
typedef struct {
    int32_t scroll_y;
    int32_t scroll_max;
} ui_scroll_view_data_t;

/* Rows drawn as `style` says (libui_rows.h), optionally split into
 * `columns` under a header. on_activate fires on a left double-click,
 * on_secondary_click on a right click; both are optional and receive the row
 * index. `hovered` is the row under the pointer, -1 for none (tracked only
 * when style.hover_bg is set). */
typedef struct {
    ui_list_data_t list;
    ui_row_style_t style;
    int32_t hovered;
    ui_list_column_t* columns;
    int32_t column_count;
    int32_t scroll_y;
    int32_t scroll_max;
    ui_list_view_item_cb_t on_select; /* a left press on a row, after selecting it */
    void* on_select_user;
    ui_list_view_item_cb_t on_activate;
    void* on_activate_user;
    ui_list_view_item_cb_t on_secondary_click;
    void* on_secondary_click_user;
} ui_list_view_data_t;

/* Like ui_list_view_data_t plus one indentation level per row. `depths` is a
 * parallel array grown to list.capacity by ui_component_tree_append(); it stays
 * NULL while no row has been appended. Nesting is presentational only — rows
 * are never collapsed or filtered by depth. */
typedef struct {
    ui_list_data_t list;
    ui_row_style_t style;
    int32_t hovered;
    int32_t* depths;
    int32_t depth_capacity;
    int32_t scroll_y;
    int32_t scroll_max;
    ui_list_view_item_cb_t on_select;
    void* on_select_user;
    ui_list_view_item_cb_t on_activate;
    void* on_activate_user;
    ui_list_view_item_cb_t on_secondary_click;
    void* on_secondary_click_user;
} ui_tree_view_data_t;

/* `text` is the placeholder shown while no item is selected. The popup is drawn
 * into the owning window's framebuffer (unlike a menu item's), so dropdown_open
 * only affects painting and hit-testing inside this window. */
typedef struct {
    ui_text_data_t text;
    ui_list_data_t list;
    int32_t dropdown_open;
} ui_dropdown_data_t;

typedef struct {
    ui_text_data_t text;
    /* Menu entries are children in the component tree (first_child_id /
     * next_sibling_id), not a flat list: a leaf carries an on_click callback,
     * a non-leaf opens its own sub-popup on hover and takes focus on click. */
    int32_t hovered_child_id; /* component id of the child currently highlighted, or 0 */
    /* The icon drawn before this item's label in its parent's popup
     * (ui_menu_item_set_icon): a UI_ICON_* value, a registered vector icon
     * (UI_ICON_SVG_BIT), or UI_ICON_NONE. */
    uint32_t icon;
    /* The UI_BADGE_* value drawn at the right end of this item's row in its
     * parent's popup (ui_menu_item_set_badge). */
    uint32_t badge;
    /* Requested popup state. Setting it does not open anything: the window is
     * reconciled on the next ui_loop_drain() by ui_menu_item_sync_popup(). */
    int32_t dropdown_open;
    /* popup window — managed by ui_menu_item_sync_popup (libui_menu_item.h) */
    int32_t popup_win_id;    /* 0 when no popup window exists */
    int32_t popup_buf_id;    /* compositor shared-buffer id backing popup_base */
    int32_t popup_borrow_id; /* the compositor's borrow of that surface */
    uint8_t* popup_base;     /* BGRA32 pixels, popup_w * popup_h * 4 bytes */
    int32_t popup_w;
    int32_t popup_h;
    /* popup_hovered is the row index under the pointer, -1 for none;
     * popup_prev_buttons is the previous pointer button mask, kept so the popup
     * handler can detect press and release edges. */
    int32_t popup_hovered;
    uint32_t popup_prev_buttons;
    int32_t popup_flushing;  /* 1 while discarding pre-open stale button-down events */
    int32_t popup_has_focus; /* 1 when compositor focus is currently on this popup window */
    /* The popup's lifecycle on the window's loop (ui_popup_step_t,
     * libui_menu_item.h). Every request for it is an intent whose user is this
     * record, which (unlike the component) never moves; `ctx` and `owner_id`
     * lead back to the context and the component. */
    struct ui_context* ctx;
    int32_t owner_id;
    int32_t popup_step;
    int32_t popup_close_wanted; /* a close arrived while the popup was still opening */
    int32_t popup_take_focus;   /* focus the popup once it is revealed */
    int32_t popup_x, popup_y;   /* screen position it is opened at */
    /* A context menu (ui_menu_popup): a detached item whose popup opens at a
     * point of the window rather than below a bar item or beside a row.
     * anchor_x/anchor_y is that point, content-local until the window's
     * position and the display's size are known (anchor_located), then on
     * screen. */
    int32_t anchored;
    int32_t anchor_located;
    int32_t anchor_x, anchor_y;
    int32_t popup_mapped;   /* guest address of the surface being attached */
    int32_t popup_revealed; /* INVISIBLE cleared after the first present */
    int32_t popup_present_inflight;
    int32_t popup_present_again; /* repainted while a present was in flight */
    uint32_t popup_text_gen;     /* ctx->text.generation when last painted */
} ui_menu_item_data_t;

/* Right-aligned status text painted by the menu bar. Purely presentational:
 * libui never reads a clock itself, the application pushes the string with
 * ui_menu_bar_set_clock(). */
typedef struct {
    char clock_text[24]; /* "YYYY-MM-DD HH:MM:SS\0" or empty */
} ui_menu_bar_data_t;

/* A CANVAS: what the application draws and how it hears keys, the wheel and
 * pointer gestures (libui_canvas.h). Any callback may be NULL. */
typedef struct {
    ui_canvas_paint_cb_t paint;
    ui_canvas_key_cb_t key;
    ui_canvas_wheel_cb_t wheel;
    ui_canvas_pointer_cb_t pointer;
    void* user;
} ui_canvas_data_t;

/* A SLIDER: a value in 0..max set by dragging its knob or with the arrow keys
 * (libui_slider.h). `step` is the keyboard step (0: max / 20, at least 1). A
 * zero color takes the default. */
typedef struct {
    int32_t value;
    int32_t max;
    int32_t step;
    int32_t dragging; /* 1 between a press on the slider and the release */
    ui_slider_cb_t on_change;
    void* user;
    uint32_t track_color;
    uint32_t fill_color;
    uint32_t knob_color;
} ui_slider_data_t;

/* One rendered text run: the coverage mask and metrics the font service
 * produced for a UTF-8 string at one font handle. Runs live in the context's
 * run cache (libui_text.h): a hash chain for lookup, and either the fetch queue
 * (not yet rasterised) or the LRU list (ready), never both. */
typedef enum {
    UI_RUN_QUEUED = 0, /* waiting for the font service */
    UI_RUN_FETCHING,   /* its MEASURE or RASTER_INTO request is in flight */
    UI_RUN_READY,      /* metrics (and mask, when it has pixels) available */
    UI_RUN_FAILED,     /* the service refused it; drawn as nothing, width 0 */
} ui_run_state_t;

typedef struct ui_text_run {
    struct ui_text_run* hash_next;
    struct ui_text_run* prev; /* fetch queue or LRU list, by state */
    struct ui_text_run* next;
    char* text; /* owned copy, NUL-terminated */
    int32_t len;
    int32_t handle; /* font handle it was rendered with */
    uint32_t hash;
    ui_run_state_t state;
    int32_t w, h;   /* mask size in pixels; 0 for a run with no ink */
    int32_t x0, y0; /* bearing of the mask relative to the pen */
    int32_t advance;
    uint8_t* mask; /* owned w*h coverage bytes, NULL when w*h == 0 */
} ui_text_run_t;

/* Hash buckets of the run cache. A bucket count, not a capacity: chains grow. */
#define UI_TEXT_BUCKETS 128
/* Bytes of coverage masks the run cache keeps per context before it evicts
 * the least recently drawn ready runs, unless the app sets a budget of its own
 * (ui_set_text_cache_budget). */
#define UI_TEXT_CACHE_BYTES (256 * 1024)
/* How long a frame with text still missing is held back from the screen, in
 * scheduler ticks, before it is presented anyway: long enough that a window's
 * first frame normally appears with its text, short enough that a slow or dead
 * font service cannot freeze the window. */
#define UI_TEXT_HOLD_TICKS (WASMOS_SCHED_TICK_HZ / 10)

typedef struct {
    ui_text_run_t* buckets[UI_TEXT_BUCKETS];
    ui_text_run_t* queue_head; /* oldest queued run first */
    ui_text_run_t* queue_tail;
    ui_text_run_t* lru_head; /* most recently drawn first */
    ui_text_run_t* lru_tail;
    ui_text_run_t* fetching; /* the run being fetched; NULL once abandoned */
    /* A font request is in flight. It outlives `fetching` when the cache is
     * cleared mid-fetch: the service may still read or write the scratch
     * buffers, so no new request is sent until the abandoned one is answered. */
    int32_t busy;
    int32_t bytes;  /* mask bytes held by ready runs */
    int32_t budget; /* bytes kept before eviction; 0 means UI_TEXT_CACHE_BYTES */
    /* Counts settled runs. A surface painted at an older generation may have
     * drawn text as missing that would now draw (menu popups compare it). */
    uint32_t generation;
} ui_text_cache_t;

/* One font face a window draws in besides its own font: a FONT_ID_* at one
 * pixel size (font_ipc.h). The font service hands out one handle per (font,
 * size), so each pair is its own OPEN_FONT. Faces are created on first use
 * (ui_font_face, a component's face, an icon size), opened once the window's
 * own font is open, and live until ui_destroy(): one heap record each, linked
 * from ui_context_t.faces, so a pointer to one stays valid for the window's
 * life and an app may keep it.
 *
 * `state` is 0 before its OPEN_FONT is sent, UI_FACE_OPENING / UI_FACE_METRICS
 * while that or its GET_METRICS is in flight, UI_FACE_READY once `handle` and
 * `ascent` are known, and the service's negative packed code once it refused
 * the face. */
enum { UI_FACE_OPENING = 1, UI_FACE_METRICS = 2, UI_FACE_READY = 3 };
typedef struct ui_font_face {
    struct ui_font_face* next;
    struct ui_context* ctx;
    int32_t font_id;
    int32_t px;
    int32_t handle; /* > 0 once opened */
    int32_t ascent; /* pixels from a line's top to its baseline, once READY */
    int32_t state;
} ui_font_face_t;

struct ui_context;
/* Called once ui_open() has finished: status is WASMOS_ERR_NONE when the
 * window can be drawn, else the packed code of the step that failed (the
 * window is then unusable and the app should close). */
typedef void (*ui_ready_cb_t)(struct ui_context* ctx, int32_t status, void* user);

/* What a window is opened as: an ordinary window, the system menu bar
 * (ui_open_menu_bar), or the desktop (ui_app_open_desktop). */
enum {
    UI_OPEN_KIND_WINDOW = 0,
    UI_OPEN_KIND_MENU_BAR = 1,
    UI_OPEN_KIND_DESKTOP = 2,
};

/* Where ui_open() / ui_open_menu_bar() stand. */
typedef enum {
    UI_OPEN_IDLE = 0,
    UI_OPEN_WAIT_SERVICES, /* awaiting the gfx and font names */
    UI_OPEN_DISPLAY_INFO,  /* menu bar: GET_DISPLAY_INFO in flight */
    UI_OPEN_CREATE,        /* CREATE_WINDOW in flight */
    UI_OPEN_FLAGS,         /* menu bar: SET_WINDOW_FLAGS in flight */
    UI_OPEN_MOVE,          /* menu bar: MOVE_WINDOW in flight */
    UI_OPEN_SURFACE,       /* the first surface is being attached */
    UI_OPEN_FONT,          /* OPEN_FONT in flight */
    UI_OPEN_METRICS,       /* GET_METRICS (the font's ascent) in flight */
    UI_OPEN_READY,
    UI_OPEN_FAILED,
} ui_open_step_t;

/* One libui window plus its component tree. Zero-initialised and populated by
 * ui_open() or ui_open_menu_bar(); torn down by ui_destroy(), which also zeroes
 * it, so a context may be re-initialised afterwards. Applications read fields
 * such as close_requested, root_id, event_endpoint and req_id directly; the
 * gfx/font/buffer members are libui's own bookkeeping. */
/* A surface the window no longer draws into, still attached to the compositor.
 * It is detached once a present of a later surface has succeeded (DETACH is
 * refused while a surface is the window's current buffer) and released when
 * the DETACH is answered. One heap record per surface, linked from
 * ui_context_t.retiring; `detaching` is set while its DETACH is in flight. */
typedef struct ui_retired_surface {
    struct ui_retired_surface* next;
    struct ui_context* ctx;
    int32_t buffer_id;
    int32_t detaching;
} ui_retired_surface_t;

typedef struct ui_app ui_app_t;

/* A loop's wake for the frames its windows owe but cannot present yet (held
 * for text, or a PRESENT_WINDOW refused for want of room): how many windows owe
 * one, and the loop's poll_timeout_ms the app had set (its own clock) when the
 * first began to; restored once the last of them is sent. Kept by the loop's
 * owner -- a window of its own, or the app whose loop its windows share. */
typedef struct {
    int32_t owing;
    int32_t app_poll_timeout_ms;
} ui_loop_wake_t;

typedef struct ui_context {
    int32_t proc_endpoint; /* process-manager endpoint, used for service lookups */
    /* The window's one endpoint: the compositor queues the window's events for
     * it (it is the source of CREATE_WINDOW, so the window's owner endpoint),
     * every libui request is sent from it, and the window's loop receives on
     * it. */
    int32_t event_endpoint;
    int32_t gfx_endpoint; /* compositor service endpoint */
    int32_t req_id;       /* monotonically increasing request id, seeded at UI_REQ_BASE */
    int32_t window_id;    /* compositor window id, 0 until CREATE_WINDOW is answered */
    int32_t width;        /* content size in pixels; also the framebuffer stride in pixels */
    int32_t height;
    int32_t stride_bytes; /* bytes per row as reported by the compositor */
    /* The window's surfaces are a pair of transfer buffers THIS CLIENT owns and
     * lends the compositor, presented in turn. The compositor reads the one it
     * was last given on every composite, so libui draws only into the other:
     * buffer_id / borrow_id / mapped_base name the BACK surface, the one the
     * next frame is drawn into and presented; front_* name the one on screen.
     * A successful present swaps them. front_buffer_id is 0 when the second
     * surface could not be had: the window then draws into its one surface. */
    int32_t buffer_id;
    int32_t borrow_id;     /* the compositor's borrow of it, needed to detach */
    int32_t damage_offset; /* byte offset of the damage-rect array inside a surface */
    uint8_t* mapped_base;  /* BGRA32 pixels of the back surface */
    int32_t front_buffer_id;
    int32_t front_borrow_id;
    uint8_t* front_mapped;
    int32_t pointer_x; /* last pointer position, clamped into the window */
    int32_t pointer_y;
    uint32_t pointer_buttons;     /* button mask from the last pointer event; bit 0 is left */
    uint32_t pointer_drag_button; /* button held during an in-progress drag, 0 when none */
    int32_t pointer_drag_x;       /* position of the previous drag sample */
    int32_t pointer_drag_y;
    int32_t dirty; /* non-zero asks the next ui_loop_drain() to repaint */
    /* Frames the compositor accepted (GFX_IPC_PRESENT_WINDOW answered NONE);
     * a present refused during a resize does not count. Wraps. */
    uint32_t presented_frames;
    /* Frames sent to the compositor, numbered from 1 (wraps); and the number of
     * the latest one it accepted that drew all its text (no run missing from
     * the cache), 0 before the first. A frame numbered after some change that
     * is <= complete_frame is on screen with that change's text. */
    uint32_t frames_sent;
    uint32_t complete_frame;
    uint32_t present_seq;     /* number of the frame whose present is in flight */
    int32_t present_complete; /* that frame drew all its text */
    int32_t close_requested;  /* set once the compositor asks this window to close */
    /* Set, together with close_requested, once the compositor or the font
     * service this window depends on has ended: the window and the open font
     * went with it. An app then exits with WASMOS_PEER_GONE; supervised, it is
     * started again against the restarted service. */
    int32_t peer_gone;
    int32_t root_id;              /* component id of the tree root (PANEL, or MENU_BAR for a bar) */
    int32_t focused_component_id; /* keyboard target: a kind with handle_key, 0 for none */
    /* Takes focus when a press lands where nothing takes keys; 0 clears focus
     * there instead (ui_component_set_default_focus). */
    int32_t default_focus_id;
    uint32_t key_flags;                 /* UI_KEY_FLAG_* of the GFX_EVENT_KEY being dispatched */
    int32_t active_scroll_component_id; /* scroll target for the current drag, 0 when none */
    int32_t drag_component_id; /* the component that captured the pointer (SLIDER), 0 when none */
    int32_t font_endpoint;
    /* The window's own font, opened by ui_open(): FONT_ID_ROBOTO at font_px.
     * Text in no other face (ui_component_face) is drawn in it. */
    int32_t font_handle; /* open font handle; > 0 once ui_open() has opened the font */
    int32_t font_px;     /* requested pixel size, also used as the text line height */
    /* Pixels from the top of a text line to its baseline: the font's ascent at
     * font_px (GET_METRICS), known once the window is ready. */
    int32_t font_ascent;
    /* Scratch transfer buffers lent to the font service: the UTF-8 string to
     * measure/raster, and the 8-bit coverage mask it writes back. This client
     * owns both and grows them on demand via ui_font_ensure_buffer(). The text
     * buffer is lent READ, the mask buffer WRITE, since the service fills it. */
    int32_t font_text_buffer_id;
    int32_t font_text_borrow_id;
    uint8_t* font_text_ptr;
    int32_t font_text_cap;
    int32_t font_mask_buffer_id;
    int32_t font_mask_borrow_id;
    uint8_t* font_mask_ptr;
    int32_t font_mask_cap;

    /* The window's reactor. Its receiver is event_endpoint: the compositor's
     * GFX_IPC_EVENTS_PENDING arrives there, and every libui request -- the
     * event fetches too -- is sent from it as an intent, so a reply finds its
     * continuation by request id. Apps register their own handlers and
     * intents on it through ui_loop(). */
    wasmos_sys_event_loop_t loop;
    /* Pulls the window's events (wasmos/gfx_events.h) for a window of its
     * own; a window of an app uses the app's. */
    wasmos_gfx_events_t events;
    wasmos_sys_svc_watch_set_t watches;
    wasmos_sys_svc_watch_t gfx_watch;
    wasmos_sys_svc_watch_t font_watch;
    /* Set when the window was opened through ui_app_open: it then runs on the
     * app's loop and endpoint (ui_ctx_loop), not on `loop` above, and
     * app_next links the app's windows. NULL for a window of its own. */
    ui_app_t* app;
    struct ui_context* app_next;
    ui_open_step_t open_step;
    int32_t open_menu_bar;      /* ui_open_menu_bar: the menu-bar steps apply */
    int32_t open_desktop;       /* ui_app_open_desktop: the desktop steps apply */
    uint32_t open_window_flags; /* ui_open_with_flags: GFX_WINDOW_FLAG_* set at creation */
    ui_ready_cb_t on_ready;
    void* on_ready_user;
    /* Optional hook for WASMOS_IPC_HANGUP messages naming an endpoint that is
     * neither the compositor nor the font service (an app's own peers). */
    void (*on_hangup)(struct ui_context* ctx, const wasmos_ipc_message_t* msg);
    /* Surface exchange (first attach and every resize): the size asked for,
     * whether a GET_SURFACE_SPEC/ATTACH chain is in flight, a resize that
     * arrived meanwhile, the pair being prepared (new_* first, new_back_*
     * second), and the surfaces it replaced, each detached and released once
     * a present of a successor succeeds (see ui_retired_surface_t). */
    int32_t surface_w, surface_h;
    int32_t surface_busy;
    /* First attaches refused in a row (GFX_INVALID: the window grew between
     * the spec and the attach); the open asks for the spec again until
     * UI_SURFACE_REFUSALS_MAX. Only an attach's refusal counts. */
    int32_t surface_refusals;
    int32_t resize_w, resize_h;
    int32_t new_buffer_id, new_borrow_id, new_stride, new_mapped, new_surface_bytes;
    int32_t new_back_buffer_id, new_back_borrow_id, new_back_mapped;
    struct ui_retired_surface* retiring;
    int32_t present_inflight; /* a PRESENT_WINDOW is awaiting its reply */
    /* Window title: the latest one asked for, and the request in flight (its
     * transfer buffer is held until the compositor answers). */
    char title[48];
    int32_t title_pending;
    int32_t title_buffer_id;
    int32_t close_step; /* ui_run's close chain: 0 none, 1 destroying, 2 done */
    ui_text_cache_t text;
    int32_t hover_rows_id;   /* LIST_VIEW / TREE_VIEW showing a hover, 0 for none */
    int32_t hover_button_id; /* BUTTON under the pointer that draws a hover, 0 for none */
    ui_font_face_t* faces;   /* every other face the window draws in, icons included */
    /* A menu popup lost the focus during this pass; ui_loop_drain() decides
     * whether the menu goes (ui_menu_resolve_focus_loss). */
    int32_t menu_focus_left;
    /* The display's size in pixels, 0 until known: learnt when a menu-bar or
     * desktop window opens and each time a context menu is placed
     * (ui_menu_popup). Menu popups are kept inside it. */
    int32_t display_w, display_h;
    /* The ui_window_locate() question in flight: whom to tell, NULL for none. */
    void (*locate_cb)(struct ui_context* ctx, int32_t status, int32_t x, int32_t y, void* user);
    void* locate_user;
    /* Vector icons (UI_ICON_SVG_BIT values), installed by the first
     * ui_icon_register_svg() of wasmos/libui_svg.h: `svg` is that backend's
     * state, `svg_draw` draws one of its icons for ui_draw_icon(), and
     * `svg_free` releases the state in ui_destroy(). All NULL in a window that
     * registered none, so libui itself never references nanosvg and only an
     * app that includes libui_svg.h links -lnanosvg. */
    struct ui_svg_icons* svg;
    int32_t (*svg_draw)(struct ui_context* ctx, uint32_t icon, int32_t x, int32_t y,
                        int32_t size_px, uint32_t color, ui_rect_t clip);
    void (*svg_free)(struct ui_context* ctx);
    int32_t text_misses;      /* runs the frame being rendered could not draw */
    uint32_t text_hold_since; /* sched tick a frame was first held for text, 0 if none */
    /* Non-zero while the window owes a frame it cannot present yet and is
     * counted in its loop's wake (ui_loop_wake_t). */
    int32_t loop_woken;
    /* The wake of the window's own loop; a window of an app counts in the
     * app's. */
    ui_loop_wake_t wake;
    /* Told the active space's position and the number of spaces when the
     * compositor announces a change (GFX_EVENT_SPACES, which only windows
     * flagged GFX_WINDOW_FLAG_ALL_SPACES hear); NULL ignores it. Set with
     * ui_window_on_spaces. */
    void (*on_spaces)(struct ui_context* ctx, int32_t active, int32_t count, void* user);
    void* on_spaces_user;

    int32_t next_component_id;  /* id handed to the next allocated component */
    ui_component_t* components; /* pool; reallocation invalidates every element pointer */
    int32_t component_count;    /* slots in use, including retired (in_use == 0) ones */
    int32_t component_capacity;
} ui_context_t;

/* Several windows, one loop (ui_app_open): the process-level part of libui.
 * The compositor queues every window's events for one endpoint -- each names
 * its window (docs/architecture/20-graphics-framebuffer-and-compositor.md,
 * "Event Delivery") -- and every window's requests go out from it as intents on one
 * loop; the gfx and font services are found once, and the process is
 * announced ready once. Caller-owned; ui_app_init sets it up. */
struct ui_app {
    int32_t proc_endpoint;
    int32_t endpoint;
    wasmos_sys_event_loop_t loop;
    wasmos_gfx_events_t events; /* pulls every window's events */
    wasmos_sys_svc_watch_set_t watches;
    wasmos_sys_svc_watch_t gfx_watch;
    wasmos_sys_svc_watch_t font_watch;
    int32_t gfx_endpoint;  /* -1 until bound */
    int32_t font_endpoint; /* -1 until bound */
    int32_t ready_announced;
    ui_context_t* windows; /* linked by app_next */
    ui_loop_wake_t wake;   /* the shared loop's wake for the windows' owed frames */
};

/* The loop a window runs on: its app's when it was opened through
 * ui_app_open, else its own. */
wasmos_sys_event_loop_t* ui_ctx_loop(ui_context_t* ctx);

/* Whether a font call's status says the font service ended: its hangup ended
 * the call (WASMOS_PEER_GONE), or it had ended before the call and its endpoint
 * no longer exists -- WASMOS_NOENT from the send, or
 * WASMOS_ERR_XFER_BUFFER_INVALID_CONTEXT from lending it a buffer, since the
 * lender here is alive and only the grantee can be missing. */
int ui_font_peer_gone(int32_t rc);

/* The service behind this window ended (see ui_context_t.peer_gone). */
void ui_peer_gone(ui_context_t* ctx);

/* Field extractors for the packed 32-bit payloads the compositor sends.
 * u16_lo/u16_hi split a pair of unsigned halves (RESIZE carries width, height);
 * i16_lo/i16_hi do the same sign-extended (font metrics carry bearings). */
int32_t ui_u16_lo(int32_t packed);
int32_t ui_u16_hi(int32_t packed);
int32_t ui_i16_lo(int32_t packed);
int32_t ui_i16_hi(int32_t packed);
/* GFX_EVENT_POINTER payload: 12-bit x, 12-bit y, then an 8-bit button mask.
 * Coordinates are relative to the window the event names, so a popup window's
 * events are already popup-local. */
int32_t ui_ptr_evt_x(int32_t packed);
int32_t ui_ptr_evt_y(int32_t packed);
uint32_t ui_ptr_evt_buttons(int32_t packed);
/* GFX_EVENT_POINTER_GESTURE payload: 12-bit x, 12-bit y, a 4-bit button
 * (GFX_POINTER_BUTTON_*), then a 4-bit gesture kind (GFX_POINTER_GESTURE_*). */
int32_t ui_ptr_gesture_x(int32_t packed);
int32_t ui_ptr_gesture_y(int32_t packed);
uint32_t ui_ptr_gesture_button(int32_t packed);
uint32_t ui_ptr_gesture_kind(int32_t packed);

/* Request a repaint on the next ui_loop_drain(). Tolerates a NULL context.
 * Nothing is drawn here — the flag is only consumed by the drain. */
void ui_mark_dirty(ui_context_t* ctx);

/* Convert `dy` pixels of scrollbar-thumb travel into content pixels, given the
 * viewport height and the scrollable range. Returns 0 when nothing can scroll
 * (dy == 0, viewport_h <= 8, or scroll_max <= 0), and never returns 0 for a
 * non-zero dy that could scroll: a delta that rounds to zero is rounded away
 * from zero to +/-1 so slow drags still move. The caller must clamp the
 * resulting scroll offset into [0, scroll_max]. */
int32_t ui_scroll_drag_delta(int32_t dy, int32_t viewport_h, int32_t scroll_max);

/* Fill a rectangle in an ARGB32 framebuffer. `base` is the pixel origin, `bw` /
 * `bh` its size in pixels, and rows are assumed packed at bw * 4 bytes — a
 * padded stride is not supported. The rectangle is clipped to the framebuffer;
 * a NULL base, a non-positive size or a fully off-screen rectangle draws
 * nothing. `color` is written verbatim, with no blending. */
void ui_fill_rect(uint8_t* base, int32_t bw, int32_t bh, int32_t x, int32_t y, int32_t w, int32_t h,
                  uint32_t color);

/* Intersection of two rectangles. A disjoint pair yields w and h clamped to 0
 * (x and y are then meaningless), which every drawing helper treats as empty. */
ui_rect_t ui_rect_intersect(ui_rect_t a, ui_rect_t b);

/* ui_fill_rect() restricted to `clip` as well as to the framebuffer. This is
 * the form the component renderers use, since every render callback receives
 * the clip rectangle it must respect. */
void ui_fill_rect_clip(uint8_t* base, int32_t bw, int32_t bh, int32_t x, int32_t y, int32_t w,
                       int32_t h, uint32_t color, ui_rect_t clip);

/* Draw a `border_px`-wide border inset inside `r` (the four edges are painted
 * within the rectangle, not around it). A border_px <= 0 draws nothing; a
 * border_px larger than half the rectangle overdraws the middle. */
void ui_stroke_rect_clip(uint8_t* base, int32_t bw, int32_t bh, ui_rect_t r, int32_t border_px,
                         uint32_t color, ui_rect_t clip);

/* Paint a vertical scrollbar into the track rectangle (x, y, w, h). The thumb
 * is sized proportionally to the visible fraction, floored at 12 px (8 px when
 * the track is too short for that), and positioned from scroll_y / scroll_max.
 * Draws nothing when there is nothing to scroll (scroll_max <= 0), when the
 * track is degenerate (w <= 2 or h <= 8), or when base is NULL. */
void ui_draw_v_scrollbar(uint8_t* base, int32_t bw, int32_t bh, int32_t x, int32_t y, int32_t w,
                         int32_t h, int32_t scroll_y, int32_t scroll_max, uint32_t track_color,
                         uint32_t thumb_color, uint32_t thumb_border_color, ui_rect_t clip);

/* Source-over blend of `src` onto `dst` at coverage `alpha` (0 = keep dst,
 * 255 = replace with src). Only the RGB bytes of both operands participate;
 * the result is always returned fully opaque (alpha byte 0xFF). */
uint32_t ui_blend_u8(uint32_t dst, uint32_t src, uint8_t alpha);

/* Fill the rectangle (x, y, w, h) with corners rounded to `radius` pixels,
 * restricted to `clip` and the framebuffer. Corner pixels are blended by their
 * coverage (sampled on a 4x4 grid per pixel), so the curve is anti-aliased
 * against what is already drawn; the rest is written verbatim like
 * ui_fill_rect(). The radius is limited to half the shorter side; <= 0 is a
 * plain fill. */
void ui_fill_round_rect_clip(uint8_t* base, int32_t bw, int32_t bh, int32_t x, int32_t y, int32_t w,
                             int32_t h, int32_t radius, uint32_t color, ui_rect_t clip);

/* The key code libui hands a key handler carries the two values of a
 * GFX_EVENT_KEY: bits 0..23 the Unicode code point the vt decoded with the
 * active keymap (0 for keys with no character, such as the arrows and
 * function keys), bits 24..31 the raw set-1 scancode. Handlers decode it with
 * these two and never use the code itself as a character: 'a' arrives as
 * 0x1E000061 (scancode 0x1E, U+0061), '€' on a German keyboard as 0x120020AC. */
uint32_t ui_key_char(uint32_t key);

uint32_t ui_key_scancode(uint32_t key);

/* The key code of a code point and a scancode, as libui builds it from a
 * GFX_EVENT_KEY (arg1, arg3). */
uint32_t ui_key_pack(uint32_t code_point, uint32_t scancode);

/* GFX_EVENT_KEY's flags word (the event's arg2), as the vt forwards it with
 * VT_IPC_KEY_FORWARD (abi/opcodes.yaml). The character in the key code is
 * decoded without regard to Ctrl, so Ctrl+C arrives as 'c' with
 * UI_KEY_FLAG_CTRL set. */
#define UI_KEY_FLAG_DOWN 0x01u
#define UI_KEY_FLAG_EXTENDED 0x02u
#define UI_KEY_FLAG_SHIFT 0x04u
#define UI_KEY_FLAG_CTRL 0x08u
#define UI_KEY_FLAG_ALTGR 0x10u

/* Encode one code point into `out` and return the byte count (1..4). Returns 0
 * without writing anything for a NULL out, a surrogate (U+D800..U+DFFF) or a
 * value above U+10FFFF. `out` is not NUL-terminated. */
int32_t ui_utf8_encode(uint32_t cp, uint8_t out[4]);

/* Byte offset where the last code point of s[0..len) starts, i.e. the length
 * that remains after deleting one character. Returns 0 for NULL or len <= 0.
 * Scans back over continuation bytes and stops at index 0, so a malformed
 * sequence truncates to empty rather than running off the front. */
int32_t ui_utf8_prev_boundary(const char* s, int32_t len);

/* Make sure *buffer_id names a mapped transfer buffer of at least `need_bytes`,
 * lent to `font_endpoint` with `grant_flags`, acquiring a new one (rounded up to
 * whole UI_PAGE_SIZE pages) when the current one is absent or too small. This
 * client OWNS the buffer; the font service is a transient grantee. On success
 * the out-parameters describe it and 0 is returned; on failure they are left
 * untouched and the lend's own code is returned when lending it failed (see
 * ui_font_peer_gone), -1 otherwise. Growing replaces the buffer, so any pointer
 * previously read out of *mapped_ptr is stale and the old contents are gone. */
int32_t ui_font_ensure_buffer(int32_t font_endpoint, int32_t* buffer_id, int32_t* borrow_id,
                              uint8_t** mapped_ptr, int32_t* cap, int32_t need_bytes,
                              int32_t grant_flags);

/* Fill component `c`'s background at `r` in `bg`: a plain rectangle, or for a
 * rounded component (c->radius > 0) a rounded one, with its border drawn as a
 * rounded ring of border_px in border_color. A square component's border is
 * stroked separately by the render pass, after the kind's render op. */
void ui_fill_component_bg(ui_context_t* ctx, const ui_component_t* c, ui_rect_t r, uint32_t bg,
                          ui_rect_t clip);

#include "wasmos/libui_text.h"
#include "wasmos/libui_rows.h"

/* TODO: libui still returns bare -1 for some real failures (ui_open's set-up,
 * ui_loop_drain, ui_font_ensure_buffer, ui_components_reserve,
 * ui_component_alloc, ui_component_append_child, ui_component_list_append,
 * ui_component_set_text_owned, ui_component_tree_append, ui_menu_item_add_item),
 * so an app can only report that a UI call failed and not why. The four
 * ui_find_*_at helpers are NOT in that list and must keep returning -1: there it
 * means "no component at this point", a sentinel rather than an error, and
 * packing it would turn an ordinary miss into a failure. See #363. */

/* Resolve a component id to its slot, or NULL for a NULL context, a
 * non-positive id, or an id that is retired or unknown. The search is a linear
 * scan of the pool.
 *
 * Lifetime: the returned pointer is only valid until the next call that can
 * allocate a component (ui_component_alloc() and everything built on it), since
 * growing the pool moves every element. Hold the id, not the pointer. */
ui_component_t* ui_component_by_id(ui_context_t* ctx, int32_t id);

/* Copy `text` into the component's own ui_text_data_t, growing it as needed.
 * Returns 0 on success, -1 for a NULL component, absent component_data or a
 * failed allocation. A NULL `text` is treated as the empty string. The caller
 * keeps ownership of `text`; libui stores a copy. */
int32_t ui_component_set_text_owned(ui_component_t* c, const char* text);

/* Grow the component pool to hold at least `target` slots, doubling from
 * UI_COMPONENTS_INITIAL_CAP. Returns 0 when the capacity is already sufficient
 * or the growth succeeded, -1 for a NULL context or a failed allocation.
 * A successful growth moves the pool, invalidating every outstanding
 * ui_component_t*. */
int32_t ui_components_reserve(ui_context_t* ctx, int32_t target);

/* Allocate a component of `type` and its matching component_data (PANEL and
 * ROW get none), and return its id, or -1 on failure. The component starts
 * detached — it is not part of the tree until ui_component_append_child() links
 * it — and carries the shared defaults: 24 px preferred height, the dark theme
 * colours, 1 px border, 6 px padding and gap. LIST_VIEW, TREE_VIEW and DROPDOWN
 * additionally start with no selection (-1).
 *
 * The slot is the first one a removed component left
 * (ui_component_remove_children), or a new one at the end of the pool. Ids are
 * never reused: a new component gets the next id whichever slot it takes.
 *
 * May grow the pool, so it invalidates outstanding ui_component_t*. A failed
 * component_data allocation returns -1 and leaves the slot free for the next
 * allocation; the id it consumed is not. */
int32_t ui_component_alloc(ui_context_t* ctx, ui_component_type_t type);

/* Append `child_id` as the last child of `parent_id`. Returns 0 on success and
 * -1 when either id does not resolve or the two are the same. The child is
 * re-parented unconditionally: it is not unlinked from a previous parent first,
 * so appending an already-linked component leaves the old parent's sibling
 * chain pointing at it. Cycles are not detected beyond the self-append check. */
int32_t ui_component_append_child(ui_context_t* ctx, int32_t parent_id, int32_t child_id);

/* Typed wrappers over ui_component_alloc(): each returns the new component's
 * id, or -1 on failure, and leaves it detached for ui_component_append_child().
 * PANEL stacks its children vertically; ROW and MENU_BAR stack them
 * horizontally (MENU_BAR reading each child's preferred_h as a width). */
int32_t ui_component_create_panel(ui_context_t* ctx);
int32_t ui_component_create_row(ui_context_t* ctx);
int32_t ui_component_create_label(ui_context_t* ctx);
int32_t ui_component_create_button(ui_context_t* ctx);
int32_t ui_component_create_checkbox(ui_context_t* ctx);
int32_t ui_component_create_text_input(ui_context_t* ctx);
int32_t ui_component_create_scroll_view(ui_context_t* ctx);
int32_t ui_component_create_list_view(ui_context_t* ctx);
int32_t ui_component_create_tree_view(ui_context_t* ctx);
int32_t ui_component_create_dropdown(ui_context_t* ctx);
int32_t ui_component_create_menu_bar(ui_context_t* ctx);
int32_t ui_component_create_breadcrumb(ui_context_t* ctx);
int32_t ui_component_create_menu_item(ui_context_t* ctx);
/* A CANVAS, whose content the application paints (ui_component_set_canvas). */
int32_t ui_component_create_canvas(ui_context_t* ctx);
/* A SLIDER over 0..0 until ui_slider_set_range gives it a range. */
int32_t ui_component_create_slider(ui_context_t* ctx);

/* Set the label of a text-bearing component (LABEL, BUTTON, TEXT_INPUT,
 * CHECKBOX, DROPDOWN, MENU_ITEM). A NULL `text` clears it to the empty string.
 * Silently does nothing for an unknown id, and silently ignores an allocation
 * failure. Does not mark the context dirty — call ui_mark_dirty() to repaint.
 *
 * FIXME: no type check happens (see ui_component_set_text_owned), so calling
 * this on a LIST_VIEW, TREE_VIEW, SCROLL_VIEW or MENU_BAR corrupts that
 * component's data instead of failing. */
void ui_component_set_text(ui_context_t* ctx, int32_t id, const char* text);

/* Draw component `id`'s text, and that of every descendant that sets no face of
 * its own, in `font_id` (FONT_ID_*, font_ipc.h) at `font_px` pixels. Either may
 * be 0 to take that part from the parent, so a subtree can change only its
 * size. On the root it sets the face of the whole window. The face is opened on
 * first use (ui_font_face); until it is, text in it is a missing run like any
 * other, and a face the font service refuses falls back to the window's own
 * font. Returns 0, or -1 for an unknown id or a negative argument. Does not
 * mark the context dirty. */
int32_t ui_component_set_font(ui_context_t* ctx, int32_t id, int32_t font_id, int32_t font_px);

/* The face component `c`'s text is drawn in: its own font_id and font_px, each
 * taken from the nearest ancestor that sets it when 0, and from the window's
 * own font (FONT_ID_ROBOTO at ctx->font_px) past the root. NULL means the
 * window's own font, which is also what an unresolvable face (no memory for
 * its record) draws in. Text helpers take the result as is
 * (ui_draw_text_in, ui_measure_text_in, ui_face_px, ui_face_ascent). */
const ui_font_face_t* ui_component_face(ui_context_t* ctx, const ui_component_t* c);

/* Create a child MENU_ITEM under parent_id with the given text.
 * Returns the new child's component id, or -1 on failure.
 * Equivalent to create_menu_item + set_text + append_child. */
int32_t ui_menu_item_add_item(ui_context_t* ctx, int32_t parent_id, const char* text);

/* Give MENU_ITEM `id` the icon `icon` (a UI_ICON_* value, a registered vector
 * icon, or UI_ICON_NONE to remove it), drawn UI_MENU_ICON_PX square before its
 * label in its parent's popup. A popup in which any row has an icon indents
 * every label past the icon column, so labels stay aligned. Font icons are
 * tinted in the popup's muted text color; vector icons draw as registered.
 * Does nothing for another kind or an unknown id. */
void ui_menu_item_set_icon(ui_context_t* ctx, int32_t id, uint32_t icon);

/* Give MENU_ITEM `id` the badge `badge` (UI_BADGE_*, UI_BADGE_NONE to remove
 * it), drawn UI_MENU_ICON_PX square at the right end of its row in its
 * parent's popup, left of the sub-menu arrow when it has one. Does nothing for
 * a value that is not a UI_BADGE_*, another kind or an unknown id. */
void ui_menu_item_set_badge(ui_context_t* ctx, int32_t id, uint32_t badge);

/* Install the click callback on any component kind and mark it clickable, so it
 * starts answering hit-tests. `user` is stored verbatim and handed back to the
 * callback; libui neither copies nor frees it, so it must outlive the context.
 * A NULL `cb` clears the callback but still leaves the component clickable.
 * Does nothing for an unknown id. */
void ui_component_set_button_action(ui_context_t* ctx, int32_t id, ui_button_click_cb_t cb,
                                    void* user);

/* Install the row-activation callback, fired on a left double-click over a row.
 * Accepts LIST_VIEW and TREE_VIEW only; any other kind (or an unknown id) is
 * silently ignored rather than reinterpreting its data. */
void ui_component_set_list_view_activate_action(ui_context_t* ctx, int32_t id,
                                                ui_list_view_item_cb_t cb, void* user);

/* Install the select callback, fired by a left press on a row of a LIST_VIEW
 * or TREE_VIEW after the row became the selection (a single click; activation
 * is the double click). Other kinds are silently ignored. */
void ui_component_set_list_view_select_action(ui_context_t* ctx, int32_t id,
                                              ui_list_view_item_cb_t cb, void* user);

/* Install a BREADCRUMB's segment callback and its presentation: the root icon
 * (0: UI_ICON_HARD_DRIVE), the color of every segment but the deepest (0:
 * fg_color) and the hover fill (0: none). Returns 0, or -1 for another kind or
 * an unknown id. */
int32_t ui_component_set_breadcrumb_action(ui_context_t* ctx, int32_t id, ui_breadcrumb_cb_t cb,
                                           void* user, uint32_t root_icon, uint32_t muted_fg,
                                           uint32_t hover_bg);

/* Install the secondary-click callback, fired on a right click over a row.
 * Accepts LIST_VIEW and TREE_VIEW only; other kinds are silently ignored. */
void ui_component_set_list_view_secondary_click_action(ui_context_t* ctx, int32_t id,
                                                       ui_list_view_item_cb_t cb, void* user);

/* Set a CHECKBOX's state; any non-zero `checked` stores 1. Type-checked: a
 * non-CHECKBOX id does nothing. Does not mark the context dirty. */
void ui_component_set_checked(ui_context_t* ctx, int32_t id, int32_t checked);

/* Read a CHECKBOX's state: 1 when checked, 0 when unchecked and also 0 for
 * NULL, a non-CHECKBOX component or missing data — the two cases are not
 * distinguishable. Unlike the setters this takes the component pointer, so it
 * is usable from inside a callback that already resolved it. */
int32_t ui_component_get_checked(const ui_component_t* c);

/* Append an entry to a collection component. Accepts LIST_VIEW, TREE_VIEW,
 * DROPDOWN — which store a copy of `item` in their flat list and return its
 * zero-based index — and MENU_ITEM, which instead creates a child MENU_ITEM and
 * returns that child's component id (see the note below). Returns -1 for any
 * other kind, an unknown id, a NULL `item`, or a failed allocation.
 *
 * The caller keeps ownership of `item`; the copy is freed by
 * ui_component_collection_clear() or by the component's destroy_data. */
int32_t ui_component_list_append(ui_context_t* ctx, int32_t id, const char* item);

/* Replace the text of row `index` of a LIST_VIEW, TREE_VIEW or DROPDOWN with a
 * copy of `item`, keeping the selection, the scroll offset and the row's icon.
 * Returns 0, or -1 for another kind, an unknown id, an index outside the rows,
 * a NULL item or a failed allocation (the row keeps its text). */
int32_t ui_component_list_set_item(ui_context_t* ctx, int32_t id, int32_t index, const char* item);

/* Append a row to a TREE_VIEW at indentation level `depth` (negative depths are
 * stored as 0). Returns the row index, or -1 for a non-TREE_VIEW id or a failed
 * allocation. The depth array is grown to match the item array, so a failure
 * here can leave the row appended without its depth recorded. */
int32_t ui_component_tree_append(ui_context_t* ctx, int32_t id, const char* item, int32_t depth);

/* Free every item of a LIST_VIEW, TREE_VIEW or DROPDOWN and reset the selection
 * to -1; for the two scrolling kinds the scroll offset and range are reset too.
 * The items array itself is kept for reuse, so the capacity survives. Other
 * kinds (including MENU_ITEM, whose entries are child components) and unknown
 * ids are ignored. A TREE_VIEW's depth array is not cleared — stale depths are
 * overwritten as rows are appended again. */
/* Select row `index` of a LIST_VIEW or TREE_VIEW from code (no callback
 * fires) and scroll the least that shows it whole, against the bounds of the
 * last layout. -1 clears the selection where the style keeps none
 * (keep_unselected; the next layout selects row 0 otherwise). Returns 0, or -1
 * for another kind, an unknown id or an index outside the rows. */
int32_t ui_component_list_select(ui_context_t* ctx, int32_t id, int32_t index);

void ui_component_collection_clear(ui_context_t* ctx, int32_t id);

/* Give a BUTTON an icon (UI_ICON_*, UI_ICON_NONE to remove it) drawn at
 * `icon_px` in the button's fg_color, and a hover fill (`hover_bg`, 0 for
 * none). Returns 0, or -1 for another kind or an unknown id. */
int32_t ui_component_set_button_icon(ui_context_t* ctx, int32_t id, uint32_t icon, int32_t icon_px,
                                     uint32_t hover_bg);

/* Set how a LIST_VIEW or TREE_VIEW draws its rows (ui_row_style_t; a zeroed
 * style is the classic look, ui_row_style_modern() the flat preset). The style
 * is copied. Returns 0, or -1 for any other kind or an unknown id. */
int32_t ui_component_set_row_style(ui_context_t* ctx, int32_t id, const ui_row_style_t* style);

/* Row `index` of a LIST_VIEW or TREE_VIEW as the window shows it, in window
 * coordinates with the scroll applied, into `out`: 1 when the row lies at
 * least partly inside the view's rows area, 0 when it is scrolled out of sight
 * or past the rows, -1 for another kind or an unknown id. Valid for the last
 * layout (ui_loop_drain); the inverse of what a pointer press resolves to a
 * row. */
int32_t ui_component_list_row_rect(ui_context_t* ctx, int32_t id, int32_t index, ui_rect_t* out);

/* The icon record of row `index` of LIST_VIEW or TREE_VIEW `id`, the icon
 * array grown to the rows' capacity first. NULL for another kind, an unknown
 * id, an index outside the rows, or a failed allocation. */
ui_row_icon_t* ui_list_row_icon(ui_context_t* ctx, int32_t id, int32_t index);

/* Give row `index` of a LIST_VIEW or TREE_VIEW the icon `icon` (UI_ICON_*,
 * UI_ICON_NONE for none) in `color` (0: the style's icon_fg). Icons are drawn
 * only when the view's style has an icon column (icon_px > 0). Cleared with the
 * rows by ui_component_collection_clear(). Returns 0, or -1 for another kind,
 * an unknown id, an index outside the rows, or a failed allocation. */
int32_t ui_component_list_set_icon(ui_context_t* ctx, int32_t id, int32_t index, uint32_t icon,
                                   uint32_t color);

/* Give row `index` of a LIST_VIEW or TREE_VIEW the badge `badge` (UI_BADGE_*,
 * UI_BADGE_NONE for none), drawn over the row's icon square as
 * ui_draw_icon_badged draws it -- the trust mark bottom-right, the link arrow
 * bottom-left -- when the view's style has an icon column, with or without an
 * icon. Cleared with the rows by ui_component_collection_clear().
 * Returns 0, or -1 for a value that is not a UI_BADGE_*, another kind, an
 * unknown id, an index outside the rows, or a failed allocation. */
int32_t ui_component_list_set_badge(ui_context_t* ctx, int32_t id, int32_t index, uint32_t badge);

/* Give a LIST_VIEW `count` columns under a header row (count 0 removes them).
 * The array and the titles are copied; each item's text is then split at '\t'
 * into one cell per column. Returns 0, or -1 for another kind, an unknown id or
 * a failed allocation (the view keeps its previous columns). */
int32_t ui_list_view_set_columns(ui_context_t* ctx, int32_t id, const ui_list_column_t* columns,
                                 int32_t count);

/* Length in bytes (not code points) of a text-bearing component's string,
 * excluding the terminator. Returns 0 for NULL or missing data.
 *
 * Valid only for the kinds whose data starts with ui_text_data_t (LABEL,
 * BUTTON, TEXT_INPUT, CHECKBOX, DROPDOWN, MENU_ITEM); like the setter it does
 * not check the type, so any other kind yields a misread field. */
int32_t ui_component_text_len(const ui_component_t* c);

/* The text of a TEXT_INPUT, LABEL or MENU_ITEM ("" when it has none), or NULL
 * for another kind or an unknown id. The string belongs to the component and
 * is valid until its text next changes. */
const char* ui_component_get_text(ui_context_t* ctx, int32_t id);

/* Install a TEXT_INPUT's submit action, fired by Enter (libui_text_input.h).
 * Unlike ui_component_set_button_action this leaves the field unclickable, so
 * a click only focuses it. Returns 0, or -1 for another kind. */
int32_t ui_component_set_submit_action(ui_context_t* ctx, int32_t id, ui_button_click_cb_t cb,
                                       void* user);

/* --- Requests ------------------------------------------------------------- */

/* Send `opcode` to the compositor from the event endpoint as an intent on the
 * window's loop; `on_reply` runs with the reply. Returns 0, or the status of
 * the send that failed (wasmos_sys_intent_send): WASMOS_FULL when the
 * compositor's queue is full, WASMOS_ERR_LIBSYS_INTENT_TABLE_FULL when every
 * intent slot of the loop is pending, or the kernel's refusal of the send. */
int32_t ui_gfx_request(ui_context_t* ctx, int32_t opcode, int32_t arg0, int32_t arg1, int32_t arg2,
                       int32_t arg3, void (*on_reply)(void* user, const wasmos_ipc_message_t* msg));

/* The compositor's verdict in a reply: arg0 (a packed abi/errors.yaml code) for
 * GFX_IPC_RESP and GFX_IPC_ERROR, WASMOS_ERR_GFX_NO_REPLY for any other
 * message, which is a protocol fault rather than an answer. */
int32_t ui_gfx_status(const wasmos_ipc_message_t* msg);

/* --- Opening the window --------------------------------------------------- */

/* ui_open() failed at a step: the window is unusable. on_ready reports the
 * step's own code, and close_requested ends ui_run(). */
void ui_open_fail(ui_context_t* ctx, int32_t status);

/* The font's ascent arrived (or could not be had): the window is ready. A
 * refused GET_METRICS does not fail the open; text is then placed with an
 * estimate (Roboto's ascent is about 0.79 of its pixel height). */
void ui_on_font_metrics(void* user, const wasmos_ipc_message_t* reply);

void ui_on_font_open(void* user, const wasmos_ipc_message_t* reply);

void ui_open_font(ui_context_t* ctx);

/* --- The surface exchange -------------------------------------------------- */

/* First attaches a window resized during the open may refuse before the open
 * fails: each asks for the spec afresh, so only a window resized faster than
 * a round trip, this many times running, exhausts them. */
#define UI_SURFACE_REFUSALS_MAX 8
/* One chain serves the first surface and every resize: GET_SURFACE_SPEC, then
 * acquire + borrow + map a buffer of that size, then ATTACH_SURFACE. The
 * previous surface is withdrawn only after a present of its successor has
 * succeeded (DETACH is refused while a surface is still the window's current
 * buffer), and released once the DETACH is answered: releasing under a live
 * borrow would leave the compositor reading revoked frames, and its mapping
 * is one of the compositor's capped borrowed mappings (ND_BORROW_PER_OWNER_MAX
 * per native service). A resize that arrives
 * while a chain is in flight is remembered and started when it ends. */

void ui_surface_release(int32_t buffer_id);

/* Queue an attached surface for withdrawal. Without memory for its record the
 * surface is released at once: the compositor then holds a mapping of revoked
 * pages until the window ends, which costs it one of its capped mappings but
 * not correctness. */
void ui_surface_retire(ui_context_t* ctx, int32_t buffer_id);

void ui_surface_retired_free(ui_context_t* ctx, ui_retired_surface_t* r);

void ui_on_retired_detach(void* user, const wasmos_ipc_message_t* reply);

/* Send DETACH_SURFACE for every retired surface that has none in flight. A
 * surface whose DETACH cannot be sent is released at once. */
void ui_surface_detach_retired(ui_context_t* ctx);

void ui_surface_end(ui_context_t* ctx);

void ui_surface_failed(ui_context_t* ctx, int32_t status);

/* Make the prepared pair the window's surfaces: new_* becomes the back
 * surface the next frame is drawn into, new_back_* (when it was had) the
 * other. The pair it replaces is retired. */
void ui_surface_install(ui_context_t* ctx);

/* Acquire, lend READ and map one surface of the size GET_SURFACE_SPEC gave
 * (pixels, then the damage list), writing its ids and offset. Returns 0, or
 * the failing call's packed status with nothing left held. */
int32_t ui_surface_make(ui_context_t* ctx, int32_t* buffer_id, int32_t* borrow_id, int32_t* mapped);

/* The second surface of the pair is attached, or could not be had: either
 * way the pair is installed (without a second surface the window draws into
 * its one surface, as a single-buffered window would). */
void ui_on_surface_back_attach(void* user, const wasmos_ipc_message_t* reply);

void ui_on_surface_attach(void* user, const wasmos_ipc_message_t* reply);

void ui_on_surface_spec(void* user, const wasmos_ipc_message_t* reply);

/* Start a surface exchange for a w x h window, or remember the size when one
 * is already in flight. */
void ui_surface_start(ui_context_t* ctx, int32_t w, int32_t h);

/* --- Opening: the steps before the surface ---------------------------------- */

void ui_on_window_move(void* user, const wasmos_ipc_message_t* reply);

void ui_on_window_flags(void* user, const wasmos_ipc_message_t* reply);

void ui_on_open_flags(void* user, const wasmos_ipc_message_t* reply);

void ui_on_window_create(void* user, const wasmos_ipc_message_t* reply);

void ui_open_create(ui_context_t* ctx);

void ui_on_display_info(void* user, const wasmos_ipc_message_t* reply);

/* Both services are known: start creating the window. */
void ui_open_services_bound(ui_context_t* ctx);

void ui_on_gfx_bound(void* user, wasmos_sys_svc_watch_t* watch, int32_t endpoint);

/* A service watch ended on its own (a refused subscription or lookup): the
 * window cannot open. The other watch is stopped and the open fails once. */
void ui_on_watch_failed(void* user, wasmos_sys_svc_watch_t* watch, int32_t status);

void ui_on_font_bound(void* user, wasmos_sys_svc_watch_t* watch, int32_t endpoint);

/* --- Title ------------------------------------------------------------------ */

void ui_on_title_set(void* user, const wasmos_ipc_message_t* reply);

/* Send the latest title asked for, once the window exists and no title request
 * is in flight. */
void ui_title_pump(ui_context_t* ctx);

/* Set the window title shown in the compositor chrome and task list. Returns
 * WASMOS_ERR_NONE once the title is recorded, or WASMOS_ERR_GFX_INVALID for a
 * title that is empty or longer than 47 bytes (the limit is a refusal, not a
 * truncation). The request is sent when the window exists and no earlier title
 * is in flight; a title set again meanwhile replaces it, and only the latest is
 * sent. Never blocks. */
int32_t ui_window_set_title(ui_context_t* ctx, const char* title);

/* --- Window requests ---------------------------------------------------------- */

void ui_on_window_request(void* user, const wasmos_ipc_message_t* reply);

/* Send a request about the open window to the compositor; the compositor
 * handles one endpoint's requests in order, so several sent in a row apply in
 * that order. Returns 0, WASMOS_ERR_GFX_INVALID before the window exists, or
 * the status it could not be sent with (ui_gfx_request). The answer is not
 * reported: these only fail for a window that is gone. */
int32_t ui_window_request(ui_context_t* ctx, int32_t opcode, int32_t arg1);

void ui_on_window_position(void* user, const wasmos_ipc_message_t* reply);

/* Ask where the window's content is on screen (GFX_IPC_GET_WINDOW_POSITION):
 * `cb` is called from the window's loop with the compositor's status and the
 * screen position of the content's top-left pixel, to which window coordinates
 * are relative. One question at a time: WASMOS_ERR_GFX_BUSY while one is in
 * flight, WASMOS_ERR_GFX_INVALID before the window exists or for a NULL `cb`,
 * the status it could not be sent with (ui_gfx_request); `cb` is called only after
 * WASMOS_ERR_NONE. The answer is the position when the compositor served it. */
int32_t ui_window_locate(ui_context_t* ctx,
                         void (*cb)(ui_context_t* ctx, int32_t status, int32_t x, int32_t y,
                                    void* user),
                         void* user);

/* Replace the window's GFX_WINDOW_FLAG_* flags (INVISIBLE hides it). */
int32_t ui_window_set_flags(ui_context_t* ctx, uint32_t flags);

/* Hear the compositor's GFX_EVENT_SPACES for this window: `cb` (NULL stops)
 * gets the active space's position and the number of spaces after every
 * change. Only a GFX_WINDOW_FLAG_ALL_SPACES window is sent the event. */
void ui_window_on_spaces(ui_context_t* ctx,
                         void (*cb)(ui_context_t* ctx, int32_t active, int32_t count, void* user),
                         void* user);

/* Make the window transient for compositor window `parent_window_id` (0
 * clears): centred over it, kept above it, and taking its focus while visible
 * (GFX_IPC_SET_WINDOW_PARENT). Another process's window must have allowed this
 * process (ui_window_allow_transient). */
int32_t ui_window_set_parent(ui_context_t* ctx, int32_t parent_window_id);

/* Let the process owning `endpoint` make its windows transient for this one
 * (GFX_IPC_ALLOW_TRANSIENT; 0 withdraws): what an app grants a dialog
 * service before it asks it for a dialog. */
int32_t ui_window_allow_transient(ui_context_t* ctx, int32_t endpoint);

/* Raise the window and give it the keyboard. */
int32_t ui_window_focus(ui_context_t* ctx);

/* --- Events ------------------------------------------------------------------ */

void ui_on_gfx_event(void* user, const gfx_event_record_t* ev);

/* A peer ended (doc 09, "Peer Hangup"): the compositor or the font service
 * takes the window with it; any other endpoint is the app's to handle. */
void ui_on_hangup(void* user, const wasmos_ipc_message_t* msg);

/* --- ui_open ------------------------------------------------------------------- */

/* The part of opening a window that has nothing to do with where it runs:
 * zero the context, fill in what ui_open*() asked for and create the root
 * component, so the app can build its tree at once. */
int32_t ui_ctx_setup(ui_context_t* ctx, int32_t proc_endpoint, int32_t width, int32_t height,
                     int32_t kind, uint32_t window_flags, ui_ready_cb_t on_ready, void* user);

/* A window of its own: its own endpoint and loop, and its own lookups of the
 * gfx and font services. */
int32_t ui_open_common(ui_context_t* ctx, int32_t proc_endpoint, int32_t width, int32_t height,
                       int32_t kind, uint32_t window_flags, ui_ready_cb_t on_ready, void* user);

/* Start opening a `width` x `height` libui window and return at once. The
 * context is zeroed and its root PANEL created immediately, so the app builds
 * its component tree right away; nothing is drawn until the window is ready.
 * The rest runs on the window's loop (ui_run / ui_pump): await the gfx and font
 * services, CREATE_WINDOW, attach a surface, open the font. `on_ready` (may be
 * NULL) runs once with WASMOS_ERR_NONE when the window can be drawn, or with
 * the packed code of the step that failed, after which close_requested is set.
 * A window that opens also announces the process ready (proc_notify_ready).
 * `proc_endpoint` is the process-manager endpoint from startup arg 0.
 *
 * Returns 0, or -1 when the context could not be set up at all (no endpoint,
 * no memory), in which case on_ready never runs; ui_destroy() still applies. */
int32_t ui_open(ui_context_t* ctx, int32_t proc_endpoint, int32_t width, int32_t height,
                ui_ready_cb_t on_ready, void* user);

/* ui_open() for a window created with GFX_WINDOW_FLAG_* `flags` set before
 * anything of it is shown: a window opened INVISIBLE (a dialog that waits for
 * its first request) is never seen until ui_window_set_flags clears it. */
int32_t ui_open_with_flags(ui_context_t* ctx, int32_t proc_endpoint, int32_t width, int32_t height,
                           uint32_t flags, ui_ready_cb_t on_ready, void* user);

/* ui_open() for the system menu bar: a window the full display width by 28 px,
 * pinned to the top-left and marked TOPMOST | NO_CHROME | NO_TASK_LIST, so it
 * is not itself a manageable window. The root is a MENU_BAR (horizontal
 * layout) rather than a PANEL, and the font is 13 px instead of 14. Only one
 * menu bar makes sense per display; nothing here enforces that. */
int32_t ui_open_menu_bar(ui_context_t* ctx, int32_t proc_endpoint, ui_ready_cb_t on_ready,
                         void* user);

/* The window's event loop: register an app's own message handlers on it and
 * send the app's own requests from it as intents (their source endpoint is
 * ctx->event_endpoint). libui owns the handlers for GFX_IPC_EVENTS_PENDING,
 * WASMOS_IPC_HANGUP (see ctx->on_hangup) and the service-name events. */
wasmos_sys_event_loop_t* ui_loop(ui_context_t* ctx);

/* --- Several windows on one loop (ui_app_t) ------------------------------------ */

/* The app window an event is for: the one whose window id it names (arg0), or
 * the one owning the menu popup it names. NULL when none does. */
ui_context_t* ui_app_window_for(ui_app_t* app, int32_t window_id);

void ui_app_on_gfx_event(void* user, const gfx_event_record_t* ev);

/* A hangup concerns every window: the compositor or the font service ending
 * takes them all; any other endpoint reaches each window's on_hangup. */
void ui_app_on_hangup(void* user, const wasmos_ipc_message_t* msg);

/* Both services are bound: every window still waiting for them goes on. */
void ui_app_services_ready(ui_app_t* app);

void ui_app_on_gfx_bound(void* user, wasmos_sys_svc_watch_t* watch, int32_t endpoint);

void ui_app_on_font_bound(void* user, wasmos_sys_svc_watch_t* watch, int32_t endpoint);

void ui_app_on_watch_failed(void* user, wasmos_sys_svc_watch_t* watch, int32_t status);

/* Set up an app for several windows on one loop: an endpoint of its own, the
 * loop on it with libui's EVENTS_PENDING and HANGUP handlers, and the watches that
 * find the gfx and font services. `proc_endpoint` is the process-manager
 * endpoint from startup arg 0. Returns 0, or -1 when the endpoint, a handler
 * slot or a watch could not be had. */
int32_t ui_app_init(ui_app_t* app, int32_t proc_endpoint);

/* Open a window of `app` (ui_app_open, ui_app_open_menu_bar): it runs on the
 * app's loop and endpoint, its events are told from the app's other windows by
 * the window id each names, and it waits for the app's lookups of the gfx and
 * font services rather than making its own. Close it with ui_destroy(); the
 * app goes on. Returns 0, or -1 when the context could not be set up. */
int32_t ui_app_open_common(ui_app_t* app, ui_context_t* ctx, int32_t width, int32_t height,
                           int32_t kind, uint32_t flags, ui_ready_cb_t on_ready, void* user);

int32_t ui_app_open(ui_app_t* app, ui_context_t* ctx, int32_t width, int32_t height, uint32_t flags,
                    ui_ready_cb_t on_ready, void* user);

/* ui_open_menu_bar() for a window of `app`: the system menu bar beside the
 * app's other windows (the workbench's bar and its launch confirmation). */
int32_t ui_app_open_menu_bar(ui_app_t* app, ui_context_t* ctx, ui_ready_cb_t on_ready, void* user);

/* A desktop window of `app`: the size of the display, pinned to the top-left
 * and marked BOTTOM | NO_CHROME | NO_TASK_LIST, so it lies below every other
 * window and is not itself a manageable one (docs/architecture/20-graphics-
 * framebuffer-and-compositor.md, "Workbench"). The root is a PANEL without
 * padding in the compositor's background color. The size is the display's
 * when the window opens. */
int32_t ui_app_open_desktop(ui_app_t* app, ui_context_t* ctx, ui_ready_cb_t on_ready, void* user);

/* The app's loop: where an app registers its own handlers and sends its own
 * requests (from app->endpoint). libui owns EVENTS_PENDING, HANGUP and the
 * service-name events on it. */
wasmos_sys_event_loop_t* ui_app_loop(ui_app_t* app);

/* Tear the context down without waiting for anyone: detach and release the
 * surfaces (current and retiring, release one still being prepared), the title buffer and the
 * font scratch buffers, empty the text cache, forget the icon faces and the vector icons, stop the
 * service watches, free every component's data through its destroy_data (or plain free() when it
 * has none), free the pool, and zero the context. A window that ui_run() has not already destroyed
 * (its close chain) is sent DESTROY_WINDOW without waiting for the answer. Safe on a NULL pointer,
 * on a partially opened context and when called twice. Menu-item popups still open are destroyed
 * with their component (ui_menu_item_destroy_data()). */
/* Free component `c`'s component_data through its kind's destroy_data, or
 * free() for a kind without one, and clear the pointer. A MENU_ITEM's
 * destroy_data also ends its popup. */
void ui_component_free_data(ui_component_t* c);

/* Remove every child of `parent_id`, and their descendants, from the window:
 * each one's data is freed (a menu item's popup ends with it), its slot is
 * left for the next ui_component_alloc(), and its id no longer resolves. The
 * window's references to a removed component (keyboard focus, default focus,
 * pointer capture, scroll target, hover) are cleared. Does nothing for an
 * unknown id. A rebuilt list of entries -- a menu whose entries change, like a
 * context menu's -- removes the old ones this way and adds the new. */
void ui_component_remove_children(ui_context_t* ctx, int32_t parent_id);

/* Whether an intent's `user` is `ctx` or something of its that dies with it: a
 * font face or a retired surface record. (A menu item cancels its own popup's
 * requests when it is destroyed, and a popup teardown record does not depend
 * on the window.) */
int ui_intent_belongs_to(const ui_context_t* ctx, const void* user);

/* An app window going: its requests in flight on the app's shared loop must
 * not resolve against a context that is zeroed (and may be reopened for the
 * next window) or records that are freed. */
void ui_app_cancel_window_intents(ui_context_t* ctx);

void ui_destroy(ui_context_t* ctx);

/* Non-zero when (x, y) is inside `r`, treating the left/top edges as inside and
 * the right/bottom edges as outside. An empty rect contains nothing. */
int32_t ui_point_in_bounds(int32_t x, int32_t y, ui_rect_t r);

/* The component headers, after the core types they use. */
#include "wasmos/libui_label.h"
#include "wasmos/libui_row.h"
#include "wasmos/libui_button.h"
#include "wasmos/libui_checkbox.h"
#include "wasmos/libui_text_input.h"
#include "wasmos/libui_list_view.h"
#include "wasmos/libui_tree_view.h"
#include "wasmos/libui_dropdown.h"
#include "wasmos/libui_scroll_view.h"
#include "wasmos/libui_menu_bar.h"
#include "wasmos/libui_menu_item.h"
#include "wasmos/libui_breadcrumb.h"
#include "wasmos/libui_canvas.h"
#include "wasmos/libui_slider.h"

/* Register the vtable implementations owned by the component headers. Called
 * from ui_open / ui_open_menu_bar before any component is created; an unset
 * entry means the core's generic behaviour applies for that component kind. */
void ui_init_component_ops(void);

/* Lay out `parent_id`'s children and recurse into theirs. When the parent's
 * kind registered a layout op, that op takes over completely; otherwise
 * children are stacked top to bottom inside the parent's padding, each taking
 * the full inner width and its own preferred_h (floored at 8 px), separated by
 * gap_px. The parent's own bounds are an input, never modified here, and
 * children may be laid out past the parent's bottom edge — clipping, not
 * layout, keeps them inside. */
void ui_layout_vertical(ui_context_t* ctx, int32_t parent_id);

/* Paint one component and, for most kinds, its subtree.
 *
 * The pass is: shift the component's bounds up by `offset_y` (the accumulated
 * scroll offset of the enclosing scroll views), fill that rectangle with
 * bg_color, run the kind's render op, then — unless the kind paints its own
 * children — stroke the generic border and recurse into the children with the
 * same clip and offset. Nothing is drawn outside `clip`, which callers intersect
 * as they descend, and nothing is drawn at all without a mapped framebuffer.
 *
 * Draw order is parent first, then children in sibling order, so a later
 * sibling overdraws an earlier one where they overlap. */
void ui_render_component_clip(ui_context_t* ctx, int32_t id, ui_rect_t clip, int32_t offset_y);

/* Render a subtree against the whole window: ui_render_component_clip() with
 * the clip set to the full framebuffer and no scroll offset. */
void ui_render_component(ui_context_t* ctx, int32_t id);

/* Deepest-last-child-first hit test over the subtree rooted at `id`, returning
 * the component id under (x, y) or -1 when nothing matches. Children are tried
 * in sibling order and the first hit wins, so an earlier sibling shadows a
 * later one where they overlap — the opposite of the paint order. A component
 * answers if its popup_contains op says so, or if the point is inside its
 * bounds; hidden and retired components have stale or zero bounds and are
 * matched or missed accordingly. */
int32_t ui_find_component_at(ui_context_t* ctx, int32_t id, int32_t x, int32_t y);

/* Like ui_find_component_at() but only SCROLL_VIEW, LIST_VIEW and TREE_VIEW
 * answer, and only on their own bounds — popups are not consulted. Used to pick
 * the component a drag scrolls. Returns -1 when the point is over nothing
 * scrollable. */
int32_t ui_find_scrollable_at(ui_context_t* ctx, int32_t id, int32_t x, int32_t y);

/* Like ui_find_component_at() but restricted to the row-bearing kinds:
 * LIST_VIEW and TREE_VIEW on their bounds, plus any component whose
 * popup_contains op claims the point. Used to route presses, double-clicks and
 * right-clicks to row handlers. Returns -1 when nothing matches. */
int32_t ui_find_list_view_at(ui_context_t* ctx, int32_t id, int32_t x, int32_t y);

/* The deepest component at (x, y) whose kind captures the pointer (its ops
 * have handle_pointer_drag: SLIDER), or -1. */
int32_t ui_find_draggable_at(ui_context_t* ctx, int32_t id, int32_t x, int32_t y);

/* Move the row hover to the LIST_VIEW / TREE_VIEW under the pointer, or clear
 * it when `inside` is 0 (the pointer left the window's reach). Only views whose
 * style has a hover_bg track it; a change marks the window dirty. */
void ui_rows_track_hover(ui_context_t* ctx, int32_t inside);

/* Find the component that should receive a click at (x, y): one the application
 * marked clickable, one whose popup_contains op claims the point, or a DROPDOWN
 * or MENU_ITEM on its own bounds regardless of the clickable flag. Returns -1
 * when the click misses everything, which the event loop treats as an
 * outside-click and uses to close open dropdowns. */
int32_t ui_find_clickable_at(ui_context_t* ctx, int32_t id, int32_t x, int32_t y);

/* Move the hover to the BUTTON or BREADCRUMB under the pointer, or clear it
 * when `inside` is 0. Only a button with a hover_bg draws one; a breadcrumb
 * tracks the segment under the pointer when it has a hover_bg. A change marks
 * the window dirty. */
void ui_button_track_hover(ui_context_t* ctx, int32_t inside);

/* Dispatch one window event, as GFX_IPC_FETCH_EVENTS delivers it, into the UI.
 *
 * Returns UI_MSG_CONSUMED for anything libui handled, UI_MSG_IGNORED for an
 * event kind libui does not act on, and UI_MSG_ERROR for a NULL argument.
 *
 * Never blocks — the window's event pump (wasmos/gfx_events.h) does the
 * fetching. Handling an event can call application callbacks, open or close
 * popup windows (compositor requests sent as intents on the window's loop),
 * and start a surface exchange on a RESIZE. Events for a window id that is neither this window nor
 * one of its popups are consumed and dropped.
 *
 * Pointer and focus events are routed to a menu popup first when any popup is
 * open, by window id for pointer events and by focus ownership otherwise, so
 * popup coordinates are never hit-tested against the bar window's tree. */
int32_t ui_loop_handle_event(ui_context_t* ctx, const gfx_event_record_t* ev);

void ui_on_present(void* user, const wasmos_ipc_message_t* reply);

/* Repaint if the tree is dirty and present the frame: sync menu popup windows,
 * lay out, render into the shared buffer, and send PRESENT_WINDOW as an intent.
 * Never blocks. Does nothing (and keeps the window dirty) while the window is
 * not open yet, a surface exchange is under way, or the previous present is
 * still unanswered; ui_on_present lets the next one through.
 *
 * A frame in which text the cache does not hold yet was drawn is held back for
 * up to UI_TEXT_HOLD_TICKS, so a window does not flash its labels in: the
 * missing runs are being fetched, each arrival marks the window dirty, and the
 * loop wakes at least every 20 ms (poll_timeout_ms) to check the deadline.
 * After it, the frame is presented with what it has.
 *
 * A PRESENT_WINDOW refused for want of room -- WASMOS_FULL from the
 * compositor's queue, WASMOS_ERR_LIBSYS_INTENT_TABLE_FULL from the window's
 * loop -- leaves the frame owed, and the loop wakes at least every 20 ms to send
 * it again, for as long as the refusal lasts; both clear as answers are taken,
 * and the compositor's end (WASMOS_IPC_HANGUP) ends the run. An app's own clock
 * on the loop (poll_timeout_ms and on_timeout, libsys.h) stays as the app set
 * it: a hold or an owed present only shortens the wait while any window of the
 * loop owes a frame, and the last one sent restores it. Returns 0; the status
 * of a present refused for any other reason; or -1 for a NULL context or a
 * missing root. */
/* Settle a menu popup's focus loss seen during this pass: dismiss the whole
 * menu unless one of its popups holds the focus now (the press that took it
 * landed inside the menu). Called by ui_loop_drain() before it repaints. */
void ui_menu_resolve_focus_loss(ui_context_t* ctx);

int32_t ui_loop_drain(ui_context_t* ctx);

/* Handle every message already queued on the window's loop, then repaint
 * (ui_loop_drain); never parks. For an app that owns its own outer wait (a
 * select set over several endpoints, a periodic tick) with ctx->event_endpoint
 * among what it waits on. Returns ui_loop_drain()'s result. While a frame is
 * held for text or its present is owed, such an app should wake within
 * ui_ctx_loop(ctx)->poll_timeout_ms: the next pump sends it. */
int32_t ui_pump(ui_context_t* ctx);

/* ui_pump() for every window of `app`: handle what the app's loop has queued,
 * then repaint each window, without parking -- the caller owns the wait (the
 * app's loop select set, app->loop.select_id, holds the app endpoint and
 * whatever the caller added). A window whose close was requested stays until
 * the caller ui_destroy()s it. Returns 0, the status of the first window whose
 * repaint failed (ui_loop_drain), or -1 for a NULL app. */
int32_t ui_app_pump(ui_app_t* app);

void ui_on_window_destroyed(void* user, const wasmos_ipc_message_t* reply);

/* Run the window until it closes: repaint whenever it is dirty and park on its
 * loop between messages, so an idle window does not spin. On close (the
 * compositor's CLOSE_REQUEST, an app setting close_requested, or a failed
 * open) the window is destroyed through the loop and its surfaces detached,
 * waiting at most about two seconds for each step's answers. Returns 0 after a close,
 * WASMOS_PEER_GONE when the compositor or the font service ended, or what
 * ui_loop_drain() failed with (a present refused other than for want of room).
 * ui_destroy() frees the context afterwards. */
int32_t ui_run(ui_context_t* ctx);

#ifdef __cplusplus
}
#endif

#endif
