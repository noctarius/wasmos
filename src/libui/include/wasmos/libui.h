#ifndef WASMOS_LIBUI_H
#define WASMOS_LIBUI_H

/* libui — retained-mode widget toolkit for WASMOS guest apps.
 *
 * The whole toolkit is header-only static-inline C: including this header
 * compiles the implementation into the including translation unit, so there is
 * no libui object to link against. Component headers are included in the middle
 * of this file (after the core helpers they call, before the dispatchers that
 * call them); include order there is load-bearing.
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

/* Compile-time trace switch, defaulting to the build-wide WASMOS_TRACE (the
 * WASMOS_TRACE Kconfig option). Define UI_TRACE=1 before including this header to
 * force libui tracing on without turning it on tree-wide. */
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
 * `key` is the packed GFX_EVENT_KEY code; decode it with ui_key_char() /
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
    /* `key` is the packed GFX_EVENT_KEY code: decode it with ui_key_char() /
     * ui_key_scancode(), never compare it against a character directly. */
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

/* Indexed by ui_component_type_t; filled by ui_init_component_ops(), which is
 * defined once the component headers below have been included. */
static ui_component_ops_t ui_component_ops[UI_COMPONENT_SLIDER + 1];

/* Prototype so it can be called from ui_open / ui_open_menu_bar (defined after the component
 * includes). */
static inline void ui_init_component_ops(void);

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
 * the least recently drawn ready runs. An app whose heap is small defines a
 * lower budget before including this header. */
#ifndef UI_TEXT_CACHE_BYTES
#define UI_TEXT_CACHE_BYTES (256 * 1024)
#endif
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
    int32_t bytes; /* mask bytes held by ready runs */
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
    /* The loop's poll_timeout_ms the app had set when a frame began to be held
     * for text (its own clock); restored when the hold ends. */
    int32_t app_poll_timeout_ms;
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
};

/* The loop a window runs on: its app's when it was opened through
 * ui_app_open, else its own. */
static inline wasmos_sys_event_loop_t* ui_ctx_loop(ui_context_t* ctx) {
    return ctx->app ? &ctx->app->loop : &ctx->loop;
}

/* Whether a font call's status says the font service ended: its hangup ended
 * the call (WASMOS_PEER_GONE), or it had ended before the call and its endpoint
 * no longer exists -- WASMOS_NOENT from the send, or
 * WASMOS_ERR_XFER_BUFFER_INVALID_CONTEXT from lending it a buffer, since the
 * lender here is alive and only the grantee can be missing. */
static inline int ui_font_peer_gone(int32_t rc) {
    return rc == WASMOS_PEER_GONE || rc == WASMOS_NOENT ||
           rc == WASMOS_ERR_XFER_BUFFER_INVALID_CONTEXT;
}

/* The service behind this window ended (see ui_context_t.peer_gone). */
static inline void ui_peer_gone(ui_context_t* ctx) {
    ctx->peer_gone = 1;
    ctx->close_requested = 1;
}

/* Field extractors for the packed 32-bit payloads the compositor sends.
 * u16_lo/u16_hi split a pair of unsigned halves (RESIZE carries width, height);
 * i16_lo/i16_hi do the same sign-extended (font metrics carry bearings). */
static inline int32_t ui_u16_lo(int32_t packed) {
    return (packed & 0xFFFF);
}
static inline int32_t ui_u16_hi(int32_t packed) {
    return ((packed >> 16) & 0xFFFF);
}
static inline int32_t ui_i16_lo(int32_t packed) {
    return (int16_t)(packed & 0xFFFF);
}
static inline int32_t ui_i16_hi(int32_t packed) {
    return (int16_t)((packed >> 16) & 0xFFFF);
}
/* GFX_EVENT_POINTER payload: 12-bit x, 12-bit y, then an 8-bit button mask.
 * Coordinates are relative to the window the event names, so a popup window's
 * events are already popup-local. */
static inline int32_t ui_ptr_evt_x(int32_t packed) {
    return (packed & 0xFFF);
}
static inline int32_t ui_ptr_evt_y(int32_t packed) {
    return ((packed >> 12) & 0xFFF);
}
static inline uint32_t ui_ptr_evt_buttons(int32_t packed) {
    return (uint32_t)((packed >> 24) & 0xFF);
}
/* GFX_EVENT_POINTER_GESTURE payload: 12-bit x, 12-bit y, a 4-bit button
 * (GFX_POINTER_BUTTON_*), then a 4-bit gesture kind (GFX_POINTER_GESTURE_*). */
static inline int32_t ui_ptr_gesture_x(int32_t packed) {
    return (packed & 0xFFF);
}
static inline int32_t ui_ptr_gesture_y(int32_t packed) {
    return ((packed >> 12) & 0xFFF);
}
static inline uint32_t ui_ptr_gesture_button(int32_t packed) {
    return (uint32_t)((packed >> 24) & 0xF);
}
static inline uint32_t ui_ptr_gesture_kind(int32_t packed) {
    return (uint32_t)((packed >> 28) & 0xF);
}

/* Request a repaint on the next ui_loop_drain(). Tolerates a NULL context.
 * Nothing is drawn here — the flag is only consumed by the drain. */
static inline void ui_mark_dirty(ui_context_t* ctx) {
    if (ctx)
        ctx->dirty = 1;
}

/* Convert `dy` pixels of scrollbar-thumb travel into content pixels, given the
 * viewport height and the scrollable range. Returns 0 when nothing can scroll
 * (dy == 0, viewport_h <= 8, or scroll_max <= 0), and never returns 0 for a
 * non-zero dy that could scroll: a delta that rounds to zero is rounded away
 * from zero to +/-1 so slow drags still move. The caller must clamp the
 * resulting scroll offset into [0, scroll_max]. */
static inline int32_t ui_scroll_drag_delta(int32_t dy, int32_t viewport_h, int32_t scroll_max) {
    if (dy == 0 || viewport_h <= 8 || scroll_max <= 0)
        return 0;
    int32_t thumb_h = (viewport_h * viewport_h) / (viewport_h + scroll_max);
    if (thumb_h < 12)
        thumb_h = 12;
    if (thumb_h > viewport_h - 12)
        thumb_h = viewport_h - 12;
    if (thumb_h < 8)
        thumb_h = 8;
    if (thumb_h > viewport_h)
        thumb_h = viewport_h;
    const int32_t travel = viewport_h - thumb_h;
    if (travel <= 0)
        return dy;
    int32_t delta = (dy * scroll_max) / travel;
    if (delta == 0)
        delta = (dy > 0) ? 1 : -1;
    return delta;
}

/* Fill a rectangle in an ARGB32 framebuffer. `base` is the pixel origin, `bw` /
 * `bh` its size in pixels, and rows are assumed packed at bw * 4 bytes — a
 * padded stride is not supported. The rectangle is clipped to the framebuffer;
 * a NULL base, a non-positive size or a fully off-screen rectangle draws
 * nothing. `color` is written verbatim, with no blending. */
static inline void ui_fill_rect(uint8_t* base, int32_t bw, int32_t bh, int32_t x, int32_t y,
                                int32_t w, int32_t h, uint32_t color) {
    if (!base || bw <= 0 || bh <= 0 || w <= 0 || h <= 0)
        return;
    int32_t x0 = x < 0 ? 0 : x;
    int32_t y0 = y < 0 ? 0 : y;
    int32_t x1 = x + w;
    int32_t y1 = y + h;
    if (x1 > bw)
        x1 = bw;
    if (y1 > bh)
        y1 = bh;
    if (x0 >= x1 || y0 >= y1)
        return;
    const int32_t stride_px = bw;
    for (int32_t yy = y0; yy < y1; ++yy) {
        uint32_t* row = (uint32_t*)(void*)(base + (yy * stride_px * 4));
        for (int32_t xx = x0; xx < x1; ++xx) {
            row[xx] = color;
        }
    }
}

/* Intersection of two rectangles. A disjoint pair yields w and h clamped to 0
 * (x and y are then meaningless), which every drawing helper treats as empty. */
static inline ui_rect_t ui_rect_intersect(ui_rect_t a, ui_rect_t b) {
    ui_rect_t r;
    const int32_t x0 = (a.x > b.x) ? a.x : b.x;
    const int32_t y0 = (a.y > b.y) ? a.y : b.y;
    const int32_t x1a = a.x + a.w;
    const int32_t y1a = a.y + a.h;
    const int32_t x1b = b.x + b.w;
    const int32_t y1b = b.y + b.h;
    const int32_t x1 = (x1a < x1b) ? x1a : x1b;
    const int32_t y1 = (y1a < y1b) ? y1a : y1b;
    r.x = x0;
    r.y = y0;
    r.w = x1 - x0;
    r.h = y1 - y0;
    if (r.w < 0)
        r.w = 0;
    if (r.h < 0)
        r.h = 0;
    return r;
}

/* ui_fill_rect() restricted to `clip` as well as to the framebuffer. This is
 * the form the component renderers use, since every render callback receives
 * the clip rectangle it must respect. */
static inline void ui_fill_rect_clip(uint8_t* base, int32_t bw, int32_t bh, int32_t x, int32_t y,
                                     int32_t w, int32_t h, uint32_t color, ui_rect_t clip) {
    ui_rect_t r = {x, y, w, h};
    ui_rect_t i = ui_rect_intersect(r, clip);
    if (i.w <= 0 || i.h <= 0)
        return;
    ui_fill_rect(base, bw, bh, i.x, i.y, i.w, i.h, color);
}

/* Draw a `border_px`-wide border inset inside `r` (the four edges are painted
 * within the rectangle, not around it). A border_px <= 0 draws nothing; a
 * border_px larger than half the rectangle overdraws the middle. */
static inline void ui_stroke_rect_clip(uint8_t* base, int32_t bw, int32_t bh, ui_rect_t r,
                                       int32_t border_px, uint32_t color, ui_rect_t clip) {
    if (border_px <= 0)
        return;
    ui_fill_rect_clip(base, bw, bh, r.x, r.y, r.w, border_px, color, clip);
    ui_fill_rect_clip(base, bw, bh, r.x, r.y + r.h - border_px, r.w, border_px, color, clip);
    ui_fill_rect_clip(base, bw, bh, r.x, r.y, border_px, r.h, color, clip);
    ui_fill_rect_clip(base, bw, bh, r.x + r.w - border_px, r.y, border_px, r.h, color, clip);
}

/* Paint a vertical scrollbar into the track rectangle (x, y, w, h). The thumb
 * is sized proportionally to the visible fraction, floored at 12 px (8 px when
 * the track is too short for that), and positioned from scroll_y / scroll_max.
 * Draws nothing when there is nothing to scroll (scroll_max <= 0), when the
 * track is degenerate (w <= 2 or h <= 8), or when base is NULL. */
static inline void ui_draw_v_scrollbar(uint8_t* base, int32_t bw, int32_t bh, int32_t x, int32_t y,
                                       int32_t w, int32_t h, int32_t scroll_y, int32_t scroll_max,
                                       uint32_t track_color, uint32_t thumb_color,
                                       uint32_t thumb_border_color, ui_rect_t clip) {
    if (!base || w <= 2 || h <= 8 || scroll_max <= 0)
        return;
    ui_fill_rect_clip(base, bw, bh, x, y, w, h, track_color, clip);

    int32_t thumb_h = (h * h) / (h + scroll_max);
    if (thumb_h < 12)
        thumb_h = 12;
    if (thumb_h > h - 12)
        thumb_h = h - 12;
    if (thumb_h < 8)
        thumb_h = 8;
    if (thumb_h > h)
        thumb_h = h;

    const int32_t travel = h - thumb_h;
    const int32_t thumb_y = y + ((travel > 0) ? ((travel * scroll_y) / scroll_max) : 0);
    ui_fill_rect_clip(base, bw, bh, x + 1, thumb_y, w - 2, thumb_h, thumb_color, clip);
    ui_stroke_rect_clip(
        base, bw, bh, (ui_rect_t){x + 1, thumb_y, w - 2, thumb_h}, 1, thumb_border_color, clip);
}

/* Source-over blend of `src` onto `dst` at coverage `alpha` (0 = keep dst,
 * 255 = replace with src). Only the RGB bytes of both operands participate;
 * the result is always returned fully opaque (alpha byte 0xFF). */
static inline uint32_t ui_blend_u8(uint32_t dst, uint32_t src, uint8_t alpha) {
    const uint32_t a = (uint32_t)alpha;
    const uint32_t inv = 255u - a;
    const uint32_t dr = (dst >> 16) & 0xFFu;
    const uint32_t dg = (dst >> 8) & 0xFFu;
    const uint32_t db = dst & 0xFFu;
    const uint32_t sr = (src >> 16) & 0xFFu;
    const uint32_t sg = (src >> 8) & 0xFFu;
    const uint32_t sb = src & 0xFFu;
    const uint32_t r = (sr * a + dr * inv) / 255u;
    const uint32_t g = (sg * a + dg * inv) / 255u;
    const uint32_t b = (sb * a + db * inv) / 255u;
    return 0xFF000000u | (r << 16) | (g << 8) | b;
}

/* Fill the rectangle (x, y, w, h) with corners rounded to `radius` pixels,
 * restricted to `clip` and the framebuffer. Corner pixels are blended by their
 * coverage (sampled on a 4x4 grid per pixel), so the curve is anti-aliased
 * against what is already drawn; the rest is written verbatim like
 * ui_fill_rect(). The radius is limited to half the shorter side; <= 0 is a
 * plain fill. */
static inline void ui_fill_round_rect_clip(uint8_t* base, int32_t bw, int32_t bh, int32_t x,
                                           int32_t y, int32_t w, int32_t h, int32_t radius,
                                           uint32_t color, ui_rect_t clip) {
    if (!base || w <= 0 || h <= 0)
        return;
    int32_t r = radius;
    if (r > w / 2)
        r = w / 2;
    if (r > h / 2)
        r = h / 2;
    if (r <= 0) {
        ui_fill_rect_clip(base, bw, bh, x, y, w, h, color, clip);
        return;
    }
    /* The body: a cross of the full-height middle and the two side bands
     * between the corners. */
    ui_fill_rect_clip(base, bw, bh, x + r, y, w - 2 * r, h, color, clip);
    ui_fill_rect_clip(base, bw, bh, x, y + r, r, h - 2 * r, color, clip);
    ui_fill_rect_clip(base, bw, bh, x + w - r, y + r, r, h - 2 * r, color, clip);
    const ui_rect_t area = ui_rect_intersect(clip, (ui_rect_t){0, 0, bw, bh});
    /* Corner pixels. Within the top-left corner box [0, r) x [0, r) the arc's
     * centre is (r, r); positions are in eighths of a pixel so that every
     * sample centre ((4 * c + s) * 2 + 1) / 8 is an integer. The other three
     * corners are its mirror images. */
    const int32_t r8 = r * 8;
    for (int32_t cy = 0; cy < r; ++cy) {
        for (int32_t cx = 0; cx < r; ++cx) {
            int32_t inside = 0;
            for (int32_t sy = 0; sy < 4; ++sy) {
                for (int32_t sx = 0; sx < 4; ++sx) {
                    const int32_t dx = r8 - ((cx * 4 + sx) * 2 + 1);
                    const int32_t dy = r8 - ((cy * 4 + sy) * 2 + 1);
                    if (dx * dx + dy * dy <= r8 * r8)
                        inside++;
                }
            }
            if (inside == 0)
                continue;
            const uint8_t a = (uint8_t)(inside >= 16 ? 255 : inside * 16);
            const int32_t px[4] = {x + cx, x + w - 1 - cx, x + cx, x + w - 1 - cx};
            const int32_t py[4] = {y + cy, y + cy, y + h - 1 - cy, y + h - 1 - cy};
            for (int32_t k = 0; k < 4; ++k) {
                if (px[k] < area.x || py[k] < area.y || px[k] >= area.x + area.w ||
                    py[k] >= area.y + area.h)
                    continue;
                uint32_t* p =
                    (uint32_t*)(void*)(base + ((size_t)py[k] * (size_t)bw + (size_t)px[k]) * 4u);
                *p = (a == 255) ? color : ui_blend_u8(*p, color, a);
            }
        }
    }
}

/* GFX_EVENT_KEY packs two values into one code: the low byte is the character
 * the vt decoded with the active keymap (0 for keys with no character, such as
 * the arrows and function keys), the high byte is the raw set-1 scancode.
 * Handlers must never use the packed code as a character — 'a' arrives as
 * 0x1E61 (scancode 0x1E, 'a'), which as a codepoint is an unrelated glyph. */
static inline uint32_t ui_key_char(uint32_t key) {
    return key & 0xFFu;
}

static inline uint32_t ui_key_scancode(uint32_t key) {
    return (key >> 8) & 0xFFu;
}

/* GFX_EVENT_KEY's flags word (the event's arg3), as the vt forwards it with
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
static inline int32_t ui_utf8_encode(uint32_t cp, uint8_t out[4]) {
    if (!out)
        return 0;
    if (cp <= 0x7Fu) {
        out[0] = (uint8_t)cp;
        return 1;
    }
    if (cp <= 0x7FFu) {
        out[0] = (uint8_t)(0xC0u | (cp >> 6));
        out[1] = (uint8_t)(0x80u | (cp & 0x3Fu));
        return 2;
    }
    if (cp >= 0xD800u && cp <= 0xDFFFu)
        return 0;
    if (cp <= 0xFFFFu) {
        out[0] = (uint8_t)(0xE0u | (cp >> 12));
        out[1] = (uint8_t)(0x80u | ((cp >> 6) & 0x3Fu));
        out[2] = (uint8_t)(0x80u | (cp & 0x3Fu));
        return 3;
    }
    if (cp <= 0x10FFFFu) {
        out[0] = (uint8_t)(0xF0u | (cp >> 18));
        out[1] = (uint8_t)(0x80u | ((cp >> 12) & 0x3Fu));
        out[2] = (uint8_t)(0x80u | ((cp >> 6) & 0x3Fu));
        out[3] = (uint8_t)(0x80u | (cp & 0x3Fu));
        return 4;
    }
    return 0;
}

/* Byte offset where the last code point of s[0..len) starts, i.e. the length
 * that remains after deleting one character. Returns 0 for NULL or len <= 0.
 * Scans back over continuation bytes and stops at index 0, so a malformed
 * sequence truncates to empty rather than running off the front. */
static inline int32_t ui_utf8_prev_boundary(const char* s, int32_t len) {
    if (!s || len <= 0)
        return 0;
    int32_t i = len - 1;
    while (i > 0) {
        const uint8_t b = (uint8_t)s[i];
        if ((b & 0xC0u) != 0x80u)
            break;
        i -= 1;
    }
    return i;
}

/* Make sure *buffer_id names a mapped transfer buffer of at least `need_bytes`,
 * lent to `font_endpoint` with `grant_flags`, acquiring a new one (rounded up to
 * whole UI_PAGE_SIZE pages) when the current one is absent or too small. This
 * client OWNS the buffer; the font service is a transient grantee. On success
 * the out-parameters describe it and 0 is returned; on failure they are left
 * untouched and the lend's own code is returned when lending it failed (see
 * ui_font_peer_gone), -1 otherwise. Growing replaces the buffer, so any pointer
 * previously read out of *mapped_ptr is stale and the old contents are gone. */
