#ifndef WASMOS_LIBUI_MENU_ITEM_H
#define WASMOS_LIBUI_MENU_ITEM_H

/* libui_menu_item.h - Menu item component: tree-based popup system.
 *
 * Every MENU_ITEM is a node.  Leaves carry an on_click callback.  Non-leaves
 * open their own popup window on hover (preview, no focus) and hand it focus
 * on click.  Depth is arbitrary — each non-leaf item manages one popup window
 * that lists its direct children.
 *
 * A popup is a real compositor window with its own shared buffer, not an
 * overlay in the bar window. Two consequences run through this file: popup
 * pointer events arrive already in popup-local coordinates and are routed by
 * window id (so ui_menu_item_popup_contains() must answer false for bar-window
 * coordinates), and a popup row's component bounds are republished in SCREEN
 * coordinates by ui_menu_item_popup_render() so a sub-popup can be positioned
 * against them.
 *
 * Rows are a fixed 22 px tall and popups are at least 160 px wide. A row may
 * carry an icon (ui_menu_item_set_icon), drawn UI_MENU_ICON_PX square at the
 * row's left; the labels of a popup with any icon start past that column. A
 * row may also carry a badge (ui_menu_item_set_badge), drawn UI_MENU_ICON_PX
 * square at the row's right end (UI_MENU_BADGE_RIGHT), left of the sub-menu
 * arrow when the row has one.
 *
 * A context menu is a MENU_ITEM never appended to the tree: ui_menu_popup()
 * opens its popup at a point of the window, which is the only way it shows.
 * Its entries behave like a bar item's.
 */

#define UI_MENU_ICON_PX 16
#define UI_MENU_ICON_COLOR 0xFFAABBCCu
/* Pixels between a popup row's badge and the row's right edge, and the width
 * of the sub-menu arrow column at that edge, which a badge stays left of. */
#define UI_MENU_BADGE_RIGHT 6
#define UI_MENU_ARROW_W 14

/* The x of the badge of a popup row `popup_w` wide, `submenu` when the row
 * opens a sub-menu. */
int32_t ui_menu_badge_x(int32_t popup_w, int32_t submenu);

/* Count direct children of a MENU_ITEM component. Zero means the item is a
 * leaf and has no popup; the count also sets the popup's height. */
int32_t ui_menu_item_child_count(const ui_context_t* ctx, const ui_component_t* mi);

/* Return the child component at zero-based row index, or NULL if out of range.
 * Row order is sibling order, which is the order the popup paints them in. */
ui_component_t* ui_menu_item_child_at_row(ui_context_t* ctx, const ui_component_t* mi, int32_t row);

/* Render op for UI_COMPONENT_MENU_ITEM, drawing only the item's own label in
 * the window it lives in (the bar for a top-level item), with a highlight fill
 * while it is open or pressed. Its entries are children painted into the popup
 * window by ui_menu_item_popup_render(), which is why the core stops here and
 * does not descend. */
void ui_render_menu_item(ui_context_t* ctx, const ui_component_t* c, ui_rect_t draw_bounds,
                         ui_rect_t clip, int32_t offset_y);

/* Compute the screen position/size for the popup window of mi: at its anchor
 * for a context menu (ui_menu_popup), to the right of its row if the parent is
 * another MENU_ITEM, below the item otherwise (a bar item).
 *
 * Width is max(mi->bounds.w, 160) and height is child_count * 22. All four
 * out-parameters are optional. Placement reads mi->bounds, which for a sub-menu
 * is the row rect published by ui_menu_item_popup_render() — so that render
 * must have run since the row moved, or the popup lands at a stale position.
 *
 * When the display's size is known (ui_context_t.display_w/display_h) the
 * popup is kept inside it: a sub-menu that would cross the right edge opens to
 * the left of its row, a context menu that would cross the bottom edge opens
 * upward from its anchor, and any other overflow is shifted back onto the
 * display. With the size unknown the popup can lie partly off-screen. */