static inline int32_t ui_font_ensure_buffer(int32_t font_endpoint, int32_t* buffer_id,
                                            int32_t* borrow_id, uint8_t** mapped_ptr, int32_t* cap,
                                            int32_t need_bytes, int32_t grant_flags) {
    if (!buffer_id || !borrow_id || !mapped_ptr || !cap || need_bytes <= 0)
        return -1;
    if (*buffer_id > 0 && *mapped_ptr && *cap >= need_bytes)
        return 0;
    const int32_t pages = (need_bytes + (UI_PAGE_SIZE - 1)) / UI_PAGE_SIZE;
    const int32_t bytes = pages * UI_PAGE_SIZE;
    const int32_t new_id = wasmos_xfer_buffer_acquire(bytes);
    if (new_id <= 0)
        return -1;
    const int32_t new_borrow = wasmos_xfer_buffer_borrow(font_endpoint, new_id, grant_flags);
    if (new_borrow <= 0) {
        (void)wasmos_xfer_buffer_release(new_id);
        return new_borrow < 0 ? new_borrow : -1;
    }
    const int32_t mapped = wasmos_xfer_buffer_map(new_id);
    if (mapped < 0) {
        (void)wasmos_xfer_buffer_release(new_id);
        return -1;
    }
    /* Growing replaces the buffer, so the old one is released here rather than
     * leaked; the release cascade-revokes its borrow, which is why no explicit
     * unborrow is needed. */
    if (*buffer_id > 0) {
        (void)wasmos_xfer_buffer_unmap(*buffer_id);
        (void)wasmos_xfer_buffer_release(*buffer_id);
    }
    *buffer_id = new_id;
    *borrow_id = new_borrow;
    *mapped_ptr = ptr_cast(uint8_t, (uint32_t)mapped);
    *cap = bytes;
    return 0;
}

/* Fill component `c`'s background at `r` in `bg`: a plain rectangle, or for a
 * rounded component (c->radius > 0) a rounded one, with its border drawn as a
 * rounded ring of border_px in border_color. A square component's border is
 * stroked separately by the render pass, after the kind's render op. */
static inline void ui_fill_component_bg(ui_context_t* ctx, const ui_component_t* c, ui_rect_t r,
                                        uint32_t bg, ui_rect_t clip) {
    if (c->radius <= 0) {
        ui_fill_rect_clip(ctx->mapped_base, ctx->width, ctx->height, r.x, r.y, r.w, r.h, bg, clip);
        return;
    }
    int32_t b = c->border_px > 0 ? c->border_px : 0;
    if (b > 0)
        ui_fill_round_rect_clip(ctx->mapped_base,
                                ctx->width,
                                ctx->height,
                                r.x,
                                r.y,
                                r.w,
                                r.h,
                                c->radius,
                                c->border_color,
                                clip);
    ui_fill_round_rect_clip(ctx->mapped_base,
                            ctx->width,
                            ctx->height,
                            r.x + b,
                            r.y + b,
                            r.w - 2 * b,
                            r.h - 2 * b,
                            c->radius > b ? c->radius - b : 0,
                            bg,
                            clip);
}

/* Defined with the component setters below; the text and row code included
 * here resolves a component's face through it. */
static inline const ui_font_face_t* ui_component_face(ui_context_t* ctx, const ui_component_t* c);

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
static inline ui_component_t* ui_component_by_id(ui_context_t* ctx, int32_t id) {
    if (!ctx || id <= 0)
        return 0;
    for (int32_t i = 0; i < ctx->component_count; ++i) {
        if (ctx->components[i].in_use && ctx->components[i].id == id)
            return &ctx->components[i];
    }
    return 0;
}

/* Copy `text` into the component's own ui_text_data_t, growing it as needed.
 * Returns 0 on success, -1 for a NULL component, absent component_data or a
 * failed allocation. A NULL `text` is treated as the empty string. The caller
 * keeps ownership of `text`; libui stores a copy. */
static inline int32_t ui_component_set_text_owned(ui_component_t* c, const char* text) {
    if (!c)
        return -1;
    if (!text)
        text = "";
    const int32_t need = (int32_t)strlen(text) + 1;
    if (need <= 0)
        return -1;

    /* Valid only for the text-bearing types, which all place ui_text_data_t at
     * offset 0 of their pre-allocated component_data: LABEL, BUTTON, TEXT_INPUT,
     * CHECKBOX, DROPDOWN, MENU_ITEM.
     * FIXME: no type check happens here, so setting text on a LIST_VIEW,
     * TREE_VIEW, SCROLL_VIEW or MENU_BAR reinterprets that component's data as
     * a string record and corrupts it. */
    ui_text_data_t* td = (ui_text_data_t*)c->component_data;
    if (!td)
        return -1;

    if (td->text_cap < need) {
        int32_t new_cap = td->text_cap > 0 ? td->text_cap : UI_TEXT_INITIAL_CAP;
        while (new_cap < need)
            new_cap *= 2;
        char* new_text = (char*)malloc((size_t)new_cap);
        if (!new_text)
            return -1;
        if (td->text)
            memcpy(new_text, td->text, (size_t)td->text_len + 1);
        if (td->text)
            free(td->text);
        td->text = new_text;
        td->text_cap = new_cap;
    }
    memcpy(td->text, text, (size_t)need);
    td->text_len = need - 1;
    return 0;
}

/* Grow the component pool to hold at least `target` slots, doubling from
 * UI_COMPONENTS_INITIAL_CAP. Returns 0 when the capacity is already sufficient
 * or the growth succeeded, -1 for a NULL context or a failed allocation.
 * A successful growth moves the pool, invalidating every outstanding
 * ui_component_t*. */
static inline int32_t ui_components_reserve(ui_context_t* ctx, int32_t target) {
    if (!ctx || target <= ctx->component_capacity)
        return 0;
    int32_t cap = ctx->component_capacity > 0 ? ctx->component_capacity : UI_COMPONENTS_INITIAL_CAP;
    while (cap < target)
        cap *= 2;
    ui_component_t* new_arr = (ui_component_t*)malloc((size_t)cap * sizeof(ui_component_t));
    if (!new_arr)
        return -1;
    if (ctx->components && ctx->component_count > 0) {
        memcpy(new_arr, ctx->components, (size_t)ctx->component_count * sizeof(ui_component_t));
        free(ctx->components);
    }
    ctx->components = new_arr;
    ctx->component_capacity = cap;
    return 0;
}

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
static inline int32_t ui_component_alloc(ui_context_t* ctx, ui_component_type_t type) {
    if (!ctx)
        return -1;
    int32_t slot = 0;
    while (slot < ctx->component_count && ctx->components[slot].in_use)
        ++slot;
    const int32_t appended = slot == ctx->component_count;
    if (appended && ui_components_reserve(ctx, ctx->component_count + 1) != 0)
        return -1;
    ui_component_t* c = &ctx->components[slot];
    memset(c, 0, sizeof(*c));
    c->in_use = 1;
    c->id = ctx->next_component_id++;
    c->type = type;
    c->preferred_h = 24;
    c->bg_color = 0xFF2B3440u;
    c->fg_color = 0xFFFFFFFFu;
    c->border_color = 0xFF536271u;
    c->border_px = 1;
    c->padding_px = 6;
    c->gap_px = 6;

#define UI_ALLOC_DATA(T)                                                                           \
    do {                                                                                           \
        T* _d = (T*)malloc(sizeof(T));                                                             \
        if (!_d) {                                                                                 \
            c->in_use = 0;                                                                         \
            return -1;                                                                             \
        }                                                                                          \
        memset(_d, 0, sizeof(T));                                                                  \
        c->component_data = _d;                                                                    \
    } while (0)

    switch (type) {
    case UI_COMPONENT_LABEL:
    case UI_COMPONENT_TEXT_INPUT:
        UI_ALLOC_DATA(ui_text_data_t);
        break;
    case UI_COMPONENT_BUTTON:
        UI_ALLOC_DATA(ui_button_data_t);
        break;
    case UI_COMPONENT_BREADCRUMB:
        UI_ALLOC_DATA(ui_breadcrumb_data_t);
        ((ui_breadcrumb_data_t*)c->component_data)->hovered_level = -1;
        c->clickable = 1;
        break;
    case UI_COMPONENT_CHECKBOX:
        UI_ALLOC_DATA(ui_checkbox_data_t);
        break;
    case UI_COMPONENT_CANVAS:
        /* The application draws all of it, edge to edge. */
        UI_ALLOC_DATA(ui_canvas_data_t);
        c->border_px = 0;
        c->padding_px = 0;
        c->gap_px = 0;
        break;
    case UI_COMPONENT_SLIDER:
        UI_ALLOC_DATA(ui_slider_data_t);
        c->border_px = 0;
        c->padding_px = 0;
        c->gap_px = 0;
        break;
    case UI_COMPONENT_SCROLL_VIEW:
        UI_ALLOC_DATA(ui_scroll_view_data_t);
        break;
    case UI_COMPONENT_LIST_VIEW:
        UI_ALLOC_DATA(ui_list_view_data_t);
        ((ui_list_view_data_t*)c->component_data)->list.selected = -1;
        ((ui_list_view_data_t*)c->component_data)->hovered = -1;
        break;
    case UI_COMPONENT_TREE_VIEW:
        UI_ALLOC_DATA(ui_tree_view_data_t);
        ((ui_tree_view_data_t*)c->component_data)->list.selected = -1;
        ((ui_tree_view_data_t*)c->component_data)->hovered = -1;
        break;
    case UI_COMPONENT_DROPDOWN:
        UI_ALLOC_DATA(ui_dropdown_data_t);
        ((ui_dropdown_data_t*)c->component_data)->list.selected = -1;
        break;
    case UI_COMPONENT_MENU_ITEM:
        UI_ALLOC_DATA(ui_menu_item_data_t);
        ((ui_menu_item_data_t*)c->component_data)->hovered_child_id = 0;
        break;
    case UI_COMPONENT_MENU_BAR:
        UI_ALLOC_DATA(ui_menu_bar_data_t);
        break;
    default:
        break; /* PANEL needs no per-instance data */
    }
#undef UI_ALLOC_DATA

    if (appended)
        ctx->component_count++;
    return c->id;
}

/* Append `child_id` as the last child of `parent_id`. Returns 0 on success and
 * -1 when either id does not resolve or the two are the same. The child is
 * re-parented unconditionally: it is not unlinked from a previous parent first,
 * so appending an already-linked component leaves the old parent's sibling
 * chain pointing at it. Cycles are not detected beyond the self-append check. */
static inline int32_t ui_component_append_child(ui_context_t* ctx, int32_t parent_id,
                                                int32_t child_id) {
    ui_component_t* parent = ui_component_by_id(ctx, parent_id);
    ui_component_t* child = ui_component_by_id(ctx, child_id);
    if (!parent || !child || parent_id == child_id)
        return -1;
    child->parent_id = parent_id;
    child->next_sibling_id = 0;
    if (parent->first_child_id == 0) {
        parent->first_child_id = child_id;
        return 0;
    }
    int32_t cur_id = parent->first_child_id;
    while (cur_id > 0) {
        ui_component_t* cur = ui_component_by_id(ctx, cur_id);
        if (!cur)
            return -1;
        if (cur->next_sibling_id == 0) {
            cur->next_sibling_id = child_id;
            return 0;
        }
        cur_id = cur->next_sibling_id;
    }
    return -1;
}

/* Typed wrappers over ui_component_alloc(): each returns the new component's
 * id, or -1 on failure, and leaves it detached for ui_component_append_child().
 * PANEL stacks its children vertically; ROW and MENU_BAR stack them
 * horizontally (MENU_BAR reading each child's preferred_h as a width). */
static inline int32_t ui_component_create_panel(ui_context_t* ctx) {
    return ui_component_alloc(ctx, UI_COMPONENT_PANEL);
}
static inline int32_t ui_component_create_row(ui_context_t* ctx) {
    return ui_component_alloc(ctx, UI_COMPONENT_ROW);
}
static inline int32_t ui_component_create_label(ui_context_t* ctx) {
    return ui_component_alloc(ctx, UI_COMPONENT_LABEL);
}
static inline int32_t ui_component_create_button(ui_context_t* ctx) {
    return ui_component_alloc(ctx, UI_COMPONENT_BUTTON);
}
static inline int32_t ui_component_create_checkbox(ui_context_t* ctx) {
    return ui_component_alloc(ctx, UI_COMPONENT_CHECKBOX);
}
static inline int32_t ui_component_create_text_input(ui_context_t* ctx) {
    return ui_component_alloc(ctx, UI_COMPONENT_TEXT_INPUT);
}
static inline int32_t ui_component_create_scroll_view(ui_context_t* ctx) {
    return ui_component_alloc(ctx, UI_COMPONENT_SCROLL_VIEW);
}
static inline int32_t ui_component_create_list_view(ui_context_t* ctx) {
    return ui_component_alloc(ctx, UI_COMPONENT_LIST_VIEW);
}
static inline int32_t ui_component_create_tree_view(ui_context_t* ctx) {
    return ui_component_alloc(ctx, UI_COMPONENT_TREE_VIEW);
}
static inline int32_t ui_component_create_dropdown(ui_context_t* ctx) {
    return ui_component_alloc(ctx, UI_COMPONENT_DROPDOWN);
}
static inline int32_t ui_component_create_menu_bar(ui_context_t* ctx) {
    return ui_component_alloc(ctx, UI_COMPONENT_MENU_BAR);
}
static inline int32_t ui_component_create_breadcrumb(ui_context_t* ctx) {
    return ui_component_alloc(ctx, UI_COMPONENT_BREADCRUMB);
}
static inline int32_t ui_component_create_menu_item(ui_context_t* ctx) {
    return ui_component_alloc(ctx, UI_COMPONENT_MENU_ITEM);
}
/* A CANVAS, whose content the application paints (ui_component_set_canvas). */
static inline int32_t ui_component_create_canvas(ui_context_t* ctx) {
    return ui_component_alloc(ctx, UI_COMPONENT_CANVAS);
}
/* A SLIDER over 0..0 until ui_slider_set_range gives it a range. */
static inline int32_t ui_component_create_slider(ui_context_t* ctx) {
    return ui_component_alloc(ctx, UI_COMPONENT_SLIDER);
}

/* Set the label of a text-bearing component (LABEL, BUTTON, TEXT_INPUT,
 * CHECKBOX, DROPDOWN, MENU_ITEM). A NULL `text` clears it to the empty string.
 * Silently does nothing for an unknown id, and silently ignores an allocation
 * failure. Does not mark the context dirty — call ui_mark_dirty() to repaint.
 *
 * FIXME: no type check happens (see ui_component_set_text_owned), so calling
 * this on a LIST_VIEW, TREE_VIEW, SCROLL_VIEW or MENU_BAR corrupts that
 * component's data instead of failing. */
static inline void ui_component_set_text(ui_context_t* ctx, int32_t id, const char* text) {
    ui_component_t* c = ui_component_by_id(ctx, id);
    if (!c)
        return;
    (void)ui_component_set_text_owned(c, text ? text : "");
}

/* Draw component `id`'s text, and that of every descendant that sets no face of
 * its own, in `font_id` (FONT_ID_*, font_ipc.h) at `font_px` pixels. Either may
 * be 0 to take that part from the parent, so a subtree can change only its
 * size. On the root it sets the face of the whole window. The face is opened on
 * first use (ui_font_face); until it is, text in it is a missing run like any
 * other, and a face the font service refuses falls back to the window's own
 * font. Returns 0, or -1 for an unknown id or a negative argument. Does not
 * mark the context dirty. */
static inline int32_t ui_component_set_font(ui_context_t* ctx, int32_t id, int32_t font_id,
                                            int32_t font_px) {
    ui_component_t* c = ui_component_by_id(ctx, id);
    if (!c || font_id < 0 || font_px < 0)
        return -1;
    c->font_id = font_id;
    c->font_px = font_px;
    return 0;
}

/* The face component `c`'s text is drawn in: its own font_id and font_px, each
 * taken from the nearest ancestor that sets it when 0, and from the window's
 * own font (FONT_ID_ROBOTO at ctx->font_px) past the root. NULL means the
 * window's own font, which is also what an unresolvable face (no memory for
 * its record) draws in. Text helpers take the result as is
 * (ui_draw_text_in, ui_measure_text_in, ui_face_px, ui_face_ascent). */
static inline const ui_font_face_t* ui_component_face(ui_context_t* ctx, const ui_component_t* c) {
    int32_t font_id = 0;
    int32_t font_px = 0;
    /* ui_component_append_child refuses only a self-append, so a misused tree
     * can hold a cycle: the walk stops after as many steps as there are
     * components. */
    for (int32_t depth = 0; c && depth < ctx->component_count && (!font_id || !font_px); ++depth) {
        if (!font_id)
            font_id = c->font_id;
        if (!font_px)
            font_px = c->font_px;
        c = c->parent_id > 0 ? ui_component_by_id(ctx, c->parent_id) : NULL;
    }
    if (!font_id)
        font_id = FONT_ID_ROBOTO;
    if (!font_px)
        font_px = ctx->font_px;
    if (font_id == FONT_ID_ROBOTO && font_px == ctx->font_px)
        return NULL;
    return ui_font_face(ctx, font_id, font_px);
}

/* Create a child MENU_ITEM under parent_id with the given text.
 * Returns the new child's component id, or -1 on failure.
 * Equivalent to create_menu_item + set_text + append_child. */
static inline int32_t ui_menu_item_add_item(ui_context_t* ctx, int32_t parent_id,
                                            const char* text) {
    const int32_t child_id = ui_component_create_menu_item(ctx);
    if (child_id < 0)
        return -1;
    ui_component_set_text(ctx, child_id, text ? text : "");
    ui_component_append_child(ctx, parent_id, child_id);
    return child_id;
}

/* Give MENU_ITEM `id` the icon `icon` (a UI_ICON_* value, a registered vector
 * icon, or UI_ICON_NONE to remove it), drawn UI_MENU_ICON_PX square before its
 * label in its parent's popup. A popup in which any row has an icon indents
 * every label past the icon column, so labels stay aligned. Font icons are
 * tinted in the popup's muted text color; vector icons draw as registered.
 * Does nothing for another kind or an unknown id. */
static inline void ui_menu_item_set_icon(ui_context_t* ctx, int32_t id, uint32_t icon) {
    ui_component_t* c = ui_component_by_id(ctx, id);
    if (!c || c->type != UI_COMPONENT_MENU_ITEM || !c->component_data)
        return;
    ((ui_menu_item_data_t*)c->component_data)->icon = icon;
    ui_mark_dirty(ctx);
}

/* Give MENU_ITEM `id` the badge `badge` (UI_BADGE_*, UI_BADGE_NONE to remove
 * it), drawn UI_MENU_ICON_PX square at the right end of its row in its
 * parent's popup, left of the sub-menu arrow when it has one. Does nothing for
 * a value that is not a UI_BADGE_*, another kind or an unknown id. */
static inline void ui_menu_item_set_badge(ui_context_t* ctx, int32_t id, uint32_t badge) {
    ui_component_t* c = ui_component_by_id(ctx, id);
    if (!ui_badge_valid(badge) || !c || c->type != UI_COMPONENT_MENU_ITEM || !c->component_data)
        return;
    ((ui_menu_item_data_t*)c->component_data)->badge = badge;
    ui_mark_dirty(ctx);
}

/* Install the click callback on any component kind and mark it clickable, so it
 * starts answering hit-tests. `user` is stored verbatim and handed back to the
 * callback; libui neither copies nor frees it, so it must outlive the context.
 * A NULL `cb` clears the callback but still leaves the component clickable.
 * Does nothing for an unknown id. */
static inline void ui_component_set_button_action(ui_context_t* ctx, int32_t id,
                                                  ui_button_click_cb_t cb, void* user) {
    ui_component_t* c = ui_component_by_id(ctx, id);
    if (!c)
        return;
    c->clickable = 1;
    c->on_click = cb;
    c->on_click_user = user;
}

/* Install the row-activation callback, fired on a left double-click over a row.
 * Accepts LIST_VIEW and TREE_VIEW only; any other kind (or an unknown id) is
 * silently ignored rather than reinterpreting its data. */
static inline void ui_component_set_list_view_activate_action(ui_context_t* ctx, int32_t id,
                                                              ui_list_view_item_cb_t cb,
                                                              void* user) {
    ui_component_t* c = ui_component_by_id(ctx, id);
    if (!c || !c->component_data)
        return;
    if (c->type == UI_COMPONENT_LIST_VIEW) {
        ((ui_list_view_data_t*)c->component_data)->on_activate = cb;
        ((ui_list_view_data_t*)c->component_data)->on_activate_user = user;
    } else if (c->type == UI_COMPONENT_TREE_VIEW) {
        ((ui_tree_view_data_t*)c->component_data)->on_activate = cb;
        ((ui_tree_view_data_t*)c->component_data)->on_activate_user = user;
    }
}

/* Install the select callback, fired by a left press on a row of a LIST_VIEW
 * or TREE_VIEW after the row became the selection (a single click; activation
 * is the double click). Other kinds are silently ignored. */
static inline void ui_component_set_list_view_select_action(ui_context_t* ctx, int32_t id,
                                                            ui_list_view_item_cb_t cb, void* user) {
    ui_component_t* c = ui_component_by_id(ctx, id);
    if (!c || !c->component_data)
        return;
    if (c->type == UI_COMPONENT_LIST_VIEW) {
        ((ui_list_view_data_t*)c->component_data)->on_select = cb;
        ((ui_list_view_data_t*)c->component_data)->on_select_user = user;
    } else if (c->type == UI_COMPONENT_TREE_VIEW) {
        ((ui_tree_view_data_t*)c->component_data)->on_select = cb;
        ((ui_tree_view_data_t*)c->component_data)->on_select_user = user;
    }
}

/* Install a BREADCRUMB's segment callback and its presentation: the root icon
 * (0: UI_ICON_HARD_DRIVE), the color of every segment but the deepest (0:
 * fg_color) and the hover fill (0: none). Returns 0, or -1 for another kind or
 * an unknown id. */
static inline int32_t ui_component_set_breadcrumb_action(ui_context_t* ctx, int32_t id,
                                                         ui_breadcrumb_cb_t cb, void* user,
                                                         uint32_t root_icon, uint32_t muted_fg,
                                                         uint32_t hover_bg) {
    ui_component_t* c = ui_component_by_id(ctx, id);
    if (!c || c->type != UI_COMPONENT_BREADCRUMB || !c->component_data)
        return -1;
    ui_breadcrumb_data_t* d = (ui_breadcrumb_data_t*)c->component_data;
    d->on_segment = cb;
    d->on_segment_user = user;
    d->root_icon = root_icon;
    d->muted_fg = muted_fg;
    d->hover_bg = hover_bg;
    ui_mark_dirty(ctx);
    return 0;
}

/* Install the secondary-click callback, fired on a right click over a row.
 * Accepts LIST_VIEW and TREE_VIEW only; other kinds are silently ignored. */
static inline void ui_component_set_list_view_secondary_click_action(ui_context_t* ctx, int32_t id,
                                                                     ui_list_view_item_cb_t cb,
                                                                     void* user) {
    ui_component_t* c = ui_component_by_id(ctx, id);
    if (!c || !c->component_data)
        return;
    if (c->type == UI_COMPONENT_LIST_VIEW) {
        ((ui_list_view_data_t*)c->component_data)->on_secondary_click = cb;
        ((ui_list_view_data_t*)c->component_data)->on_secondary_click_user = user;
    } else if (c->type == UI_COMPONENT_TREE_VIEW) {
        ((ui_tree_view_data_t*)c->component_data)->on_secondary_click = cb;
        ((ui_tree_view_data_t*)c->component_data)->on_secondary_click_user = user;
    }
}

/* Set a CHECKBOX's state; any non-zero `checked` stores 1. Type-checked: a
 * non-CHECKBOX id does nothing. Does not mark the context dirty. */
static inline void ui_component_set_checked(ui_context_t* ctx, int32_t id, int32_t checked) {
    ui_component_t* c = ui_component_by_id(ctx, id);
    if (!c || c->type != UI_COMPONENT_CHECKBOX || !c->component_data)
        return;
    ((ui_checkbox_data_t*)c->component_data)->checked = checked ? 1 : 0;
}

/* Read a CHECKBOX's state: 1 when checked, 0 when unchecked and also 0 for
 * NULL, a non-CHECKBOX component or missing data — the two cases are not
 * distinguishable. Unlike the setters this takes the component pointer, so it
 * is usable from inside a callback that already resolved it. */
static inline int32_t ui_component_get_checked(const ui_component_t* c) {
    if (!c || c->type != UI_COMPONENT_CHECKBOX || !c->component_data)
        return 0;
    return ((ui_checkbox_data_t*)c->component_data)->checked;
}

/* Append an entry to a collection component. Accepts LIST_VIEW, TREE_VIEW,
 * DROPDOWN — which store a copy of `item` in their flat list and return its
 * zero-based index — and MENU_ITEM, which instead creates a child MENU_ITEM and
 * returns that child's component id (see the note below). Returns -1 for any
 * other kind, an unknown id, a NULL `item`, or a failed allocation.
 *
 * The caller keeps ownership of `item`; the copy is freed by
 * ui_component_collection_clear() or by the component's destroy_data. */
static inline int32_t ui_component_list_append(ui_context_t* ctx, int32_t id, const char* item) {
    ui_component_t* c = ui_component_by_id(ctx, id);
    if (!c || !item || !c->component_data)
        return -1;

    /* MENU_ITEM has no flat list: the entry becomes a child component, and the
     * return value is that child's component id rather than a list index.
     * Callers that need a callback set the child's on_click after this call. */
    if (c->type == UI_COMPONENT_MENU_ITEM) {
        const int32_t child_id = ui_component_alloc(ctx, UI_COMPONENT_MENU_ITEM);
        if (child_id < 0)
            return -1;
        ui_component_set_text(ctx, child_id, item);
        ui_component_append_child(ctx, id, child_id);
        return child_id;
    }

    ui_list_data_t* ld;
    if (c->type == UI_COMPONENT_LIST_VIEW) {
        ld = &((ui_list_view_data_t*)c->component_data)->list;
    } else if (c->type == UI_COMPONENT_TREE_VIEW) {
        ld = &((ui_tree_view_data_t*)c->component_data)->list;
    } else if (c->type == UI_COMPONENT_DROPDOWN) {
        ld = &((ui_dropdown_data_t*)c->component_data)->list;
    } else {
        return -1;
    }

    if (ld->count >= ld->capacity) {
        int32_t cap = ld->capacity > 0 ? ld->capacity : UI_LIST_INITIAL_CAP;
        while (cap <= ld->count)
            cap *= 2;
        char** new_items = (char**)malloc((size_t)cap * sizeof(char*));
        if (!new_items)
            return -1;
        for (int32_t i = 0; i < cap; ++i)
            new_items[i] = 0;
        if (ld->items && ld->count > 0) {
            memcpy(new_items, ld->items, (size_t)ld->count * sizeof(char*));
            free(ld->items);
        }
        ld->items = new_items;
        ld->capacity = cap;
    }
    const size_t len = strlen(item) + 1;
    char* copy = (char*)malloc(len);
    if (!copy)
        return -1;
    memcpy(copy, item, len);
    ld->items[ld->count] = copy;
    ld->count += 1;
    return ld->count - 1;
}

/* Replace the text of row `index` of a LIST_VIEW, TREE_VIEW or DROPDOWN with a
 * copy of `item`, keeping the selection, the scroll offset and the row's icon.
 * Returns 0, or -1 for another kind, an unknown id, an index outside the rows,
 * a NULL item or a failed allocation (the row keeps its text). */
static inline int32_t ui_component_list_set_item(ui_context_t* ctx, int32_t id, int32_t index,
                                                 const char* item) {
    ui_component_t* c = ui_component_by_id(ctx, id);
    if (!c || !item || !c->component_data)
        return -1;
    ui_list_data_t* ld;
    if (c->type == UI_COMPONENT_LIST_VIEW)
        ld = &((ui_list_view_data_t*)c->component_data)->list;
    else if (c->type == UI_COMPONENT_TREE_VIEW)
        ld = &((ui_tree_view_data_t*)c->component_data)->list;
    else if (c->type == UI_COMPONENT_DROPDOWN)
        ld = &((ui_dropdown_data_t*)c->component_data)->list;
    else
        return -1;
    if (index < 0 || index >= ld->count)
        return -1;
    const size_t len = strlen(item) + 1;
    char* copy = (char*)malloc(len);
    if (!copy)
        return -1;
    memcpy(copy, item, len);
    free(ld->items[index]);
    ld->items[index] = copy;
    ui_mark_dirty(ctx);
    return 0;
}

/* Append a row to a TREE_VIEW at indentation level `depth` (negative depths are
 * stored as 0). Returns the row index, or -1 for a non-TREE_VIEW id or a failed
 * allocation. The depth array is grown to match the item array, so a failure
 * here can leave the row appended without its depth recorded. */
static inline int32_t ui_component_tree_append(ui_context_t* ctx, int32_t id, const char* item,
                                               int32_t depth) {
    ui_component_t* c = ui_component_by_id(ctx, id);
    ui_tree_view_data_t* td;
    int32_t idx;
    int32_t cap;
    int32_t* new_depths;

    if (!c || c->type != UI_COMPONENT_TREE_VIEW || !c->component_data)
        return -1;
    td = (ui_tree_view_data_t*)c->component_data;
    idx = ui_component_list_append(ctx, id, item);
    if (idx < 0)
        return -1;

    if (td->list.capacity <= 0)
        return -1;
    if (!td->depths || td->depth_capacity < td->list.capacity) {
        cap = td->list.capacity;
        new_depths = (int32_t*)malloc((size_t)cap * sizeof(int32_t));
        if (!new_depths)
            return -1;
        for (int32_t i = 0; i < cap; ++i)
            new_depths[i] = 0;
        if (td->depths && td->depth_capacity > 0) {
            memcpy(new_depths, td->depths, (size_t)td->depth_capacity * sizeof(int32_t));
            free(td->depths);
        }
        td->depths = new_depths;
        td->depth_capacity = cap;
    }
    td->depths[idx] = depth > 0 ? depth : 0;
    return idx;
}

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
static inline int32_t ui_component_list_select(ui_context_t* ctx, int32_t id, int32_t index) {
    ui_component_t* c = ui_component_by_id(ctx, id);
    ui_rows_ref_t r;
    if (!c || ui_rows_ref(c, &r) != 0 || index < -1 || index >= r.list->count)
        return -1;
    r.list->selected = index;
    if (index >= 0) {
        const int32_t row_h = ui_rows_row_h(r.style);
        const int32_t viewport_h = c->bounds.h - (c->padding_px * 2) - ui_rows_header_h(&r);
        const int32_t top = index * row_h;
        if (top < *r.scroll_y)
            *r.scroll_y = top;
        else if (viewport_h > 0 && top + row_h > *r.scroll_y + viewport_h)
            *r.scroll_y = top + row_h - viewport_h;
    }
    ui_mark_dirty(ctx);
    return 0;
}

static inline void ui_component_collection_clear(ui_context_t* ctx, int32_t id) {
    ui_component_t* c = ui_component_by_id(ctx, id);
    ui_list_data_t* ld = NULL;
    int32_t* scroll_y = NULL;
    int32_t* scroll_max = NULL;

    if (!c || !c->component_data)
        return;
    if (c->type == UI_COMPONENT_LIST_VIEW) {
        ui_list_view_data_t* d = (ui_list_view_data_t*)c->component_data;
        ld = &d->list;
        scroll_y = &d->scroll_y;
        scroll_max = &d->scroll_max;
    } else if (c->type == UI_COMPONENT_TREE_VIEW) {
        ui_tree_view_data_t* d = (ui_tree_view_data_t*)c->component_data;
        ld = &d->list;
        scroll_y = &d->scroll_y;
        scroll_max = &d->scroll_max;
    } else if (c->type == UI_COMPONENT_DROPDOWN) {
        ld = &((ui_dropdown_data_t*)c->component_data)->list;
    } else {
        return;
    }

    for (int32_t i = 0; i < ld->count; ++i) {
        if (ld->items && ld->items[i]) {
            free(ld->items[i]);
            ld->items[i] = NULL;
        }
    }
    ld->count = 0;
    ld->selected = -1;
    if (c->type == UI_COMPONENT_LIST_VIEW)
        ((ui_list_view_data_t*)c->component_data)->hovered = -1;
    else if (c->type == UI_COMPONENT_TREE_VIEW)
        ((ui_tree_view_data_t*)c->component_data)->hovered = -1;
    if (ld->icons)
        memset(ld->icons, 0, (size_t)ld->icon_capacity * sizeof(ui_row_icon_t));
    if (scroll_y)
        *scroll_y = 0;
    if (scroll_max)
        *scroll_max = 0;
}

/* Give a BUTTON an icon (UI_ICON_*, UI_ICON_NONE to remove it) drawn at
 * `icon_px` in the button's fg_color, and a hover fill (`hover_bg`, 0 for
 * none). Returns 0, or -1 for another kind or an unknown id. */
static inline int32_t ui_component_set_button_icon(ui_context_t* ctx, int32_t id, uint32_t icon,
                                                   int32_t icon_px, uint32_t hover_bg) {
    ui_component_t* c = ui_component_by_id(ctx, id);
    if (!c || c->type != UI_COMPONENT_BUTTON || !c->component_data)
        return -1;
    ui_button_data_t* d = (ui_button_data_t*)c->component_data;
    d->icon = icon;
    d->icon_px = icon_px > 0 ? icon_px : 16;
    d->hover_bg = hover_bg;
    ui_mark_dirty(ctx);
    return 0;
}

/* Set how a LIST_VIEW or TREE_VIEW draws its rows (ui_row_style_t; a zeroed
 * style is the classic look, ui_row_style_modern() the flat preset). The style
 * is copied. Returns 0, or -1 for any other kind or an unknown id. */
static inline int32_t ui_component_set_row_style(ui_context_t* ctx, int32_t id,
                                                 const ui_row_style_t* style) {
    ui_component_t* c = ui_component_by_id(ctx, id);
    if (!c || !c->component_data || !style)
        return -1;
    if (c->type == UI_COMPONENT_LIST_VIEW) {
        ui_list_view_data_t* d = (ui_list_view_data_t*)c->component_data;
        d->style = *style;
        d->hovered = -1;
    } else if (c->type == UI_COMPONENT_TREE_VIEW) {
        ui_tree_view_data_t* d = (ui_tree_view_data_t*)c->component_data;
        d->style = *style;
        d->hovered = -1;
    } else {
        return -1;
    }
    ui_mark_dirty(ctx);
    return 0;
}

/* Row `index` of a LIST_VIEW or TREE_VIEW as the window shows it, in window
 * coordinates with the scroll applied, into `out`: 1 when the row lies at
 * least partly inside the view's rows area, 0 when it is scrolled out of sight
 * or past the rows, -1 for another kind or an unknown id. Valid for the last
 * layout (ui_loop_drain); the inverse of what a pointer press resolves to a
 * row. */
static inline int32_t ui_component_list_row_rect(ui_context_t* ctx, int32_t id, int32_t index,
                                                 ui_rect_t* out) {
    const ui_component_t* c = ui_component_by_id(ctx, id);
    ui_rows_ref_t r;
    if (!c || !out || ui_rows_ref(c, &r) != 0)
        return -1;
    if (index < 0 || index >= r.list->count)
        return 0;
    const int32_t row_h = ui_rows_row_h(r.style);
    const int32_t top = c->bounds.y + c->padding_px + ui_rows_header_h(&r);
    out->x = c->bounds.x;
    out->y = top + index * row_h - *r.scroll_y;
    out->w = c->bounds.w;
    out->h = row_h;
    return out->y + row_h > top && out->y < c->bounds.y + c->bounds.h;
}

/* The icon record of row `index` of LIST_VIEW or TREE_VIEW `id`, the icon
 * array grown to the rows' capacity first. NULL for another kind, an unknown
 * id, an index outside the rows, or a failed allocation. */
static inline ui_row_icon_t* ui_list_row_icon(ui_context_t* ctx, int32_t id, int32_t index) {
    ui_component_t* c = ui_component_by_id(ctx, id);
    if (!c || !c->component_data)
        return NULL;
    ui_list_data_t* ld;
    if (c->type == UI_COMPONENT_LIST_VIEW)
        ld = &((ui_list_view_data_t*)c->component_data)->list;
    else if (c->type == UI_COMPONENT_TREE_VIEW)
        ld = &((ui_tree_view_data_t*)c->component_data)->list;
    else
        return NULL;
    if (index < 0 || index >= ld->count)
        return NULL;
    if (ld->icon_capacity < ld->capacity) {
        ui_row_icon_t* icons = (ui_row_icon_t*)malloc((size_t)ld->capacity * sizeof(ui_row_icon_t));
        if (!icons)
            return NULL;
        memset(icons, 0, (size_t)ld->capacity * sizeof(ui_row_icon_t));
        if (ld->icons) {
            memcpy(icons, ld->icons, (size_t)ld->icon_capacity * sizeof(ui_row_icon_t));
            free(ld->icons);
        }
        ld->icons = icons;
        ld->icon_capacity = ld->capacity;
    }
    return &ld->icons[index];
}

/* Give row `index` of a LIST_VIEW or TREE_VIEW the icon `icon` (UI_ICON_*,
 * UI_ICON_NONE for none) in `color` (0: the style's icon_fg). Icons are drawn
 * only when the view's style has an icon column (icon_px > 0). Cleared with the
 * rows by ui_component_collection_clear(). Returns 0, or -1 for another kind,
 * an unknown id, an index outside the rows, or a failed allocation. */
static inline int32_t ui_component_list_set_icon(ui_context_t* ctx, int32_t id, int32_t index,
                                                 uint32_t icon, uint32_t color) {
    ui_row_icon_t* r = ui_list_row_icon(ctx, id, index);
    if (!r)
        return -1;
    r->icon = icon;
    r->color = color;
    ui_mark_dirty(ctx);
    return 0;
}

/* Give row `index` of a LIST_VIEW or TREE_VIEW the badge `badge` (UI_BADGE_*,
 * UI_BADGE_NONE for none), drawn over the row's icon square as
 * ui_draw_icon_badged draws it -- the trust mark bottom-right, the link arrow
 * bottom-left -- when the view's style has an icon column, with or without an
 * icon. Cleared with the rows by ui_component_collection_clear().
 * Returns 0, or -1 for a value that is not a UI_BADGE_*, another kind, an
 * unknown id, an index outside the rows, or a failed allocation. */
static inline int32_t ui_component_list_set_badge(ui_context_t* ctx, int32_t id, int32_t index,
                                                  uint32_t badge) {
    if (!ui_badge_valid(badge))
        return -1;
    ui_row_icon_t* r = ui_list_row_icon(ctx, id, index);
    if (!r)
        return -1;
    r->badge = badge;
    ui_mark_dirty(ctx);
    return 0;
}

/* Give a LIST_VIEW `count` columns under a header row (count 0 removes them).
 * The array and the titles are copied; each item's text is then split at '\t'
 * into one cell per column. Returns 0, or -1 for another kind, an unknown id or
 * a failed allocation (the view keeps its previous columns). */
static inline int32_t ui_list_view_set_columns(ui_context_t* ctx, int32_t id,
                                               const ui_list_column_t* columns, int32_t count) {
    ui_component_t* c = ui_component_by_id(ctx, id);
    if (!c || c->type != UI_COMPONENT_LIST_VIEW || !c->component_data || count < 0 ||
        (count > 0 && !columns))
        return -1;
    ui_list_view_data_t* d = (ui_list_view_data_t*)c->component_data;
    ui_list_column_t* copy = NULL;
    if (count > 0) {
        copy = (ui_list_column_t*)malloc((size_t)count * sizeof(ui_list_column_t));
        if (!copy)
            return -1;
        memset(copy, 0, (size_t)count * sizeof(ui_list_column_t));
        for (int32_t i = 0; i < count; ++i) {
            const char* title = columns[i].title ? columns[i].title : "";
            const size_t len = strlen(title) + 1;
            copy[i].title = (char*)malloc(len);
            if (!copy[i].title) {
                int32_t n = i;
                ui_rows_free_columns(&copy, &n);
                return -1;
            }
            memcpy(copy[i].title, title, len);
            copy[i].width_px = columns[i].width_px;
            copy[i].align_right = columns[i].align_right;
        }
    }
    ui_rows_free_columns(&d->columns, &d->column_count);
    d->columns = copy;
    d->column_count = count;
    ui_mark_dirty(ctx);
    return 0;
}