void ui_menu_item_popup_position(const ui_context_t* ctx, const ui_component_t* mi,
                                 int32_t child_count, int32_t* out_x, int32_t* out_y,
                                 int32_t* out_w, int32_t* out_h);

/* Always false, by design. The popup is a separate compositor window, so its
 * events arrive with coordinates relative to that window and are routed by
 * window id in ui_loop_handle_event. The core find_*_at walkers only ever pass
 * bar-window coordinates, and answering true here would map them onto popup
 * rows. The vtable slot stays filled so the core keeps asking the component. */
bool ui_menu_item_popup_contains(const ui_context_t* ctx, const ui_component_t* c, int32_t x,
                                 int32_t y);

/* Repaint the popup's own framebuffer: one row per direct child, the hovered
 * row highlighted, and a '>' marker on rows that have children of their own.
 * Also republishes every child's bounds as its row rect in SCREEN coordinates,
 * which is what ui_menu_item_popup_position() reads to place a sub-popup — so
 * this must run before opening one.
 *
 * TODO: a popup draws into its one surface, which the compositor shows while
 * this runs, so a hover repaint can be seen half drawn; give popups the
 * surface pair main windows have (libui.h, the surface exchange). */
void ui_menu_item_popup_render(ui_context_t* ctx, ui_component_t* mi, int32_t hovered_row);

/* --- The popup lifecycle on the window's loop ------------------------------
 *
 * A popup opens through a chain of intents, each the continuation of the
 * previous reply: CREATE_WINDOW (from the event endpoint, so the popup's events
 * reach the window's loop), SET_WINDOW_FLAGS (INVISIBLE while it has no
 * content), MOVE_WINDOW, GET_SURFACE_SPEC, then acquire + lend READ + map and
 * ATTACH_SURFACE. Once attached it is painted and presented; the first
 * successful present reveals it (flags without INVISIBLE) and, when it should
 * have focus, focuses it. At most one present is in flight; a repaint meanwhile
 * presents again after the reply.
 *
 * A context menu first asks where its window is (GET_WINDOW_POSITION) and how
 * large the display is (GET_DISPLAY_INFO), which turn its anchor into a screen
 * position, and then opens like any popup.
 *
 * Closing never waits either. An open popup's window and surface are handed to
 * a teardown record (DESTROY_WINDOW, then DETACH_SURFACE, then release), and the
 * item's fields are reset at once, so it can open a new popup immediately. A
 * close that arrives while the popup is still opening is remembered
 * (popup_close_wanted) and carried out when the step in flight answers. */

typedef enum {
    UI_POPUP_CLOSED = 0,
    UI_POPUP_LOCATING, /* a context menu: its window's position and the display asked */
    UI_POPUP_CREATING,
    UI_POPUP_FLAGS,
    UI_POPUP_MOVING,
    UI_POPUP_SPEC,
    UI_POPUP_ATTACHING,
    UI_POPUP_OPEN,
} ui_popup_step_t;

/* What a closed popup still owes the compositor. Freed when done. It copies the
 * loop and endpoints its requests use rather than pointing at the window, which
 * may be gone first: an app window (ui_app_open) is destroyed while the app's
 * loop runs on, and the teardown finishes on it. */
typedef struct {
    wasmos_sys_event_loop_t* loop;
    int32_t gfx_endpoint;
    int32_t event_endpoint;
    int32_t win_id;
    int32_t buf_id;
} ui_popup_teardown_t;

void ui_popup_teardown_released(void* user, const wasmos_ipc_message_t* reply);

void ui_popup_teardown_destroyed(void* user, const wasmos_ipc_message_t* reply);

/* Hand a window and a surface (either may be 0) to a teardown record. */
void ui_popup_teardown(ui_context_t* ctx, int32_t win_id, int32_t buf_id);

/* Send a popup request as an intent whose user is the popup's record. */
int32_t ui_popup_request(ui_menu_item_data_t* d, int32_t opcode, int32_t a0, int32_t a1, int32_t a2,
                         int32_t a3, void (*on_reply)(void* user, const wasmos_ipc_message_t*));