/* Length in bytes (not code points) of a text-bearing component's string,
 * excluding the terminator. Returns 0 for NULL or missing data.
 *
 * Valid only for the kinds whose data starts with ui_text_data_t (LABEL,
 * BUTTON, TEXT_INPUT, CHECKBOX, DROPDOWN, MENU_ITEM); like the setter it does
 * not check the type, so any other kind yields a misread field. */
static inline int32_t ui_component_text_len(const ui_component_t* c) {
    if (!c || !c->component_data)
        return 0;
    /* For components that use ui_text_data_t as (or starting as) their data. */
    ui_text_data_t* td = (ui_text_data_t*)c->component_data;
    return td->text_len;
}

/* The text of a TEXT_INPUT, LABEL or MENU_ITEM ("" when it has none), or NULL
 * for another kind or an unknown id. The string belongs to the component and
 * is valid until its text next changes. */
static inline const char* ui_component_get_text(ui_context_t* ctx, int32_t id) {
    ui_component_t* c = ui_component_by_id(ctx, id);
    if (!c || !c->component_data ||
        (c->type != UI_COMPONENT_TEXT_INPUT && c->type != UI_COMPONENT_LABEL &&
         c->type != UI_COMPONENT_MENU_ITEM))
        return NULL;
    const ui_text_data_t* td = (const ui_text_data_t*)c->component_data;
    return td->text ? td->text : "";
}

/* Install a TEXT_INPUT's submit action, fired by Enter (libui_text_input.h).
 * Unlike ui_component_set_button_action this leaves the field unclickable, so
 * a click only focuses it. Returns 0, or -1 for another kind. */
static inline int32_t ui_component_set_submit_action(ui_context_t* ctx, int32_t id,
                                                     ui_button_click_cb_t cb, void* user) {
    ui_component_t* c = ui_component_by_id(ctx, id);
    if (!c || c->type != UI_COMPONENT_TEXT_INPUT)
        return -1;
    c->on_click = cb;
    c->on_click_user = user;
    return 0;
}

/* --- Requests ------------------------------------------------------------- */

/* Send `opcode` to the compositor from the event endpoint as an intent on the
 * window's loop; `on_reply` runs with the reply. Returns 0, or
 * WASMOS_ERR_GFX_NO_REPLY when the request could not be sent. */
static inline int32_t
ui_gfx_request(ui_context_t* ctx, int32_t opcode, int32_t arg0, int32_t arg1, int32_t arg2,
               int32_t arg3, void (*on_reply)(void* user, const wasmos_ipc_message_t* msg)) {
    if (wasmos_sys_intent_send(ui_ctx_loop(ctx),
                               ctx->gfx_endpoint,
                               ctx->event_endpoint,
                               opcode,
                               arg0,
                               arg1,
                               arg2,
                               arg3,
                               on_reply,
                               ctx,
                               NULL) != 0) {
        return WASMOS_ERR_GFX_NO_REPLY;
    }
    return 0;
}

/* The compositor's verdict in a reply: arg0 (a packed abi/errors.yaml code) for
 * GFX_IPC_RESP and GFX_IPC_ERROR, WASMOS_ERR_GFX_NO_REPLY for any other
 * message, which is a protocol fault rather than an answer. */
static inline int32_t ui_gfx_status(const wasmos_ipc_message_t* msg) {
    if (msg->type == GFX_IPC_RESP || msg->type == GFX_IPC_ERROR)
        return msg->arg0;
    return WASMOS_ERR_GFX_NO_REPLY;
}

/* --- Opening the window --------------------------------------------------- */

/* ui_open() failed at a step: the window is unusable. on_ready reports the
 * step's own code, and close_requested ends ui_run(). */
static inline void ui_open_fail(ui_context_t* ctx, int32_t status) {
    ctx->open_step = UI_OPEN_FAILED;
    ctx->close_requested = 1;
    if (ctx->on_ready)
        ctx->on_ready(
            ctx, status != WASMOS_ERR_NONE ? status : WASMOS_ERR_GFX_IO, ctx->on_ready_user);
}

static inline void ui_title_pump(ui_context_t* ctx);

static inline void ui_surface_end(ui_context_t* ctx);

/* The font's ascent arrived (or could not be had): the window is ready. A
 * refused GET_METRICS does not fail the open; text is then placed with an
 * estimate (Roboto's ascent is about 0.79 of its pixel height). */
static inline void ui_on_font_metrics(void* user, const wasmos_ipc_message_t* reply) {
    ui_context_t* ctx = (ui_context_t*)user;
    if (reply->type == FONT_IPC_RESP && reply->arg0 == WASMOS_ERR_NONE && reply->arg1 > 0 &&
        reply->arg1 <= ctx->font_px * 2) {
        ctx->font_ascent = reply->arg1;
    } else {
        ctx->font_ascent = (ctx->font_px * 4) / 5;
    }
    ctx->open_step = UI_OPEN_READY;
    ctx->dirty = 1;
    /* A window that can be drawn is the app being up. Announced explicitly:
     * the kernel's implicit READY comes only from a blocking receive, which a
     * libui app no longer makes, and a supervised one (the menu bar) would
     * otherwise be killed for never becoming ready. */
    if (!ctx->app || !ctx->app->ready_announced) {
        (void)wasmos_proc_notify_ready();
        if (ctx->app)
            ctx->app->ready_announced = 1;
    }
    ui_surface_end(ctx);
    ui_title_pump(ctx);
    ui_font_faces_open(ctx);
    ui_text_pump(ctx);
    if (ctx->on_ready)
        ctx->on_ready(ctx, WASMOS_ERR_NONE, ctx->on_ready_user);
}

static inline void ui_on_font_open(void* user, const wasmos_ipc_message_t* reply) {
    ui_context_t* ctx = (ui_context_t*)user;
    if (reply->type != FONT_IPC_RESP || reply->arg0 != WASMOS_ERR_NONE || reply->arg1 <= 0) {
        ui_open_fail(ctx, reply->arg0 < 0 ? reply->arg0 : WASMOS_ERR_FONT_IO);
        return;
    }
    ctx->font_handle = reply->arg1;
    ctx->open_step = UI_OPEN_METRICS;
    if (wasmos_sys_intent_send(ui_ctx_loop(ctx),
                               ctx->font_endpoint,
                               ctx->event_endpoint,
                               FONT_IPC_GET_METRICS_REQ,
                               ctx->font_handle,
                               0,
                               0,
                               0,
                               ui_on_font_metrics,
                               ctx,
                               NULL) != 0) {
        wasmos_ipc_message_t none;
        memset(&none, 0, sizeof(none));
        ui_on_font_metrics(ctx, &none);
    }
}

static inline void ui_open_font(ui_context_t* ctx) {
    ctx->open_step = UI_OPEN_FONT;
    /* A font service that ends before it first answers owes this endpoint no
     * hangup, so ask to hear of its end (doc 09, "Peer Hangup"). */
    (void)wasmos_ipc_peer_await(ctx->event_endpoint, ctx->font_endpoint);
    if (wasmos_sys_intent_send(ui_ctx_loop(ctx),
                               ctx->font_endpoint,
                               ctx->event_endpoint,
                               FONT_IPC_OPEN_FONT_REQ,
                               FONT_ID_ROBOTO,
                               ctx->font_px,
                               0,
                               0,
                               ui_on_font_open,
                               ctx,
                               NULL) != 0) {
        ui_open_fail(ctx, WASMOS_ERR_FONT_IO);
    }
}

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

static inline void ui_surface_start(ui_context_t* ctx, int32_t w, int32_t h);

static inline void ui_surface_release(int32_t buffer_id) {
    if (buffer_id <= 0)
        return;
    (void)wasmos_xfer_buffer_unmap(buffer_id);
    (void)wasmos_xfer_buffer_release(buffer_id);
}

/* Queue an attached surface for withdrawal. Without memory for its record the
 * surface is released at once: the compositor then holds a mapping of revoked
 * pages until the window ends, which costs it one of its capped mappings but
 * not correctness. */
static inline void ui_surface_retire(ui_context_t* ctx, int32_t buffer_id) {
    if (buffer_id <= 0)
        return;
    ui_retired_surface_t* r = (ui_retired_surface_t*)malloc(sizeof(*r));
    if (!r) {
        ui_surface_release(buffer_id);
        return;
    }
    r->ctx = ctx;
    r->buffer_id = buffer_id;
    r->detaching = 0;
    r->next = ctx->retiring;
    ctx->retiring = r;
}

static inline void ui_surface_retired_free(ui_context_t* ctx, ui_retired_surface_t* r) {
    for (ui_retired_surface_t** link = &ctx->retiring; *link; link = &(*link)->next) {
        if (*link == r) {
            *link = r->next;
            break;
        }
    }
    ui_surface_release(r->buffer_id);
    free(r);
}

static inline void ui_on_retired_detach(void* user, const wasmos_ipc_message_t* reply) {
    ui_retired_surface_t* r = (ui_retired_surface_t*)user;
    /* GFX_BUSY: the surface is still the window's current buffer; it is asked
     * again after the next successful present. Any other verdict means the
     * compositor no longer reads it. */
    if (ui_gfx_status(reply) == WASMOS_ERR_GFX_BUSY) {
        r->detaching = 0;
        return;
    }
    ui_surface_retired_free(r->ctx, r);
}

/* Send DETACH_SURFACE for every retired surface that has none in flight. A
 * surface whose DETACH cannot be sent is released at once. */
static inline void ui_surface_detach_retired(ui_context_t* ctx) {
    ui_retired_surface_t* r = ctx->retiring;
    while (r) {
        ui_retired_surface_t* next = r->next;
        if (!r->detaching) {
            r->detaching = 1;
            if (wasmos_sys_intent_send(ui_ctx_loop(ctx),
                                       ctx->gfx_endpoint,
                                       ctx->event_endpoint,
                                       GFX_IPC_DETACH_SURFACE,
                                       ctx->window_id,
                                       r->buffer_id,
                                       0,
                                       0,
                                       ui_on_retired_detach,
                                       r,
                                       NULL) != 0)
                ui_surface_retired_free(ctx, r);
        }
        r = next;
    }
}

static inline void ui_surface_end(ui_context_t* ctx) {
    ctx->surface_busy = 0;
    if (ctx->resize_w > 0 && ctx->resize_h > 0) {
        const int32_t w = ctx->resize_w;
        const int32_t h = ctx->resize_h;
        ctx->resize_w = ctx->resize_h = 0;
        if (w != ctx->width || h != ctx->height)
            ui_surface_start(ctx, w, h);
    }
}

static inline void ui_surface_failed(ui_context_t* ctx, int32_t status) {
    ui_surface_release(ctx->new_buffer_id);
    ctx->new_buffer_id = 0;
    ui_surface_release(ctx->new_back_buffer_id);
    ctx->new_back_buffer_id = 0;
    ctx->surface_busy = 0;
    if (ctx->open_step == UI_OPEN_SURFACE) {
        ui_open_fail(ctx, status);
        return;
    }
    /* A failed resize keeps the current surface; the window draws at its old
     * size until the next RESIZE. */
    ui_surface_end(ctx);
}

/* Make the prepared pair the window's surfaces: new_* becomes the back
 * surface the next frame is drawn into, new_back_* (when it was had) the
 * other. The pair it replaces is retired. */
static inline void ui_surface_install(ui_context_t* ctx) {
    const int32_t first = (ctx->mapped_base == NULL);
    ui_surface_retire(ctx, ctx->buffer_id);
    ui_surface_retire(ctx, ctx->front_buffer_id);
    ctx->buffer_id = ctx->new_buffer_id;
    ctx->borrow_id = ctx->new_borrow_id;
    ctx->mapped_base = ptr_cast(uint8_t, (uint32_t)ctx->new_mapped);
    ctx->front_buffer_id = ctx->new_back_buffer_id;
    ctx->front_borrow_id = ctx->new_back_buffer_id ? ctx->new_back_borrow_id : 0;
    ctx->front_mapped =
        ctx->new_back_buffer_id ? ptr_cast(uint8_t, (uint32_t)ctx->new_back_mapped) : NULL;
    ctx->stride_bytes = ctx->new_stride;
    ctx->damage_offset = ctx->new_surface_bytes;
    ctx->width = ctx->surface_w;
    ctx->height = ctx->surface_h;
    ctx->new_buffer_id = 0;
    ctx->new_back_buffer_id = 0;
    if (first) {
        ctx->pointer_x = ctx->width / 2;
        ctx->pointer_y = ctx->height / 2;
    } else {
        if (ctx->pointer_x >= ctx->width)
            ctx->pointer_x = ctx->width - 1;
        if (ctx->pointer_y >= ctx->height)
            ctx->pointer_y = ctx->height - 1;
    }
    ui_component_t* root = ui_component_by_id(ctx, ctx->root_id);
    if (root) {
        root->bounds.w = ctx->width;
        root->bounds.h = ctx->height;
    }
    ctx->dirty = 1;
    if (ctx->open_step == UI_OPEN_SURFACE) {
        /* surface_busy stays set until the font is open, so a RESIZE that
         * arrives meanwhile is remembered and exchanged by ui_on_font_open. */
        ui_open_font(ctx);
        return;
    }
    ui_surface_end(ctx);
}

/* Acquire, lend READ and map one surface of the size GET_SURFACE_SPEC gave
 * (pixels, then the damage list), writing its ids and offset. Returns 0, or
 * the failing call's packed status with nothing left held. */
static inline int32_t ui_surface_make(ui_context_t* ctx, int32_t* buffer_id, int32_t* borrow_id,
                                      int32_t* mapped) {
    /* The damage list rides in the same buffer, past the pixels: the
     * compositor already holds this surface mapped, so a present's damage
     * needs no second buffer, borrow or mapping. Buffer and borrow ids are
     * issued from 1, so a zero is as impossible as a negative and is reported
     * rather than used. */
    const int32_t damage_bytes = UI_MAX_DAMAGE_RECTS * (int32_t)sizeof(gfx_rect_t);
    const int32_t id = wasmos_xfer_buffer_acquire(ctx->new_surface_bytes + damage_bytes);
    if (id <= 0)
        return id < 0 ? id : WASMOS_ERR_XFER_BUFFER_INTERNAL;
    const int32_t borrow =
        wasmos_xfer_buffer_borrow(ctx->gfx_endpoint, id, WASMOS_BUFFER_GRANT_READ);
    if (borrow <= 0) {
        ui_surface_release(id);
        return borrow < 0 ? borrow : WASMOS_ERR_XFER_BUFFER_INTERNAL;
    }
    const int32_t at = wasmos_xfer_buffer_map(id);
    if (at < 0) {
        ui_surface_release(id);
        return at;
    }
    *buffer_id = id;
    *borrow_id = borrow;
    *mapped = at;
    return 0;
}

/* The second surface of the pair is attached, or could not be had: either
 * way the pair is installed (without a second surface the window draws into
 * its one surface, as a single-buffered window would). */
static inline void ui_on_surface_back_attach(void* user, const wasmos_ipc_message_t* reply) {
    ui_context_t* ctx = (ui_context_t*)user;
    if (ui_gfx_status(reply) != WASMOS_ERR_NONE) {
        ui_surface_release(ctx->new_back_buffer_id);
        ctx->new_back_buffer_id = 0;
    }
    ui_surface_install(ctx);
}

static inline void ui_on_surface_attach(void* user, const wasmos_ipc_message_t* reply) {
    ui_context_t* ctx = (ui_context_t*)user;
    const int32_t status = ui_gfx_status(reply);
    /* A window resized between the spec and the first attach refuses a
     * surface of the old size: a fresh spec, at the size the compositor
     * announced meanwhile when it did, gives the new one. */
    if (status == WASMOS_ERR_GFX_INVALID && ctx->open_step == UI_OPEN_SURFACE &&
        ctx->surface_refusals < UI_SURFACE_REFUSALS_MAX) {
        int32_t w = ctx->surface_w;
        int32_t h = ctx->surface_h;
        if (ctx->resize_w > 0 && ctx->resize_h > 0) {
            w = ctx->resize_w;
            h = ctx->resize_h;
            ctx->resize_w = ctx->resize_h = 0;
        }
        ctx->surface_refusals++;
        ui_surface_release(ctx->new_buffer_id);
        ctx->new_buffer_id = 0;
        ctx->surface_busy = 0;
        ui_surface_start(ctx, w, h);
        return;
    }
    if (status != WASMOS_ERR_NONE) {
        ui_surface_failed(ctx, status);
        return;
    }
    /* The first surface is attached; prepare and attach its partner. */
    if (ui_surface_make(
            ctx, &ctx->new_back_buffer_id, &ctx->new_back_borrow_id, &ctx->new_back_mapped) != 0) {
        ctx->new_back_buffer_id = 0;
        ui_surface_install(ctx);
        return;
    }
    if (ui_gfx_request(ctx,
                       GFX_IPC_ATTACH_SURFACE,
                       ctx->window_id,
                       ctx->new_back_buffer_id,
                       ctx->new_back_borrow_id,
                       0,
                       ui_on_surface_back_attach) != 0) {
        ui_surface_release(ctx->new_back_buffer_id);
        ctx->new_back_buffer_id = 0;
        ui_surface_install(ctx);
    }
}

static inline void ui_on_surface_spec(void* user, const wasmos_ipc_message_t* reply) {
    ui_context_t* ctx = (ui_context_t*)user;
    const int32_t status = ui_gfx_status(reply);
    if (status != WASMOS_ERR_NONE) {
        ui_surface_failed(ctx, status);
        return;
    }
    const int32_t stride = reply->arg1;
    const int32_t surface_bytes = reply->arg2;
    if (surface_bytes <= 0) {
        ui_surface_failed(ctx, WASMOS_ERR_GFX_IO);
        return;
    }
    ctx->new_stride = stride;
    ctx->new_surface_bytes = surface_bytes;
    const int32_t made =
        ui_surface_make(ctx, &ctx->new_buffer_id, &ctx->new_borrow_id, &ctx->new_mapped);
    if (made != 0) {
        ctx->new_buffer_id = 0;
        ui_surface_failed(ctx, made);
        return;
    }
    const int32_t rc = ui_gfx_request(ctx,
                                      GFX_IPC_ATTACH_SURFACE,
                                      ctx->window_id,
                                      ctx->new_buffer_id,
                                      ctx->new_borrow_id,
                                      0,
                                      ui_on_surface_attach);
    if (rc != 0)
        ui_surface_failed(ctx, rc);
}

/* Start a surface exchange for a w x h window, or remember the size when one
 * is already in flight. */
static inline void ui_surface_start(ui_context_t* ctx, int32_t w, int32_t h) {
    if (w <= 0 || h <= 0)
        return;
    if (ctx->surface_busy) {
        ctx->resize_w = w;
        ctx->resize_h = h;
        return;
    }
    ctx->surface_busy = 1;
    ctx->surface_w = w;
    ctx->surface_h = h;
    const int32_t rc =
        ui_gfx_request(ctx, GFX_IPC_GET_SURFACE_SPEC, ctx->window_id, 0, 0, 0, ui_on_surface_spec);
    if (rc != 0)
        ui_surface_failed(ctx, rc);
}

/* --- Opening: the steps before the surface ---------------------------------- */

static inline void ui_on_window_move(void* user, const wasmos_ipc_message_t* reply) {
    ui_context_t* ctx = (ui_context_t*)user;
    const int32_t status = ui_gfx_status(reply);
    if (status != WASMOS_ERR_NONE) {
        ui_open_fail(ctx, status);
        return;
    }
    ctx->open_step = UI_OPEN_SURFACE;
    ui_surface_start(ctx, ctx->surface_w, ctx->surface_h);
}

static inline void ui_on_window_flags(void* user, const wasmos_ipc_message_t* reply) {
    ui_context_t* ctx = (ui_context_t*)user;
    const int32_t status = ui_gfx_status(reply);
    if (status != WASMOS_ERR_NONE) {
        ui_open_fail(ctx, status);
        return;
    }
    ctx->open_step = UI_OPEN_MOVE;
    const int32_t rc =
        ui_gfx_request(ctx, GFX_IPC_MOVE_WINDOW, ctx->window_id, 0, 0, 0, ui_on_window_move);
    if (rc != 0)
        ui_open_fail(ctx, rc);
}

static inline void ui_on_open_flags(void* user, const wasmos_ipc_message_t* reply) {
    ui_context_t* ctx = (ui_context_t*)user;
    const int32_t status = ui_gfx_status(reply);
    if (status != WASMOS_ERR_NONE) {
        ui_open_fail(ctx, status);
        return;
    }
    ctx->open_step = UI_OPEN_SURFACE;
    ui_surface_start(ctx, ctx->surface_w, ctx->surface_h);
}

static inline void ui_on_window_create(void* user, const wasmos_ipc_message_t* reply) {
    ui_context_t* ctx = (ui_context_t*)user;
    const int32_t status = ui_gfx_status(reply);
    if (status != WASMOS_ERR_NONE || reply->arg1 <= 0) {
        ui_open_fail(ctx, status != WASMOS_ERR_NONE ? status : WASMOS_ERR_GFX_IO);
        return;
    }
    ctx->window_id = reply->arg1;
    if (!ctx->open_menu_bar && ctx->open_window_flags != 0) {
        /* Before the first present, so an INVISIBLE window is never seen. */
        ctx->open_step = UI_OPEN_FLAGS;
        const int32_t rc = ui_gfx_request(ctx,
                                          GFX_IPC_SET_WINDOW_FLAGS,
                                          ctx->window_id,
                                          (int32_t)ctx->open_window_flags,
                                          0,
                                          0,
                                          ui_on_open_flags);
        if (rc != 0)
            ui_open_fail(ctx, rc);
        return;
    }
    if (ctx->open_menu_bar || ctx->open_desktop) {
        /* The bar and the desktop are pinned to the top-left, each in its
         * layer, and neither is itself a manageable window. */
        const uint32_t layer =
            ctx->open_menu_bar ? GFX_WINDOW_FLAG_TOPMOST : GFX_WINDOW_FLAG_BOTTOM;
        ctx->open_step = UI_OPEN_FLAGS;
        const int32_t rc = ui_gfx_request(
            ctx,
            GFX_IPC_SET_WINDOW_FLAGS,
            ctx->window_id,
            (int32_t)(layer | GFX_WINDOW_FLAG_NO_CHROME | GFX_WINDOW_FLAG_NO_TASK_LIST),
            0,
            0,
            ui_on_window_flags);
        if (rc != 0)
            ui_open_fail(ctx, rc);
        return;
    }
    ctx->open_step = UI_OPEN_SURFACE;
    ui_surface_start(ctx, ctx->surface_w, ctx->surface_h);
}

static inline void ui_open_create(ui_context_t* ctx) {
    ctx->open_step = UI_OPEN_CREATE;
    /* Sent from the event endpoint, which makes it the window's owner endpoint:
     * the compositor pushes this window's events there. */
    const int32_t rc =
        ui_gfx_request(ctx,
                       GFX_IPC_CREATE_WINDOW,
                       ctx->surface_w,
                       ctx->surface_h,
                       (int32_t)GFX_IPC_ABI_MAGIC,
                       (int32_t)gfx_ipc_header_pack(GFX_IPC_ABI_VERSION, GFX_IPC_CREATE_WINDOW),
                       ui_on_window_create);
    if (rc != 0)
        ui_open_fail(ctx, rc);
}

static inline void ui_on_display_info(void* user, const wasmos_ipc_message_t* reply) {
    ui_context_t* ctx = (ui_context_t*)user;
    const int32_t status = ui_gfx_status(reply);
    if (status != WASMOS_ERR_NONE || reply->arg1 <= 0) {
        ui_open_fail(ctx, status != WASMOS_ERR_NONE ? status : WASMOS_ERR_GFX_IO);
        return;
    }
    ctx->surface_w = reply->arg1; /* the full display width */
    ctx->display_w = reply->arg1;
    ctx->display_h = reply->arg2 > 0 ? reply->arg2 : 0;
    if (ctx->open_desktop) {
        if (reply->arg2 <= 0) {
            ui_open_fail(ctx, WASMOS_ERR_GFX_IO);
            return;
        }
        ctx->surface_h = reply->arg2; /* and height */
    }
    ui_open_create(ctx);
}

/* Both services are known: start creating the window. */
static inline void ui_open_services_bound(ui_context_t* ctx) {
    if (ctx->open_step != UI_OPEN_WAIT_SERVICES || ctx->gfx_endpoint < 0 || ctx->font_endpoint < 0)
        return;
    /* Only the first binding is used; a restarted compositor or font service
     * takes this window with it (WASMOS_IPC_HANGUP), so later binds are not
     * followed. */
    wasmos_sys_svc_watch_stop(&ctx->gfx_watch);
    wasmos_sys_svc_watch_stop(&ctx->font_watch);
    /* A compositor that ends before it first answers owes this endpoint no
     * hangup; ask to hear of its end (doc 09, "Peer Hangup"). */
    (void)wasmos_ipc_peer_await(ctx->event_endpoint, ctx->gfx_endpoint);
    if (ctx->open_menu_bar || ctx->open_desktop) {
        ctx->open_step = UI_OPEN_DISPLAY_INFO;
        const int32_t rc =
            ui_gfx_request(ctx, GFX_IPC_GET_DISPLAY_INFO, 0, 0, 0, 0, ui_on_display_info);
        if (rc != 0)
            ui_open_fail(ctx, rc);
        return;
    }
    ui_open_create(ctx);
}

static inline void ui_on_gfx_bound(void* user, wasmos_sys_svc_watch_t* watch, int32_t endpoint) {
    ui_context_t* ctx = (ui_context_t*)user;
    (void)watch;
    if (ctx->gfx_endpoint < 0) {
        ctx->gfx_endpoint = endpoint;
        if (wasmos_gfx_events_bind(&ctx->events, endpoint) != 0) {
            ui_open_fail(ctx, WASMOS_ERR_GFX_IO);
            return;
        }
    }
    ui_open_services_bound(ctx);
}

/* A service watch ended on its own (a refused subscription or lookup): the
 * window cannot open. The other watch is stopped and the open fails once. */
static inline void ui_on_watch_failed(void* user, wasmos_sys_svc_watch_t* watch, int32_t status) {
    ui_context_t* ctx = (ui_context_t*)user;
    (void)watch;
    if (ctx->open_step != UI_OPEN_WAIT_SERVICES)
        return;
    wasmos_sys_svc_watch_stop(&ctx->gfx_watch);
    wasmos_sys_svc_watch_stop(&ctx->font_watch);
    ui_open_fail(ctx, status < 0 ? status : WASMOS_ERR_GFX_NO_REPLY);
}

static inline void ui_on_font_bound(void* user, wasmos_sys_svc_watch_t* watch, int32_t endpoint) {
    ui_context_t* ctx = (ui_context_t*)user;
    (void)watch;
    if (ctx->font_endpoint < 0)
        ctx->font_endpoint = endpoint;
    ui_open_services_bound(ctx);
}

/* --- Title ------------------------------------------------------------------ */

static inline void ui_on_title_set(void* user, const wasmos_ipc_message_t* reply) {
    ui_context_t* ctx = (ui_context_t*)user;
    (void)reply;
    /* Releasing the buffer cascade-revokes the compositor's borrow. */
    ui_surface_release(ctx->title_buffer_id);
    ctx->title_buffer_id = 0;
    ui_title_pump(ctx);
}

/* Send the latest title asked for, once the window exists and no title request
 * is in flight. */
static inline void ui_title_pump(ui_context_t* ctx) {
    if (!ctx->title_pending || ctx->title_buffer_id > 0 || ctx->window_id <= 0 ||
        ctx->open_step != UI_OPEN_READY)
        return;
    const int32_t len = (int32_t)strlen(ctx->title);
    ctx->title_pending = 0;
    /* The title travels in a transfer buffer this client OWNS and lends READ to
     * the compositor until it answers: the client of an exchange owns the
     * buffer and the server is a transient grantee
     * (docs/architecture/12-dma-transfers.md). No write-back after the copy --
     * the mapping IS the buffer's frames on both runtimes. */
    const int32_t buffer_id = wasmos_xfer_buffer_acquire(UI_PAGE_SIZE);
    if (buffer_id <= 0)
        return;
    const int32_t borrow_id =
        wasmos_xfer_buffer_borrow(ctx->gfx_endpoint, buffer_id, WASMOS_BUFFER_GRANT_READ);
    const int32_t mapped = borrow_id > 0 ? wasmos_xfer_buffer_map(buffer_id) : -1;
    if (mapped < 0) {
        (void)wasmos_xfer_buffer_release(buffer_id);
        return;
    }
    uint8_t* ptr = ptr_cast(uint8_t, (uint32_t)mapped);
    memcpy(ptr, ctx->title, (size_t)len);
    ptr[len] = '\0';
    ctx->title_buffer_id = buffer_id;
    if (ui_gfx_request(ctx,
                       GFX_IPC_SET_WINDOW_TITLE,
                       ctx->window_id,
                       buffer_id,
                       borrow_id,
                       len,
                       ui_on_title_set) != 0) {
        ui_surface_release(buffer_id);
        ctx->title_buffer_id = 0;
    }
}

/* Set the window title shown in the compositor chrome and task list. Returns
 * WASMOS_ERR_NONE once the title is recorded, or WASMOS_ERR_GFX_INVALID for a
 * title that is empty or longer than 47 bytes (the limit is a refusal, not a
 * truncation). The request is sent when the window exists and no earlier title
 * is in flight; a title set again meanwhile replaces it, and only the latest is
 * sent. Never blocks. */
static inline int32_t ui_window_set_title(ui_context_t* ctx, const char* title) {
    if (!ctx || !title)
        return WASMOS_ERR_GFX_INVALID;
    const size_t len = strlen(title);
    if (len == 0 || len >= sizeof(ctx->title))
        return WASMOS_ERR_GFX_INVALID;
    memcpy(ctx->title, title, len + 1);
    ctx->title_pending = 1;
    ui_title_pump(ctx);
    return WASMOS_ERR_NONE;
}

/* --- Window requests ---------------------------------------------------------- */

static inline void ui_on_window_request(void* user, const wasmos_ipc_message_t* reply) {
    (void)user;
    (void)reply;
}

/* Send a request about the open window to the compositor; the compositor
 * handles one endpoint's requests in order, so several sent in a row apply in
 * that order. Returns 0, WASMOS_ERR_GFX_INVALID before the window exists, or
 * WASMOS_ERR_GFX_NO_REPLY when it could not be sent. The answer is not
 * reported: these only fail for a window that is gone. */
static inline int32_t ui_window_request(ui_context_t* ctx, int32_t opcode, int32_t arg1) {
    if (!ctx || ctx->window_id <= 0 || ctx->gfx_endpoint < 0)
        return WASMOS_ERR_GFX_INVALID;
    return ui_gfx_request(ctx, opcode, ctx->window_id, arg1, 0, 0, ui_on_window_request);
}

static inline void ui_on_window_position(void* user, const wasmos_ipc_message_t* reply) {
    ui_context_t* ctx = (ui_context_t*)user;
    void (*cb)(ui_context_t*, int32_t, int32_t, int32_t, void*) = ctx->locate_cb;
    ctx->locate_cb = NULL;
    const int32_t status = ui_gfx_status(reply);
    if (cb)
        cb(ctx,
           status,
           status == WASMOS_ERR_NONE ? reply->arg1 : 0,
           status == WASMOS_ERR_NONE ? reply->arg2 : 0,
           ctx->locate_user);
}

/* Ask where the window's content is on screen (GFX_IPC_GET_WINDOW_POSITION):
 * `cb` is called from the window's loop with the compositor's status and the
 * screen position of the content's top-left pixel, to which window coordinates
 * are relative. One question at a time: WASMOS_ERR_GFX_BUSY while one is in
 * flight, WASMOS_ERR_GFX_INVALID before the window exists or for a NULL `cb`,
 * WASMOS_ERR_GFX_NO_REPLY when it could not be sent; `cb` is called only after
 * WASMOS_ERR_NONE. The answer is the position when the compositor served it. */
static inline int32_t ui_window_locate(ui_context_t* ctx,
                                       void (*cb)(ui_context_t* ctx, int32_t status, int32_t x,
                                                  int32_t y, void* user),
                                       void* user) {
    if (!ctx || !cb || ctx->window_id <= 0 || ctx->gfx_endpoint < 0)
        return WASMOS_ERR_GFX_INVALID;
    if (ctx->locate_cb)
        return WASMOS_ERR_GFX_BUSY;
    const int32_t rc = ui_gfx_request(
        ctx, GFX_IPC_GET_WINDOW_POSITION, ctx->window_id, 0, 0, 0, ui_on_window_position);
    if (rc != 0)
        return rc;
    ctx->locate_cb = cb;
    ctx->locate_user = user;
    return WASMOS_ERR_NONE;
}

/* Replace the window's GFX_WINDOW_FLAG_* flags (INVISIBLE hides it). */
static inline int32_t ui_window_set_flags(ui_context_t* ctx, uint32_t flags) {
    return ui_window_request(ctx, GFX_IPC_SET_WINDOW_FLAGS, (int32_t)flags);
}

/* Hear the compositor's GFX_EVENT_SPACES for this window: `cb` (NULL stops)
 * gets the active space's position and the number of spaces after every
 * change. Only a GFX_WINDOW_FLAG_ALL_SPACES window is sent the event. */
static inline void ui_window_on_spaces(ui_context_t* ctx,
                                       void (*cb)(ui_context_t* ctx, int32_t active, int32_t count,
                                                  void* user),
                                       void* user) {
    if (!ctx)
        return;
    ctx->on_spaces = cb;
    ctx->on_spaces_user = user;
}

/* Make the window transient for compositor window `parent_window_id` (0
 * clears): centred over it, kept above it, and taking its focus while visible
 * (GFX_IPC_SET_WINDOW_PARENT). Another process's window must have allowed this
 * process (ui_window_allow_transient). */
static inline int32_t ui_window_set_parent(ui_context_t* ctx, int32_t parent_window_id) {
    return ui_window_request(ctx, GFX_IPC_SET_WINDOW_PARENT, parent_window_id);
}

/* Let the process owning `endpoint` make its windows transient for this one
 * (GFX_IPC_ALLOW_TRANSIENT; 0 withdraws): what an app grants a dialog
 * service before it asks it for a dialog. */
static inline int32_t ui_window_allow_transient(ui_context_t* ctx, int32_t endpoint) {
    return ui_window_request(ctx, GFX_IPC_ALLOW_TRANSIENT, endpoint);
}

/* Raise the window and give it the keyboard. */
static inline int32_t ui_window_focus(ui_context_t* ctx) {
    return ui_window_request(ctx, GFX_IPC_FOCUS_WINDOW, 0);
}

/* --- Events ------------------------------------------------------------------ */

static inline int32_t ui_loop_handle_event(ui_context_t* ctx, const gfx_event_record_t* ev);

static inline void ui_on_gfx_event(void* user, const gfx_event_record_t* ev) {
    (void)ui_loop_handle_event((ui_context_t*)user, ev);
}

/* A peer ended (doc 09, "Peer Hangup"): the compositor or the font service
 * takes the window with it; any other endpoint is the app's to handle. */
static inline void ui_on_hangup(void* user, const wasmos_ipc_message_t* msg) {
    ui_context_t* ctx = (ui_context_t*)user;
    if ((ctx->gfx_endpoint >= 0 && msg->arg0 == ctx->gfx_endpoint) ||
        (ctx->font_endpoint >= 0 && msg->arg0 == ctx->font_endpoint)) {
        ui_peer_gone(ctx);
        return;
    }
    if (ctx->on_hangup)
        ctx->on_hangup(ctx, msg);
}

/* --- ui_open ------------------------------------------------------------------- */

/* The part of opening a window that has nothing to do with where it runs:
 * zero the context, fill in what ui_open*() asked for and create the root
 * component, so the app can build its tree at once. */
static inline int32_t ui_ctx_setup(ui_context_t* ctx, int32_t proc_endpoint, int32_t width,
                                   int32_t height, int32_t kind, uint32_t window_flags,
                                   ui_ready_cb_t on_ready, void* user) {
    const int32_t menu_bar = kind == UI_OPEN_KIND_MENU_BAR;
    memset(ctx, 0, sizeof(*ctx));
    ctx->proc_endpoint = proc_endpoint;
    ctx->open_window_flags = window_flags;
    ctx->gfx_endpoint = -1;
    ctx->font_endpoint = -1;
    ctx->on_ready = on_ready;
    ctx->on_ready_user = user;
    ctx->open_menu_bar = menu_bar;
    ctx->open_desktop = kind == UI_OPEN_KIND_DESKTOP;
    ctx->req_id = UI_REQ_BASE;
    ctx->font_px = menu_bar ? 13 : 14;
    ctx->next_component_id = 1;
    ctx->surface_w = width;
    ctx->surface_h = height;
    ctx->event_endpoint = -1;
    if (ui_components_reserve(ctx, UI_COMPONENTS_INITIAL_CAP) != 0)
        return -1;
    ui_init_component_ops();
    ctx->root_id = menu_bar ? ui_component_create_menu_bar(ctx) : ui_component_create_panel(ctx);
    ui_component_t* root = ui_component_by_id(ctx, ctx->root_id);
    if (!root)
        return -1;
    root->bounds.x = 0;
    root->bounds.y = 0;
    root->bounds.w = width;
    root->bounds.h = height;
    if (menu_bar) {
        root->padding_px = 2;
        root->gap_px = 0;
        root->bg_color = 0xFF1A2233u;
    } else if (ctx->open_desktop) {
        root->padding_px = 0;
        root->gap_px = 0;
        root->bg_color = 0xFF101820u;
    } else {
        root->padding_px = 8;
        root->gap_px = 8;
        root->bg_color = 0xFF202833u;
    }
    ctx->open_step = UI_OPEN_WAIT_SERVICES;
    return 0;
}

/* A window of its own: its own endpoint and loop, and its own lookups of the
 * gfx and font services. */
static inline int32_t ui_open_common(ui_context_t* ctx, int32_t proc_endpoint, int32_t width,
                                     int32_t height, int32_t kind, uint32_t window_flags,
                                     ui_ready_cb_t on_ready, void* user) {
    if (ui_ctx_setup(ctx, proc_endpoint, width, height, kind, window_flags, on_ready, user) != 0)
        return -1;
    ctx->event_endpoint = wasmos_ipc_create_endpoint();
    if (ctx->event_endpoint < 0)
        return -1;
    wasmos_sys_event_loop_init(&ctx->loop, ctx->event_endpoint, UI_REQ_BASE);
    if (wasmos_gfx_events_init(
            &ctx->events, &ctx->loop, ctx->event_endpoint, ui_on_gfx_event, ctx) != 0 ||
        wasmos_sys_event_register(&ctx->loop, WASMOS_IPC_HANGUP, ui_on_hangup, ctx) != 0 ||
        wasmos_sys_svc_watch_set_init(&ctx->watches, &ctx->loop, proc_endpoint) != 0)
        return -1;
    if (wasmos_sys_svc_watch_start(
            &ctx->watches, &ctx->gfx_watch, "gfx", 0, ui_on_gfx_bound, ui_on_watch_failed, ctx) !=
            0 ||
        wasmos_sys_svc_watch_start(&ctx->watches,
                                   &ctx->font_watch,
                                   "font",
                                   0,
                                   ui_on_font_bound,
                                   ui_on_watch_failed,
                                   ctx) != 0)
        return -1;
    return 0;
}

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
static inline int32_t ui_open(ui_context_t* ctx, int32_t proc_endpoint, int32_t width,
                              int32_t height, ui_ready_cb_t on_ready, void* user) {
    if (!ctx || proc_endpoint <= 0 || width <= 0 || height <= 0)
        return -1;
    return ui_open_common(
        ctx, proc_endpoint, width, height, UI_OPEN_KIND_WINDOW, 0, on_ready, user);
}