/* Forget every request still in flight for this popup record: their answers
 * then match no intent and are dropped. */
void ui_popup_cancel_requests(ui_context_t* ctx, ui_menu_item_data_t* d);

/* Reset the popup fields to CLOSED, handing what it held to a teardown. */
void ui_popup_reset(ui_context_t* ctx, ui_menu_item_data_t* d);

/* The step in flight answered: whether the chain goes on. A close asked for in
 * the meantime, or a failed step, ends it here. */
int32_t ui_popup_continue(ui_menu_item_data_t* d, const wasmos_ipc_message_t* reply);

void ui_popup_on_revealed(void* user, const wasmos_ipc_message_t* reply);

void ui_popup_on_present(void* user, const wasmos_ipc_message_t* reply);

/* Present the popup's surface (already painted). At most one present is in
 * flight; a repaint meanwhile presents again when it is answered. */
void ui_menu_item_popup_present(ui_context_t* ctx, ui_menu_item_data_t* d);

void ui_popup_on_attach(void* user, const wasmos_ipc_message_t* reply);

void ui_popup_on_spec(void* user, const wasmos_ipc_message_t* reply);

void ui_popup_on_move(void* user, const wasmos_ipc_message_t* reply);

void ui_popup_on_flags(void* user, const wasmos_ipc_message_t* reply);

void ui_popup_on_create(void* user, const wasmos_ipc_message_t* reply);

/* Close mi's popup and, recursively, every descendant's (clearing their
 * dropdown_open too). Never waits: an open popup's window and surface go to a
 * teardown record and the fields reset at once; a popup still opening is
 * closed when its step in flight answers.
 *
 * mi's own dropdown_open is deliberately left alone, so a caller that closes
 * the window without clearing the flag will see ui_menu_item_sync_popup()
 * reopen it on the next drain. */
void ui_menu_item_popup_close(ui_context_t* ctx, ui_component_t* mi);

/* Start opening mi's popup. Requires dropdown_open to be set already and does
 * nothing for a leaf item or a popup that already exists or is opening (a close
 * asked for meanwhile is withdrawn instead). Whether the popup takes focus
 * depends on the parent: a top-level item (parent is the MENU_BAR) and a
 * context menu focus their popup, a sub-menu opened by hover stays a
 * focus-less preview until clicked. A context menu whose anchor is not on
 * screen yet is not opened here but by ui_menu_popup(), and its request is
 * dropped. */
void ui_menu_item_popup_open(ui_context_t* ctx, ui_component_t* mi);

/* Flag-only open/close for a bar item. ui_loop_drain -> ui_menu_item_sync_popup
 * turns dropdown_open into the actual popup window.
 *
 * Open is refused for a leaf (an item with no children), so nothing is marked
 * dirty in that case. Close always sets the flag and marks dirty, whether or
 * not a popup exists. Neither issues any compositor IPC. */
void ui_menu_item_open_dropdown(ui_context_t* ctx, ui_component_t* mi);

void ui_menu_item_close_dropdown(ui_context_t* ctx, ui_component_t* mi);

/* Reconcile the popup window with dropdown_open. Called for every MENU_ITEM
 * from ui_loop_drain, so a flag flipped anywhere takes effect on the next
 * repaint; a size change reopens the window.
 *
 * Closed with no window, or open with a window of the right height, are both
 * no-ops, except that an open popup is repainted and presented when text
 * runs have settled since it was last painted (ui_text_cache_t.generation).
 * The height comparison is how an item whose entries changed gets a correctly
 * sized popup; a change that leaves the child count the same is not detected
 * and the popup keeps its old contents until something else repaints it. */
void ui_menu_item_sync_popup(ui_context_t* ctx, ui_component_t* mi);

/* Handle one GFX_EVENT_POINTER from mi's popup window. msg->arg3 carries
 * popup-window coordinates, so the row is py / item_h with no translation.
 * Hover moves open/close sub-popups as a preview; a left release activates a
 * leaf's on_click or hands the sub-popup focus.
 *
 * The caller must have routed the event to the component that owns the window
 * it came from; this function does not check the event's window id. Button-down
 * events queued before the popup existed are discarded until the first release
 * (popup_flushing), so the click that opened a menu cannot immediately pick a
 * row under the cursor. Activation happens on release, not press. A release
 * outside the popup does nothing — dismissal comes from FOCUS_LOST. */