/* ui_open() for a window created with GFX_WINDOW_FLAG_* `flags` set before
 * anything of it is shown: a window opened INVISIBLE (a dialog that waits for
 * its first request) is never seen until ui_window_set_flags clears it. */
static inline int32_t ui_open_with_flags(ui_context_t* ctx, int32_t proc_endpoint, int32_t width,
                                         int32_t height, uint32_t flags, ui_ready_cb_t on_ready,
                                         void* user) {
    if (!ctx || proc_endpoint <= 0 || width <= 0 || height <= 0)
        return -1;
    return ui_open_common(
        ctx, proc_endpoint, width, height, UI_OPEN_KIND_WINDOW, flags, on_ready, user);
}

/* ui_open() for the system menu bar: a window the full display width by 28 px,
 * pinned to the top-left and marked TOPMOST | NO_CHROME | NO_TASK_LIST, so it
 * is not itself a manageable window. The root is a MENU_BAR (horizontal
 * layout) rather than a PANEL, and the font is 13 px instead of 14. Only one
 * menu bar makes sense per display; nothing here enforces that. */
static inline int32_t ui_open_menu_bar(ui_context_t* ctx, int32_t proc_endpoint,
                                       ui_ready_cb_t on_ready, void* user) {
    if (!ctx || proc_endpoint <= 0)
        return -1;
    return ui_open_common(ctx, proc_endpoint, 0, 28, UI_OPEN_KIND_MENU_BAR, 0, on_ready, user);
}

/* The window's event loop: register an app's own message handlers on it and
 * send the app's own requests from it as intents (their source endpoint is
 * ctx->event_endpoint). libui owns the handlers for GFX_IPC_EVENTS_PENDING,
 * WASMOS_IPC_HANGUP (see ctx->on_hangup) and the service-name events. */
static inline wasmos_sys_event_loop_t* ui_loop(ui_context_t* ctx) {
    return ctx ? ui_ctx_loop(ctx) : NULL;
}

/* --- Several windows on one loop (ui_app_t) ------------------------------------ */

/* The app window an event is for: the one whose window id it names (arg0), or
 * the one owning the menu popup it names. NULL when none does. */
static inline ui_context_t* ui_app_window_for(ui_app_t* app, int32_t window_id) {
    for (ui_context_t* w = app->windows; w; w = w->app_next) {
        if (w->window_id > 0 && w->window_id == window_id)
            return w;
    }
    for (ui_context_t* w = app->windows; w; w = w->app_next) {
        for (int32_t i = 0; i < w->component_count; ++i) {
            const ui_component_t* c = &w->components[i];
            if (c->type != UI_COMPONENT_MENU_ITEM || !c->component_data)
                continue;
            const ui_menu_item_data_t* d = (const ui_menu_item_data_t*)c->component_data;
            if (d->popup_win_id > 0 && d->popup_win_id == window_id)
                return w;
        }
    }
    return NULL;
}

static inline void ui_app_on_gfx_event(void* user, const gfx_event_record_t* ev) {
    ui_context_t* w = ui_app_window_for((ui_app_t*)user, (int32_t)ev->window_id);
    if (w)
        (void)ui_loop_handle_event(w, ev);
}

/* A hangup concerns every window: the compositor or the font service ending
 * takes them all; any other endpoint reaches each window's on_hangup. */
static inline void ui_app_on_hangup(void* user, const wasmos_ipc_message_t* msg) {
    ui_app_t* app = (ui_app_t*)user;
    for (ui_context_t* w = app->windows; w; w = w->app_next)
        ui_on_hangup(w, msg);
}

/* Both services are bound: every window still waiting for them goes on. */
static inline void ui_app_services_ready(ui_app_t* app) {
    if (app->gfx_endpoint < 0 || app->font_endpoint < 0)
        return;
    for (ui_context_t* w = app->windows; w; w = w->app_next) {
        if (w->open_step != UI_OPEN_WAIT_SERVICES || w->gfx_endpoint >= 0)
            continue;
        w->gfx_endpoint = app->gfx_endpoint;
        w->font_endpoint = app->font_endpoint;
        ui_open_services_bound(w);
    }
}

static inline void ui_app_on_gfx_bound(void* user, wasmos_sys_svc_watch_t* watch,
                                       int32_t endpoint) {
    ui_app_t* app = (ui_app_t*)user;
    wasmos_sys_svc_watch_stop(watch);
    app->gfx_endpoint = endpoint;
    if (wasmos_gfx_events_bind(&app->events, endpoint) != 0) {
        for (ui_context_t* w = app->windows; w; w = w->app_next) {
            if (w->open_step == UI_OPEN_WAIT_SERVICES)
                ui_open_fail(w, WASMOS_ERR_GFX_IO);
        }
        return;
    }
    ui_app_services_ready(app);
}

static inline void ui_app_on_font_bound(void* user, wasmos_sys_svc_watch_t* watch,
                                        int32_t endpoint) {
    ui_app_t* app = (ui_app_t*)user;
    wasmos_sys_svc_watch_stop(watch);
    app->font_endpoint = endpoint;
    ui_app_services_ready(app);
}

static inline void ui_app_on_watch_failed(void* user, wasmos_sys_svc_watch_t* watch,
                                          int32_t status) {
    (void)watch;
    ui_app_t* app = (ui_app_t*)user;
    for (ui_context_t* w = app->windows; w; w = w->app_next) {
        if (w->open_step == UI_OPEN_WAIT_SERVICES)
            ui_open_fail(w, status);
    }
}

/* Set up an app for several windows on one loop: an endpoint of its own, the
 * loop on it with libui's EVENTS_PENDING and HANGUP handlers, and the watches that
 * find the gfx and font services. `proc_endpoint` is the process-manager
 * endpoint from startup arg 0. Returns 0, or -1 when the endpoint, a handler
 * slot or a watch could not be had. */
static inline int32_t ui_app_init(ui_app_t* app, int32_t proc_endpoint) {
    if (!app || proc_endpoint <= 0)
        return -1;
    memset(app, 0, sizeof(*app));
    app->proc_endpoint = proc_endpoint;
    app->gfx_endpoint = -1;
    app->font_endpoint = -1;
    app->endpoint = wasmos_ipc_create_endpoint();
    if (app->endpoint < 0)
        return -1;
    wasmos_sys_event_loop_init(&app->loop, app->endpoint, UI_REQ_BASE);
    if (wasmos_gfx_events_init(&app->events, &app->loop, app->endpoint, ui_app_on_gfx_event, app) !=
            0 ||
        wasmos_sys_event_register(&app->loop, WASMOS_IPC_HANGUP, ui_app_on_hangup, app) != 0 ||
        wasmos_sys_svc_watch_set_init(&app->watches, &app->loop, proc_endpoint) != 0 ||
        wasmos_sys_svc_watch_start(&app->watches,
                                   &app->gfx_watch,
                                   "gfx",
                                   0,
                                   ui_app_on_gfx_bound,
                                   ui_app_on_watch_failed,
                                   app) != 0 ||
        wasmos_sys_svc_watch_start(&app->watches,
                                   &app->font_watch,
                                   "font",
                                   0,
                                   ui_app_on_font_bound,
                                   ui_app_on_watch_failed,
                                   app) != 0)
        return -1;
    return 0;
}

/* Open a window of `app` (ui_app_open, ui_app_open_menu_bar): it runs on the
 * app's loop and endpoint, its events are told from the app's other windows by
 * the window id each names, and it waits for the app's lookups of the gfx and
 * font services rather than making its own. Close it with ui_destroy(); the
 * app goes on. Returns 0, or -1 when the context could not be set up. */
static inline int32_t ui_app_open_common(ui_app_t* app, ui_context_t* ctx, int32_t width,
                                         int32_t height, int32_t kind, uint32_t flags,
                                         ui_ready_cb_t on_ready, void* user) {
    if (ui_ctx_setup(ctx, app->proc_endpoint, width, height, kind, flags, on_ready, user) != 0)
        return -1;
    ctx->app = app;
    ctx->event_endpoint = app->endpoint;
    ctx->gfx_endpoint = -1;
    ctx->font_endpoint = -1;
    ctx->app_next = app->windows;
    app->windows = ctx;
    ui_app_services_ready(app);
    return 0;
}

static inline int32_t ui_app_open(ui_app_t* app, ui_context_t* ctx, int32_t width, int32_t height,
                                  uint32_t flags, ui_ready_cb_t on_ready, void* user) {
    if (!app || !ctx || width <= 0 || height <= 0 || app->endpoint < 0)
        return -1;
    return ui_app_open_common(app, ctx, width, height, UI_OPEN_KIND_WINDOW, flags, on_ready, user);
}

/* ui_open_menu_bar() for a window of `app`: the system menu bar beside the
 * app's other windows (the workbench's bar and its launch confirmation). */
static inline int32_t ui_app_open_menu_bar(ui_app_t* app, ui_context_t* ctx, ui_ready_cb_t on_ready,
                                           void* user) {
    if (!app || !ctx || app->endpoint < 0)
        return -1;
    return ui_app_open_common(app, ctx, 0, 28, UI_OPEN_KIND_MENU_BAR, 0, on_ready, user);
}

/* A desktop window of `app`: the size of the display, pinned to the top-left
 * and marked BOTTOM | NO_CHROME | NO_TASK_LIST, so it lies below every other
 * window and is not itself a manageable one (docs/architecture/20-graphics-
 * framebuffer-and-compositor.md, "Workbench"). The root is a PANEL without
 * padding in the compositor's background color. The size is the display's
 * when the window opens. */
static inline int32_t ui_app_open_desktop(ui_app_t* app, ui_context_t* ctx, ui_ready_cb_t on_ready,
                                          void* user) {
    if (!app || !ctx || app->endpoint < 0)
        return -1;
    return ui_app_open_common(app, ctx, 1, 1, UI_OPEN_KIND_DESKTOP, 0, on_ready, user);
}

/* The app's loop: where an app registers its own handlers and sends its own
 * requests (from app->endpoint). libui owns EVENTS_PENDING, HANGUP and the
 * service-name events on it. */
static inline wasmos_sys_event_loop_t* ui_app_loop(ui_app_t* app) {
    return app ? &app->loop : NULL;
}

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
static inline void ui_component_free_data(ui_component_t* c) {
    const ui_component_ops_t* ops = &ui_component_ops[c->type];
    if (ops->destroy_data) {
        ops->destroy_data(c);
    } else if (c->component_data) {
        free(c->component_data);
        c->component_data = NULL;
    }
}

/* Remove every child of `parent_id`, and their descendants, from the window:
 * each one's data is freed (a menu item's popup ends with it), its slot is
 * left for the next ui_component_alloc(), and its id no longer resolves. The
 * window's references to a removed component (keyboard focus, default focus,
 * pointer capture, scroll target, hover) are cleared. Does nothing for an
 * unknown id. A rebuilt list of entries -- a menu whose entries change, like a
 * context menu's -- removes the old ones this way and adds the new. */
static inline void ui_component_remove_children(ui_context_t* ctx, int32_t parent_id) {
    ui_component_t* parent = ui_component_by_id(ctx, parent_id);
    if (!parent)
        return;
    int32_t child_id = parent->first_child_id;
    parent->first_child_id = 0;
    while (child_id > 0) {
        ui_component_remove_children(ctx, child_id);
        ui_component_t* child = ui_component_by_id(ctx, child_id);
        if (!child)
            break;
        const int32_t next = child->next_sibling_id;
        ui_component_free_data(child);
        if (ctx->focused_component_id == child_id)
            ctx->focused_component_id = 0;
        if (ctx->default_focus_id == child_id)
            ctx->default_focus_id = 0;
        if (ctx->drag_component_id == child_id)
            ctx->drag_component_id = 0;
        if (ctx->active_scroll_component_id == child_id)
            ctx->active_scroll_component_id = 0;
        if (ctx->hover_rows_id == child_id)
            ctx->hover_rows_id = 0;
        if (ctx->hover_button_id == child_id)
            ctx->hover_button_id = 0;
        memset(child, 0, sizeof(*child));
        child_id = next;
    }
    ui_mark_dirty(ctx);
}

/* Whether an intent's `user` is `ctx` or something of its that dies with it: a
 * font face or a retired surface record. (A menu item cancels its own popup's
 * requests when it is destroyed, and a popup teardown record does not depend
 * on the window.) */
static inline int ui_intent_belongs_to(const ui_context_t* ctx, const void* user) {
    if (user == ctx)
        return 1;
    for (const ui_font_face_t* f = ctx->faces; f; f = f->next)
        if (user == f)
            return 1;
    for (const ui_retired_surface_t* r = ctx->retiring; r; r = r->next)
        if (user == r)
            return 1;
    return 0;
}

/* An app window going: its requests in flight on the app's shared loop must
 * not resolve against a context that is zeroed (and may be reopened for the
 * next window) or records that are freed. */
static inline void ui_app_cancel_window_intents(ui_context_t* ctx) {
    wasmos_sys_event_loop_t* loop = ui_ctx_loop(ctx);
    for (int32_t i = 0; i < WASMOS_SYS_INTENT_MAX; ++i) {
        if (loop->intents[i].in_use && ui_intent_belongs_to(ctx, loop->intents[i].user))
            wasmos_sys_intent_cancel(loop, loop->intents[i].request_id);
    }
}

static inline void ui_destroy(ui_context_t* ctx) {
    if (!ctx)
        return;
    if (ctx->app)
        ui_app_cancel_window_intents(ctx);
    if (ctx->window_id > 0 && ctx->close_step != 2 && !ctx->peer_gone && ctx->gfx_endpoint >= 0) {
        (void)wasmos_ipc_send(ctx->gfx_endpoint,
                              ctx->event_endpoint,
                              GFX_IPC_DESTROY_WINDOW,
                              ctx->req_id++,
                              ctx->window_id,
                              0,
                              0,
                              0);
    }
    /* Attached surfaces still held: each is withdrawn without waiting (each
     * is one of the compositor's capped borrowed mappings), then released. */
    ui_surface_retire(ctx, ctx->buffer_id);
    ui_surface_retire(ctx, ctx->front_buffer_id);
    ctx->buffer_id = 0;
    ctx->front_buffer_id = 0;
    /* A surface exchange in flight: its first surface is attached once the
     * second is being prepared, and the second's ATTACH may have landed, so
     * both are withdrawn like attached ones (DETACH of a surface the
     * compositor never took is refused harmlessly). */
    ui_surface_retire(ctx, ctx->new_buffer_id);
    ui_surface_retire(ctx, ctx->new_back_buffer_id);
    ctx->new_buffer_id = 0;
    ctx->new_back_buffer_id = 0;
    while (ctx->retiring) {
        ui_retired_surface_t* r = ctx->retiring;
        if (!r->detaching && !ctx->peer_gone && ctx->gfx_endpoint >= 0 && ctx->window_id > 0)
            (void)wasmos_ipc_send(ctx->gfx_endpoint,
                                  ctx->event_endpoint,
                                  GFX_IPC_DETACH_SURFACE,
                                  ctx->req_id++,
                                  ctx->window_id,
                                  r->buffer_id,
                                  0,
                                  0);
        ui_surface_retired_free(ctx, r);
    }
    ui_surface_release(ctx->title_buffer_id);
    ui_surface_release(ctx->font_text_buffer_id);
    ui_surface_release(ctx->font_mask_buffer_id);
    ui_text_cache_clear(ctx);
    ui_font_faces_free(ctx);
    if (ctx->svg_free)
        ctx->svg_free(ctx);
    if (ctx->app) {
        /* The loop, endpoint and service watches are the app's: the window
         * only leaves its list. */
        ui_context_t** link = &ctx->app->windows;
        while (*link && *link != ctx)
            link = &(*link)->app_next;
        if (*link)
            *link = ctx->app_next;
    } else {
        wasmos_gfx_events_unbind(&ctx->events);
        wasmos_sys_svc_watch_stop(&ctx->gfx_watch);
        wasmos_sys_svc_watch_stop(&ctx->font_watch);
        if (ctx->loop.select_id > 0)
            (void)wasmos_ipc_select_destroy(ctx->loop.select_id);
    }

    for (int32_t i = 0; i < ctx->component_count; ++i)
        ui_component_free_data(&ctx->components[i]);
    if (ctx->components)
        free(ctx->components);
    memset(ctx, 0, sizeof(*ctx));
}

/* Non-zero when (x, y) is inside `r`, treating the left/top edges as inside and
 * the right/bottom edges as outside. An empty rect contains nothing. */
static inline int32_t ui_point_in_bounds(int32_t x, int32_t y, ui_rect_t r) {
    return x >= r.x && y >= r.y && x < (r.x + r.w) && y < (r.y + r.h);
}

/* Layout prototype so component headers (inserted below) can call back for child recursion in
 * containers. */
static inline void ui_layout_vertical(ui_context_t* ctx, int32_t parent_id);

/* Prototypes for main renderer so component headers can call back (e.g. scroll_view and
 * menu_bar render their children via the core clip walker; menu_item uses its own helpers). */
static inline void ui_render_component_clip(ui_context_t* ctx, int32_t id, ui_rect_t clip,
                                            int32_t offset_y);
static inline void ui_render_component(ui_context_t* ctx, int32_t id);

/* Component headers are included here, after the core helpers they call and
 * before the layout/render dispatchers that call them. */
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
static inline void ui_init_component_ops(void) {
    memset(ui_component_ops, 0, sizeof(ui_component_ops));

    ui_component_ops[UI_COMPONENT_LABEL].render = ui_render_label;

    ui_component_ops[UI_COMPONENT_ROW].layout = ui_layout_row;

    ui_component_ops[UI_COMPONENT_BUTTON].render = ui_render_button;
    ui_component_ops[UI_COMPONENT_BUTTON].handle_pointer_release = ui_button_handle_pointer_release;

    ui_component_ops[UI_COMPONENT_CHECKBOX].render = ui_render_checkbox;
    ui_component_ops[UI_COMPONENT_CHECKBOX].handle_pointer_release =
        ui_checkbox_handle_pointer_release;

    ui_component_ops[UI_COMPONENT_TEXT_INPUT].render = ui_render_text_input;
    ui_component_ops[UI_COMPONENT_TEXT_INPUT].handle_key = ui_text_input_handle_key;

    ui_component_ops[UI_COMPONENT_LIST_VIEW].render = ui_render_list_view;
    ui_component_ops[UI_COMPONENT_LIST_VIEW].layout = ui_layout_list_view;
    ui_component_ops[UI_COMPONENT_LIST_VIEW].handle_pointer_press =
        ui_list_view_handle_pointer_press;
    ui_component_ops[UI_COMPONENT_LIST_VIEW].handle_scroll_drag = ui_list_view_handle_scroll_drag;
    ui_component_ops[UI_COMPONENT_LIST_VIEW].destroy_data = ui_list_view_destroy_data;

    ui_component_ops[UI_COMPONENT_TREE_VIEW].render = ui_render_tree_view;
    ui_component_ops[UI_COMPONENT_TREE_VIEW].layout = ui_layout_tree_view;
    ui_component_ops[UI_COMPONENT_TREE_VIEW].handle_pointer_press =
        ui_tree_view_handle_pointer_press;
    ui_component_ops[UI_COMPONENT_TREE_VIEW].handle_scroll_drag = ui_tree_view_handle_scroll_drag;
    ui_component_ops[UI_COMPONENT_TREE_VIEW].destroy_data = ui_tree_view_destroy_data;

    ui_component_ops[UI_COMPONENT_DROPDOWN].render = ui_render_dropdown;
    ui_component_ops[UI_COMPONENT_DROPDOWN].layout = ui_layout_dropdown;
    ui_component_ops[UI_COMPONENT_DROPDOWN].handle_pointer_press = ui_dropdown_handle_pointer_press;
    ui_component_ops[UI_COMPONENT_DROPDOWN].handle_key = ui_dropdown_handle_key;
    ui_component_ops[UI_COMPONENT_DROPDOWN].popup_contains = ui_dropdown_popup_contains;
    ui_component_ops[UI_COMPONENT_DROPDOWN].destroy_data =
        NULL; /* data freed via generic or explicit close */

    ui_component_ops[UI_COMPONENT_SCROLL_VIEW].render = ui_render_scroll_view;
    ui_component_ops[UI_COMPONENT_SCROLL_VIEW].layout = ui_layout_scroll_view;
    ui_component_ops[UI_COMPONENT_SCROLL_VIEW].handle_scroll_drag =
        ui_scroll_view_handle_scroll_drag;

    ui_component_ops[UI_COMPONENT_MENU_BAR].render = ui_render_menu_bar;
    ui_component_ops[UI_COMPONENT_MENU_BAR].layout = ui_layout_menu_bar;

    ui_component_ops[UI_COMPONENT_MENU_ITEM].render = ui_render_menu_item;
    ui_component_ops[UI_COMPONENT_MENU_ITEM].handle_pointer_release =
        NULL; /* handled via the global ui_menu_item_handle_pointer_release */
    ui_component_ops[UI_COMPONENT_MENU_ITEM].popup_contains = ui_menu_item_popup_contains;
    ui_component_ops[UI_COMPONENT_MENU_ITEM].destroy_data = ui_menu_item_destroy_data;

    ui_component_ops[UI_COMPONENT_BREADCRUMB].render = ui_render_breadcrumb;
    ui_component_ops[UI_COMPONENT_BREADCRUMB].handle_pointer_release =
        ui_breadcrumb_handle_pointer_release;
    ui_component_ops[UI_COMPONENT_BREADCRUMB].destroy_data = ui_breadcrumb_destroy_data;

    ui_component_ops[UI_COMPONENT_CANVAS].render = ui_render_canvas;
    ui_component_ops[UI_COMPONENT_CANVAS].handle_key = ui_canvas_handle_key;

    ui_component_ops[UI_COMPONENT_SLIDER].render = ui_render_slider;
    ui_component_ops[UI_COMPONENT_SLIDER].handle_key = ui_slider_handle_key;
    ui_component_ops[UI_COMPONENT_SLIDER].handle_pointer_press = ui_slider_handle_pointer_press;
    ui_component_ops[UI_COMPONENT_SLIDER].handle_pointer_drag = ui_slider_handle_pointer_drag;
    ui_component_ops[UI_COMPONENT_SLIDER].handle_pointer_release = ui_slider_handle_pointer_release;
}

/* Lay out `parent_id`'s children and recurse into theirs. When the parent's
 * kind registered a layout op, that op takes over completely; otherwise
 * children are stacked top to bottom inside the parent's padding, each taking
 * the full inner width and its own preferred_h (floored at 8 px), separated by
 * gap_px. The parent's own bounds are an input, never modified here, and
 * children may be laid out past the parent's bottom edge — clipping, not
 * layout, keeps them inside. */
static inline void ui_layout_vertical(ui_context_t* ctx, int32_t parent_id) {
    ui_component_t* p = ui_component_by_id(ctx, parent_id);
    if (!p)
        return;

    const ui_component_ops_t* ops = &ui_component_ops[p->type];
    if (ops->layout) {
        ops->layout(ctx, p);
        return;
    }

    /* Generic vertical layout for panels, labels, buttons, etc. */
    int32_t x = p->bounds.x + p->padding_px;
    int32_t y = p->bounds.y + p->padding_px;
    const int32_t w = p->bounds.w - (p->padding_px * 2);

    int32_t child_id = p->first_child_id;
    while (child_id > 0) {
        ui_component_t* c = ui_component_by_id(ctx, child_id);
        if (!c)
            break;
        const int32_t h = c->preferred_h > 8 ? c->preferred_h : 8;
        c->bounds.x = x;
        c->bounds.y = y;
        c->bounds.w = w;
        c->bounds.h = h;

        const ui_component_ops_t* child_ops = &ui_component_ops[c->type];
        if (child_ops->layout) {
            child_ops->layout(ctx, c);
        } else if (c->first_child_id > 0) {
            ui_layout_vertical(ctx, c->id);
        }

        y += h + p->gap_px;
        child_id = c->next_sibling_id;
    }
}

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
static inline void ui_render_component_clip(ui_context_t* ctx, int32_t id, ui_rect_t clip,
                                            int32_t offset_y) {
    ui_component_t* c = ui_component_by_id(ctx, id);
    if (!c || !ctx->mapped_base)
        return;
    const int32_t draw_y = c->bounds.y - offset_y;
    const ui_rect_t draw_bounds = {c->bounds.x, draw_y, c->bounds.w, c->bounds.h};

    ui_fill_component_bg(ctx, c, draw_bounds, c->bg_color, clip);

    const ui_component_ops_t* ops = &ui_component_ops[c->type];
    if (ops->render) {
        ops->render(ctx, c, draw_bounds, clip, offset_y);
    }

    /* These kinds are self-contained painters: they stroke their own border
     * where they want one, and they own what is inside them — rows and a
     * scrollbar (list/tree), a scrolled child pass (scroll view), bar items
     * (menu bar), or a popup drawn into a separate window (dropdown, menu
     * item). Adding the generic border and child descent below would
     * double-stroke them, and for a menu item would paint its popup rows into
     * this window. Everything else gets both here. */
    if (c->type == UI_COMPONENT_LIST_VIEW || c->type == UI_COMPONENT_TREE_VIEW ||
        c->type == UI_COMPONENT_DROPDOWN || c->type == UI_COMPONENT_SCROLL_VIEW ||
        c->type == UI_COMPONENT_MENU_BAR || c->type == UI_COMPONENT_MENU_ITEM) {
        return;
    }

    if (c->radius <= 0)
        ui_stroke_rect_clip(ctx->mapped_base,
                            ctx->width,
                            ctx->height,
                            draw_bounds,
                            c->border_px,
                            c->border_color,
                            clip);

    int32_t child_id = c->first_child_id;
    while (child_id > 0) {
        ui_render_component_clip(ctx, child_id, clip, offset_y);
        ui_component_t* child = ui_component_by_id(ctx, child_id);
        if (!child)
            break;
        child_id = child->next_sibling_id;
    }
}

/* Render a subtree against the whole window: ui_render_component_clip() with
 * the clip set to the full framebuffer and no scroll offset. */
static inline void ui_render_component(ui_context_t* ctx, int32_t id) {
    ui_rect_t clip = {0, 0, ctx->width, ctx->height};
    ui_render_component_clip(ctx, id, clip, 0);
}

/* Deepest-last-child-first hit test over the subtree rooted at `id`, returning
 * the component id under (x, y) or -1 when nothing matches. Children are tried
 * in sibling order and the first hit wins, so an earlier sibling shadows a
 * later one where they overlap — the opposite of the paint order. A component
 * answers if its popup_contains op says so, or if the point is inside its
 * bounds; hidden and retired components have stale or zero bounds and are
 * matched or missed accordingly. */
static inline int32_t ui_find_component_at(ui_context_t* ctx, int32_t id, int32_t x, int32_t y) {
    ui_component_t* c = ui_component_by_id(ctx, id);
    if (!c)
        return -1;
    int32_t child_id = c->first_child_id;
    while (child_id > 0) {
        const int32_t hit = ui_find_component_at(ctx, child_id, x, y);
        if (hit > 0)
            return hit;
        ui_component_t* child = ui_component_by_id(ctx, child_id);
        if (!child)
            break;
        child_id = child->next_sibling_id;
    }
    const ui_component_ops_t* ops = &ui_component_ops[c->type];
    if (ops->popup_contains && ops->popup_contains(ctx, c, x, y))
        return c->id;
    if (ui_point_in_bounds(x, y, c->bounds))
        return c->id;
    return -1;
}

/* Like ui_find_component_at() but only SCROLL_VIEW, LIST_VIEW and TREE_VIEW
 * answer, and only on their own bounds — popups are not consulted. Used to pick
 * the component a drag scrolls. Returns -1 when the point is over nothing
 * scrollable. */
static inline int32_t ui_find_scrollable_at(ui_context_t* ctx, int32_t id, int32_t x, int32_t y) {
    ui_component_t* c = ui_component_by_id(ctx, id);
    if (!c)
        return -1;
    int32_t child_id = c->first_child_id;
    while (child_id > 0) {
        const int32_t hit = ui_find_scrollable_at(ctx, child_id, x, y);
        if (hit > 0)
            return hit;
        ui_component_t* child = ui_component_by_id(ctx, child_id);
        if (!child)
            break;
        child_id = child->next_sibling_id;
    }
    if ((c->type == UI_COMPONENT_SCROLL_VIEW || c->type == UI_COMPONENT_LIST_VIEW ||
         c->type == UI_COMPONENT_TREE_VIEW) &&
        ui_point_in_bounds(x, y, c->bounds))
        return c->id;
    return -1;
}

/* Like ui_find_component_at() but restricted to the row-bearing kinds:
 * LIST_VIEW and TREE_VIEW on their bounds, plus any component whose
 * popup_contains op claims the point. Used to route presses, double-clicks and
 * right-clicks to row handlers. Returns -1 when nothing matches. */
static inline int32_t ui_find_list_view_at(ui_context_t* ctx, int32_t id, int32_t x, int32_t y) {
    ui_component_t* c = ui_component_by_id(ctx, id);
    if (!c)
        return -1;
    int32_t child_id = c->first_child_id;
    while (child_id > 0) {
        const int32_t hit = ui_find_list_view_at(ctx, child_id, x, y);
        if (hit > 0)
            return hit;
        ui_component_t* child = ui_component_by_id(ctx, child_id);
        if (!child)
            break;
        child_id = child->next_sibling_id;
    }
    const ui_component_ops_t* ops = &ui_component_ops[c->type];
    if ((c->type == UI_COMPONENT_LIST_VIEW || c->type == UI_COMPONENT_TREE_VIEW) &&
        ui_point_in_bounds(x, y, c->bounds))
        return c->id;
    if (ops->popup_contains && ops->popup_contains(ctx, c, x, y))
        return c->id;
    return -1;
}

/* The deepest component at (x, y) whose kind captures the pointer (its ops
 * have handle_pointer_drag: SLIDER), or -1. */
static inline int32_t ui_find_draggable_at(ui_context_t* ctx, int32_t id, int32_t x, int32_t y) {
    ui_component_t* c = ui_component_by_id(ctx, id);
    if (!c)
        return -1;
    int32_t child_id = c->first_child_id;
    while (child_id > 0) {
        const int32_t hit = ui_find_draggable_at(ctx, child_id, x, y);
        if (hit > 0)
            return hit;
        ui_component_t* child = ui_component_by_id(ctx, child_id);
        if (!child)
            break;
        child_id = child->next_sibling_id;
    }
    if (ui_component_ops[c->type].handle_pointer_drag && ui_point_in_bounds(x, y, c->bounds))
        return c->id;
    return -1;
}

/* Move the row hover to the LIST_VIEW / TREE_VIEW under the pointer, or clear
 * it when `inside` is 0 (the pointer left the window's reach). Only views whose
 * style has a hover_bg track it; a change marks the window dirty. */
static inline void ui_rows_track_hover(ui_context_t* ctx, int32_t inside) {
    ui_component_t* c = NULL;
    if (inside) {
        c = ui_component_by_id(
            ctx, ui_find_list_view_at(ctx, ctx->root_id, ctx->pointer_x, ctx->pointer_y));
        if (c && c->type != UI_COMPONENT_LIST_VIEW && c->type != UI_COMPONENT_TREE_VIEW)
            c = NULL;
    }
    ui_component_t* prev = ui_component_by_id(ctx, ctx->hover_rows_id);
    if (prev && prev != c && ui_rows_set_hover(prev, 0, 0, 0))
        ui_mark_dirty(ctx);
    ctx->hover_rows_id = c ? c->id : 0;
    if (c && ui_rows_set_hover(c, 1, ctx->pointer_x, ctx->pointer_y))
        ui_mark_dirty(ctx);
}

/* Find the component that should receive a click at (x, y): one the application
 * marked clickable, one whose popup_contains op claims the point, or a DROPDOWN
 * or MENU_ITEM on its own bounds regardless of the clickable flag. Returns -1
 * when the click misses everything, which the event loop treats as an
 * outside-click and uses to close open dropdowns. */
static inline int32_t ui_find_clickable_at(ui_context_t* ctx, int32_t id, int32_t x, int32_t y) {
    ui_component_t* c = ui_component_by_id(ctx, id);
    if (!c)
        return -1;
    int32_t child_id = c->first_child_id;
    while (child_id > 0) {
        int32_t hit = ui_find_clickable_at(ctx, child_id, x, y);
        if (hit > 0)
            return hit;
        ui_component_t* child = ui_component_by_id(ctx, child_id);
        if (!child)
            break;
        child_id = child->next_sibling_id;
    }
    if (c->clickable && ui_point_in_bounds(x, y, c->bounds))
        return c->id;

    const ui_component_ops_t* ops = &ui_component_ops[c->type];
    if (ops->popup_contains && ops->popup_contains(ctx, c, x, y))
        return c->id;
    /* A DROPDOWN or MENU_ITEM answers to a press on its own bounds whether or
     * not the application marked it clickable: opening the popup is intrinsic
     * behaviour, not an application-installed action. */
    if ((c->type == UI_COMPONENT_DROPDOWN || c->type == UI_COMPONENT_MENU_ITEM) &&
        ui_point_in_bounds(x, y, c->bounds))
        return c->id;

    return -1;
}

/* Move the hover to the BUTTON or BREADCRUMB under the pointer, or clear it
 * when `inside` is 0. Only a button with a hover_bg draws one; a breadcrumb
 * tracks the segment under the pointer when it has a hover_bg. A change marks
 * the window dirty. */