void ui_menu_item_handle_popup_event(ui_context_t* ctx, ui_component_t* mi,
                                     const gfx_event_record_t* ev);

/* Pointer release inside the bar window: a leaf bar item fires its on_click,
 * a non-leaf toggles its own dropdown after closing its siblings. Popup rows
 * are handled by ui_menu_item_handle_popup_event instead.
 *
 * (x, y) are bar-window coordinates. Only items whose parent is a MENU_BAR are
 * considered, and the first one containing the point wins; a release that hits
 * none does nothing. Toggling only sets flags — the window itself follows on
 * the next ui_loop_drain(). */
void ui_menu_item_handle_pointer_release(ui_context_t* ctx, int32_t x, int32_t y);

/* Close every menu popup in the context. The mi argument is the component that
 * observed the focus loss and is not otherwise consulted: dismissal is
 * all-or-nothing across the whole menu hierarchy.
 *
 * Clears dropdown_open on every MENU_ITEM in the pool and closes any popup each
 * still owns or is opening, then marks the context dirty. Never waits. */
void ui_menu_item_dismiss_popup(ui_context_t* ctx, ui_component_t* mi);

void ui_popup_on_display(void* user, const wasmos_ipc_message_t* reply);

void ui_popup_on_position(void* user, const wasmos_ipc_message_t* reply);

/* Open MENU_ITEM `menu_id` as a context menu: its popup, listing its entries,
 * with its top-left corner at (x, y) in the window's content coordinates
 * (where a pointer event says the pointer is), kept inside the display
 * (ui_menu_item_popup_position). The menu must be a MENU_ITEM with entries that
 * was never appended to the tree (ui_component_create_menu_item, then
 * ui_menu_item_add_item for each entry). Any menu open in the window closes
 * first, this one included, so a second call moves the menu.
 *
 * Never waits: the window's position and the display's size are asked for
 * (GFX_IPC_GET_WINDOW_POSITION, GFX_IPC_GET_DISPLAY_INFO) and the popup opens
 * once both are answered; it takes the focus when it shows, and goes when the
 * focus leaves it (a click elsewhere) or an entry is chosen, which closes it
 * before the entry's on_click runs. A failed step leaves the menu closed.
 * The entries may be rebuilt while it is closed
 * (ui_component_remove_children, then ui_menu_item_add_item).
 *
 * Returns WASMOS_ERR_NONE when the menu is on its way, WASMOS_ERR_GFX_INVALID
 * for an id that is not such a menu or one without entries,
 * WASMOS_ERR_GFX_BUSY while the window is not open yet, and
 * WASMOS_ERR_GFX_NO_REPLY when the first request could not be sent. */
int32_t ui_menu_popup(ui_context_t* ctx, int32_t menu_id, int32_t x, int32_t y);

/* Where the popup of MENU_ITEM `menu_id` is on screen: 1 with `out` filled once
 * the popup shows (its first frame presented), 0 while it is closed or still
 * opening. */
int32_t ui_menu_popup_rect(ui_context_t* ctx, int32_t menu_id, ui_rect_t* out);

/* destroy_data op for UI_COMPONENT_MENU_ITEM: frees the label, ends the popup
 * if one is open or opening, frees the data struct and clears component_data.
 * Tolerates already-cleared data; the component pointer itself must be
 * non-NULL.
 *
 * Requests still in flight for the popup are cancelled, since their
 * continuations name this record. Its window is destroyed without waiting
 * (DESTROY_WINDOW is sent and its answer is not awaited, because the context
 * may be going away with it) and its surface is released, which revokes the
 * compositor's borrow. */
void ui_menu_item_destroy_data(ui_component_t* c);

#endif /* WASMOS_LIBUI_MENU_ITEM_H */