static inline void ui_button_track_hover(ui_context_t* ctx, int32_t inside) {
    ui_component_t* c = NULL;
    if (inside) {
        c = ui_component_by_id(
            ctx, ui_find_clickable_at(ctx, ctx->root_id, ctx->pointer_x, ctx->pointer_y));
        if (c && c->type == UI_COMPONENT_BUTTON &&
            (!c->component_data || !((ui_button_data_t*)c->component_data)->hover_bg))
            c = NULL;
        if (c && c->type != UI_COMPONENT_BUTTON && c->type != UI_COMPONENT_BREADCRUMB)
            c = NULL;
    }
    ui_component_t* prev = ui_component_by_id(ctx, ctx->hover_button_id);
    if (prev && prev != c && prev->type == UI_COMPONENT_BREADCRUMB &&
        ui_breadcrumb_set_hover(ctx, prev, 0))
        ui_mark_dirty(ctx);
    const int32_t id = c ? c->id : 0;
    if (id != ctx->hover_button_id) {
        ctx->hover_button_id = id;
        ui_mark_dirty(ctx);
    }
    if (c && c->type == UI_COMPONENT_BREADCRUMB && ui_breadcrumb_set_hover(ctx, c, 1))
        ui_mark_dirty(ctx);
}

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
static inline int32_t ui_loop_handle_event(ui_context_t* ctx, const gfx_event_record_t* ev) {
    if (!ctx || !ev)
        return UI_MSG_ERROR;
    /* Records come from the window's GFX_IPC_FETCH_EVENTS, whose reply the
     * loop accepts only from the compositor (wasmos/gfx_events.h): event_type,
     * then the payload words arg1/arg2 (decoded by the ui_ptr_evt_* / ui_u16_*
     * helpers per event type). */
    if (ev->event_type == GFX_EVENT_NONE)
        return UI_MSG_CONSUMED;

    if (ev->event_type == GFX_EVENT_CLOSE_REQUEST && ev->arg1 == ctx->window_id) {
        ctx->close_requested = 1;
        return UI_MSG_CONSUMED;
    }

    if (ev->event_type == GFX_EVENT_SPACES) {
        if (ctx->on_spaces && ev->window_id == ctx->window_id)
            ctx->on_spaces(ctx, ev->arg1, ev->arg2, ctx->on_spaces_user);
        return UI_MSG_CONSUMED;
    }

    if (ev->event_type == GFX_EVENT_WHEEL) {
        if ((int32_t)ev->arg1 == ctx->window_id) {
            const uint32_t packed = (uint32_t)ev->arg2;
            ui_canvas_handle_wheel(ctx,
                                   (int32_t)gfx_wheel_event_x(packed),
                                   (int32_t)gfx_wheel_event_y(packed),
                                   gfx_wheel_event_notches(packed));
        }
        return UI_MSG_CONSUMED;
    }

    if (ev->event_type == GFX_EVENT_RESIZE && ev->arg1 == ctx->window_id) {
        const int32_t rw = ui_u16_lo(ev->arg2);
        const int32_t rh = ui_u16_hi(ev->arg2);
        /* The surface exchange resizes the root and redraws once the new
         * surface is attached; until then frames keep the old surface. */
        if (rw > 0 && rh > 0)
            ui_surface_start(ctx, rw, rh);
        return UI_MSG_CONSUMED;
    }

    /* Route events to the popup window that currently owns focus.
     * Pointer coordinates are relative to the focused popup, not necessarily
     * the deepest open submenu. Hover-preview submenus can be open without
     * taking focus, so routing by hierarchy depth misinterprets coordinates. */
    /* No pointer event follows the pointer out of the window; losing focus is
     * the nearest signal that it went elsewhere. */
    if (ev->event_type == GFX_EVENT_FOCUS_LOST && (int32_t)ev->arg1 == ctx->window_id) {
        ui_rows_track_hover(ctx, 0);
        ui_button_track_hover(ctx, 0);
    }
    if (ev->event_type == GFX_EVENT_POINTER || ev->event_type == GFX_EVENT_FOCUS_GAINED ||
        ev->event_type == GFX_EVENT_FOCUS_LOST) {
        ui_component_t* popup_target = NULL;
        ui_component_t* popup_focused = NULL;
        ui_component_t* popup_for_window = NULL;
        for (int32_t i = 0; i < ctx->component_count; ++i) {
            ui_component_t* mc = &ctx->components[i];
            if (!mc->in_use || mc->type != UI_COMPONENT_MENU_ITEM)
                continue;
            ui_menu_item_data_t* mpd = (ui_menu_item_data_t*)mc->component_data;
            if (!mpd || mpd->popup_win_id == 0)
                continue;
            if (!popup_target)
                popup_target = mc;
            if (mpd->popup_has_focus)
                popup_focused = mc;
            if (ev->event_type == GFX_EVENT_POINTER && mpd->popup_win_id == (int32_t)ev->arg1) {
                popup_for_window = mc;
            }
        }
        if (ev->event_type == GFX_EVENT_FOCUS_GAINED || ev->event_type == GFX_EVENT_FOCUS_LOST) {
            const int32_t win_id = (int32_t)ev->arg1;
            for (int32_t i = 0; i < ctx->component_count; ++i) {
                ui_component_t* mc = &ctx->components[i];
                if (!mc->in_use || mc->type != UI_COMPONENT_MENU_ITEM)
                    continue;
                ui_menu_item_data_t* mpd = (ui_menu_item_data_t*)mc->component_data;
                if (!mpd || mpd->popup_win_id == 0)
                    continue;
                if (mpd->popup_win_id == win_id) {
                    mpd->popup_has_focus = (ev->event_type == GFX_EVENT_FOCUS_GAINED) ? 1 : 0;
                } else if (ev->event_type == GFX_EVENT_FOCUS_GAINED) {
                    mpd->popup_has_focus = 0;
                }
            }
            if (ev->event_type == GFX_EVENT_FOCUS_GAINED)
                return UI_MSG_CONSUMED;
        }
        if (popup_target) {
            ui_component_t* route_target = (ev->event_type == GFX_EVENT_POINTER && popup_for_window)
                                               ? popup_for_window
                                               : (popup_focused ? popup_focused : popup_target);
            ui_menu_item_data_t* mpd = (ui_menu_item_data_t*)route_target->component_data;
            if (ev->event_type == GFX_EVENT_POINTER) {
                ctx->pointer_buttons = ui_ptr_evt_buttons(ev->arg2);
                ui_menu_item_handle_popup_event(ctx, route_target, ev);
                return UI_MSG_CONSUMED;
            }
            if (ev->event_type == GFX_EVENT_FOCUS_LOST && (int32_t)ev->arg1 == mpd->popup_win_id) {
                /* Losing focus is not decided here: when the user presses in
                 * another of this menu's popups (a submenu, previewed or not),
                 * the compositor sends this FOCUS_LOST and then that popup's
                 * FOCUS_GAINED. ui_menu_resolve_focus_loss() decides once the
                 * pass has seen both: the menu stays if one of its popups has
                 * the focus, and is dismissed otherwise (a click outside). */
                ctx->menu_focus_left = 1;
                ui_mark_dirty(ctx);
                return UI_MSG_CONSUMED;
            }
        }
    }

    if (ev->event_type == GFX_EVENT_POINTER) {
        if ((int32_t)ev->arg1 != ctx->window_id)
            return UI_MSG_CONSUMED;
        const int32_t new_x = ui_ptr_evt_x(ev->arg2);
        const int32_t new_y = ui_ptr_evt_y(ev->arg2);
        const uint32_t buttons = ui_ptr_evt_buttons(ev->arg2);

        ctx->pointer_x = new_x;
        ctx->pointer_y = new_y;
        if (ctx->pointer_x < 0)
            ctx->pointer_x = 0;
        if (ctx->pointer_y < 0)
            ctx->pointer_y = 0;
        if (ctx->pointer_x >= ctx->width)
            ctx->pointer_x = ctx->width - 1;
        if (ctx->pointer_y >= ctx->height)
            ctx->pointer_y = ctx->height - 1;
        ui_rows_track_hover(ctx, 1);
        ui_button_track_hover(ctx, 1);

        const int32_t left_now = ((buttons & 1u) != 0u);
        const int32_t left_prev = ((ctx->pointer_buttons & 1u) != 0u);

        if (left_now && !left_prev) {
            const int32_t focus_id =
                ui_find_component_at(ctx, ctx->root_id, ctx->pointer_x, ctx->pointer_y);
            ui_component_t* focus = ui_component_by_id(ctx, focus_id);
            if (focus && ui_component_ops[focus->type].handle_key) {
                ctx->focused_component_id = focus->id;
            } else {
                const ui_component_t* fallback = ui_component_by_id(ctx, ctx->default_focus_id);
                ctx->focused_component_id =
                    (fallback && ui_component_ops[fallback->type].handle_key) ? fallback->id : 0;
            }

            const int32_t hit_id =
                ui_find_clickable_at(ctx, ctx->root_id, ctx->pointer_x, ctx->pointer_y);
            ui_component_t* hit = ui_component_by_id(ctx, hit_id);
            if (hit) {
                hit->pressed = 1;
                ui_mark_dirty(ctx);
            }

            ctx->active_scroll_component_id =
                ui_find_scrollable_at(ctx, ctx->root_id, ctx->pointer_x, ctx->pointer_y);

            const int32_t list_id =
                ui_find_list_view_at(ctx, ctx->root_id, ctx->pointer_x, ctx->pointer_y);
            ui_component_t* lv = ui_component_by_id(ctx, list_id);
            if (lv) {
                const ui_component_ops_t* ops = &ui_component_ops[lv->type];
                if (ops->handle_pointer_press) {
                    ops->handle_pointer_press(ctx, lv, ctx->pointer_x, ctx->pointer_y);
                }
            }

            /* A kind that captures the pointer hears every move until the
             * release, wherever the pointer goes. */
            ui_component_t* dc = ui_component_by_id(
                ctx, ui_find_draggable_at(ctx, ctx->root_id, ctx->pointer_x, ctx->pointer_y));
            ctx->drag_component_id = 0;
            if (dc) {
                ctx->drag_component_id = dc->id;
                if (ui_component_ops[dc->type].handle_pointer_press)
                    ui_component_ops[dc->type].handle_pointer_press(
                        ctx, dc, ctx->pointer_x, ctx->pointer_y);
            }
        } else if (left_now && left_prev && ctx->drag_component_id > 0) {
            ui_component_t* dc = ui_component_by_id(ctx, ctx->drag_component_id);
            if (dc && ui_component_ops[dc->type].handle_pointer_drag)
                ui_component_ops[dc->type].handle_pointer_drag(
                    ctx, dc, ctx->pointer_x, ctx->pointer_y);
        } else if (!left_now && left_prev) {
            if (ctx->drag_component_id > 0) {
                ui_component_t* dc = ui_component_by_id(ctx, ctx->drag_component_id);
                ctx->drag_component_id = 0;
                if (dc && ui_component_ops[dc->type].handle_pointer_release)
                    ui_component_ops[dc->type].handle_pointer_release(ctx, dc);
            }
            const int32_t hit_id =
                ui_find_clickable_at(ctx, ctx->root_id, ctx->pointer_x, ctx->pointer_y);
            ui_component_t* hit = ui_component_by_id(ctx, hit_id);
            if (hit && hit->pressed) {
                const ui_component_ops_t* ops = &ui_component_ops[hit->type];
                if (ops->handle_pointer_release) {
                    ops->handle_pointer_release(ctx, hit);
                } else if (hit->on_click && hit->type != UI_COMPONENT_MENU_ITEM) {
                    /* fallback for components that only registered an on_click.
                     * MENU_ITEM is excluded: its on_click fires via pick_and_invoke
                     * inside ui_menu_item_handle_pointer_release (below) after the
                     * correct selected index has been set. */
                    hit->on_click(ctx, hit->id, hit->on_click_user);
                }
            }

            /* Menu system release reaction is owned by the menu_item component (via its global
             * handler). */
            ui_menu_item_handle_pointer_release(ctx, ctx->pointer_x, ctx->pointer_y);

            /* Dropdown outside-click close is owned by the dropdown component. */
            if (!hit) {
                ui_dropdown_close_all_open(ctx);
            }
            for (int32_t i = 0; i < ctx->component_count; ++i) {
                if (ctx->components[i].in_use && ctx->components[i].pressed) {
                    ctx->components[i].pressed = 0;
                }
            }
            ctx->active_scroll_component_id = 0;
            ui_mark_dirty(ctx);
        }

        ctx->pointer_buttons = buttons;
        return UI_MSG_CONSUMED;
    }

    if (ev->event_type == GFX_EVENT_POINTER_GESTURE) {
        if ((int32_t)ev->arg1 != ctx->window_id)
            return UI_MSG_CONSUMED;
        const int32_t x = ui_ptr_gesture_x(ev->arg2);
        const int32_t y = ui_ptr_gesture_y(ev->arg2);
        const uint32_t button = ui_ptr_gesture_button(ev->arg2);
        const uint32_t kind = ui_ptr_gesture_kind(ev->arg2);

        ctx->pointer_x = x;
        ctx->pointer_y = y;
        ui_canvas_handle_gesture(ctx, x, y, button, kind);

        if (kind == GFX_POINTER_GESTURE_DOUBLE_CLICK && button == GFX_POINTER_BUTTON_LEFT) {
            const int32_t list_id = ui_find_list_view_at(ctx, ctx->root_id, x, y);
            ui_component_t* lv = ui_component_by_id(ctx, list_id);
            if (lv) {
                if (lv->type == UI_COMPONENT_TREE_VIEW) {
                    ui_tree_view_handle_activate(ctx, lv, x, y);
                } else {
                    ui_list_view_handle_activate(ctx, lv, x, y);
                }
            }
            return UI_MSG_CONSUMED;
        }

        if (kind == GFX_POINTER_GESTURE_CLICK && button == GFX_POINTER_BUTTON_RIGHT) {
            const int32_t list_id = ui_find_list_view_at(ctx, ctx->root_id, x, y);
            ui_component_t* lv = ui_component_by_id(ctx, list_id);
            if (lv) {
                if (lv->type == UI_COMPONENT_TREE_VIEW) {
                    ui_tree_view_handle_secondary_click(ctx, lv, x, y);
                } else {
                    ui_list_view_handle_secondary_click(ctx, lv, x, y);
                }
            }
            return UI_MSG_CONSUMED;
        }

        if (button == GFX_POINTER_BUTTON_LEFT && kind == GFX_POINTER_GESTURE_DRAG_START) {
            ctx->pointer_drag_button = button;
            ctx->pointer_drag_x = x;
            ctx->pointer_drag_y = y;
            return UI_MSG_CONSUMED;
        }

        if (button == GFX_POINTER_BUTTON_LEFT && kind == GFX_POINTER_GESTURE_DRAG_MOVE) {
            const int32_t dy = y - ctx->pointer_drag_y;
            ctx->pointer_drag_button = button;
            ctx->pointer_drag_x = x;
            ctx->pointer_drag_y = y;
            if (ctx->active_scroll_component_id > 0 && dy != 0) {
                ui_component_t* sv = ui_component_by_id(ctx, ctx->active_scroll_component_id);
                if (sv) {
                    const ui_component_ops_t* ops = &ui_component_ops[sv->type];
                    if (ops->handle_scroll_drag) {
                        ops->handle_scroll_drag(ctx, sv, dy);
                    }
                }
            }
            return UI_MSG_CONSUMED;
        }

        if (kind == GFX_POINTER_GESTURE_DRAG_END || kind == GFX_POINTER_GESTURE_UP) {
            if (ctx->pointer_drag_button == button) {
                ctx->pointer_drag_button = 0;
            }
            return UI_MSG_CONSUMED;
        }

        return UI_MSG_CONSUMED;
    }

    if (ev->event_type == GFX_EVENT_KEY) {
        const uint32_t key = (uint32_t)ev->arg1;
        const uint32_t flags = (uint32_t)ev->arg2;
        const int32_t key_down = ((flags & 1u) != 0u);
        if (!key_down)
            return UI_MSG_CONSUMED;

        if (ctx->focused_component_id > 0) {
            ui_component_t* focus = ui_component_by_id(ctx, ctx->focused_component_id);
            if (focus) {
                const ui_component_ops_t* ops = &ui_component_ops[focus->type];
                if (ops->handle_key) {
                    ctx->key_flags = flags;
                    ops->handle_key(ctx, focus, key);
                }
            }
        }
        return UI_MSG_CONSUMED;
    }

    if (ev->event_type == GFX_EVENT_FOCUS_LOST && (int32_t)ev->arg1 == ctx->window_id) {
        /* No pointer event follows the pointer out of the window, so a
         * release there never arrives: a drag the window loses the focus in
         * ends here, with its last value, and the button counts as up. */
        if (ctx->drag_component_id > 0) {
            ui_component_t* dc = ui_component_by_id(ctx, ctx->drag_component_id);
            ctx->drag_component_id = 0;
            if (dc && ui_component_ops[dc->type].handle_pointer_release)
                ui_component_ops[dc->type].handle_pointer_release(ctx, dc);
        }
        ctx->pointer_buttons &= ~1u;
        return UI_MSG_CONSUMED;
    }
    if (ev->event_type == GFX_EVENT_FOCUS_GAINED || ev->event_type == GFX_EVENT_FOCUS_LOST) {
        return UI_MSG_CONSUMED;
    }

    return UI_MSG_IGNORED;
}

static inline void ui_on_present(void* user, const wasmos_ipc_message_t* reply) {
    ui_context_t* ctx = (ui_context_t*)user;
    const int32_t status = ui_gfx_status(reply);
    ctx->present_inflight = 0;
    if (status == WASMOS_ERR_NONE) {
        ctx->presented_frames++;
        if (ctx->present_complete)
            ctx->complete_frame = ctx->present_seq;
        /* The frame just presented is on screen now; the next one is drawn into
         * the other surface. */
        if (ctx->front_buffer_id > 0) {
            const int32_t id = ctx->buffer_id;
            const int32_t borrow = ctx->borrow_id;
            uint8_t* base = ctx->mapped_base;
            ctx->buffer_id = ctx->front_buffer_id;
            ctx->borrow_id = ctx->front_borrow_id;
            ctx->mapped_base = ctx->front_mapped;
            ctx->front_buffer_id = id;
            ctx->front_borrow_id = borrow;
            ctx->front_mapped = base;
            /* The back surface now holds the frame before last. Nothing is
             * carried over from it: libui redraws the whole window for every
             * frame. */
        }
        /* A later surface is current now, so the ones it replaced can be
         * withdrawn (DETACH is refused while a surface is current). */
        ui_surface_detach_retired(ctx);
        return;
    }
    /* GFX_INVALID / GFX_BUSY: the window resized between render and present;
     * the surface exchange the RESIZE started redraws when it is done. Any
     * other verdict leaves the frame unshown and is retried by the next
     * change. */
    ctx->dirty = 1;
}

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
 * After it, the frame is presented with what it has. An app's own clock on
 * the loop (poll_timeout_ms and on_timeout, libsys.h) stays as the app set
 * it: the hold only shortens the wait while it lasts, and restores it. Returns 0, or -1 when the
 * present could not be sent. */
/* Settle a menu popup's focus loss seen during this pass: dismiss the whole
 * menu unless one of its popups holds the focus now (the press that took it
 * landed inside the menu). Called by ui_loop_drain() before it repaints. */
static inline void ui_menu_resolve_focus_loss(ui_context_t* ctx) {
    if (!ctx->menu_focus_left)
        return;
    ctx->menu_focus_left = 0;
    for (int32_t i = 0; i < ctx->component_count; ++i) {
        const ui_component_t* c = &ctx->components[i];
        if (!c->in_use || c->type != UI_COMPONENT_MENU_ITEM)
            continue;
        const ui_menu_item_data_t* d = (const ui_menu_item_data_t*)c->component_data;
        if (d && d->popup_win_id != 0 && d->popup_has_focus)
            return;
    }
    ui_menu_item_dismiss_popup(ctx, NULL);
}

static inline int32_t ui_loop_drain(ui_context_t* ctx) {
    if (!ctx)
        return -1;
    ui_menu_resolve_focus_loss(ctx);
    if (!ctx->dirty || ctx->open_step != UI_OPEN_READY || !ctx->mapped_base ||
        ctx->present_inflight || ctx->surface_busy)
        return 0;
    ui_component_t* root = ui_component_by_id(ctx, ctx->root_id);
    if (!root)
        return -1;

    /* Sync popup windows for all menu items (open/close/resize on state change). */
    for (int32_t i = 0; i < ctx->component_count; ++i) {
        ui_component_t* mc = &ctx->components[i];
        if (mc->in_use && mc->type == UI_COMPONENT_MENU_ITEM)
            ui_menu_item_sync_popup(ctx, mc);
    }

    ctx->text_misses = 0;
    ui_layout_vertical(ctx, root->id);
    ui_render_component(ctx, root->id);
    if (ctx->text_misses > 0) {
        const uint32_t now = (uint32_t)wasmos_sched_ticks();
        if (ctx->text_hold_since == 0) {
            ctx->text_hold_since = now ? now : 1u;
            ctx->app_poll_timeout_ms = ui_ctx_loop(ctx)->poll_timeout_ms;
        }
        if (now - ctx->text_hold_since < (uint32_t)UI_TEXT_HOLD_TICKS) {
            /* Wake often enough to see the deadline, and no later than the
             * app's own clock would. */
            const int32_t app = ctx->app_poll_timeout_ms;
            ui_ctx_loop(ctx)->poll_timeout_ms = (app > 0 && app < 20) ? app : 20;
            return 0;
        }
    }
    if (ctx->text_hold_since != 0) {
        /* The hold is over: the loop's clock is the app's again. */
        ui_ctx_loop(ctx)->poll_timeout_ms = ctx->app_poll_timeout_ms;
        ctx->text_hold_since = 0;
    }

    /* No write-back before the present: xfer_buffer_map places the surface's own
     * frames in this app's linear memory, so the pixels just rendered ARE what
     * the compositor reads through its borrow. That holds on both runtimes
     * (tests/test_xfer_map_alias.py). */
    if (ui_gfx_request(
            ctx, GFX_IPC_PRESENT_WINDOW, ctx->window_id, ctx->buffer_id, 0, 0, ui_on_present) != 0)
        return -1;
    ctx->present_inflight = 1;
    ctx->present_seq = ++ctx->frames_sent;
    ctx->present_complete = ctx->text_misses == 0;
    ctx->dirty = 0;
    return 0;
}

/* Handle every message already queued on the window's loop, then repaint
 * (ui_loop_drain); never parks. For an app that owns its own outer wait (a
 * select set over several endpoints, a periodic tick) with ctx->event_endpoint
 * among what it waits on. Returns ui_loop_drain()'s result. While a frame is
 * held for text, such an app should wake within ui_ctx_loop(ctx)->poll_timeout_ms. */
static inline int32_t ui_pump(ui_context_t* ctx) {
    if (!ctx)
        return -1;
    (void)wasmos_sys_event_loop_drain(ui_ctx_loop(ctx), 64);
    return ui_loop_drain(ctx);
}

/* ui_pump() for every window of `app`: handle what the app's loop has queued,
 * then repaint each window, without parking -- the caller owns the wait (the
 * app's loop select set, app->loop.select_id, holds the app endpoint and
 * whatever the caller added). A window whose close was requested stays until
 * the caller ui_destroy()s it. Returns 0, or -1 when a window's repaint
 * failed. */
static inline int32_t ui_app_pump(ui_app_t* app) {
    if (!app)
        return -1;
    (void)wasmos_sys_event_loop_drain(&app->loop, 64);
    int32_t rc = 0;
    for (ui_context_t* w = app->windows; w; w = w->app_next) {
        if (ui_loop_drain(w) != 0)
            rc = -1;
    }
    return rc;
}

static inline void ui_on_window_destroyed(void* user, const wasmos_ipc_message_t* reply) {
    ui_context_t* ctx = (ui_context_t*)user;
    (void)reply;
    ctx->close_step = 2;
}

/* Run the window until it closes: repaint whenever it is dirty and park on its
 * loop between messages, so an idle window does not spin. On close (the
 * compositor's CLOSE_REQUEST, an app setting close_requested, or a failed
 * open) the window is destroyed through the loop and its surfaces detached,
 * waiting at most about two seconds for each step's answers. Returns 0 after a close,
 * WASMOS_PEER_GONE when the compositor or the font service ended, or -1 when a
 * present could not be sent. ui_destroy() frees the context afterwards. */
static inline int32_t ui_run(ui_context_t* ctx) {
    if (!ctx)
        return -1;
    while (!ctx->close_requested) {
        if (ui_loop_drain(ctx) != 0)
            return -1;
        if (ctx->close_requested)
            break;
        (void)wasmos_sys_event_loop_poll(ui_ctx_loop(ctx), 64);
    }
    if (ctx->peer_gone)
        return WASMOS_PEER_GONE;
    if (ctx->window_id > 0 && ctx->gfx_endpoint >= 0 &&
        ui_gfx_request(
            ctx, GFX_IPC_DESTROY_WINDOW, ctx->window_id, 0, 0, 0, ui_on_window_destroyed) == 0) {
        ctx->close_step = 1;
        ui_ctx_loop(ctx)->poll_timeout_ms = 100;
        for (int32_t waits = 0; ctx->close_step != 2 && !ctx->peer_gone && waits < 20; ++waits)
            (void)wasmos_sys_event_loop_poll(ui_ctx_loop(ctx), 64);
        /* With the window gone no surface is current, so every attached one is
         * withdrawn and released as its DETACH is answered. */
        if (ctx->close_step == 2 && !ctx->peer_gone) {
            ui_surface_retire(ctx, ctx->buffer_id);
            ui_surface_retire(ctx, ctx->front_buffer_id);
            ctx->buffer_id = 0;
            ctx->front_buffer_id = 0;
            ctx->mapped_base = NULL;
            ctx->front_mapped = NULL;
            ui_surface_detach_retired(ctx);
            for (int32_t waits = 0; ctx->retiring && !ctx->peer_gone && waits < 20; ++waits)
                (void)wasmos_sys_event_loop_poll(ui_ctx_loop(ctx), 64);
        }
    }
    return 0;
}

#ifdef __cplusplus
}
#endif

#endif
