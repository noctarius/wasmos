#ifndef WASMOS_LIBUI_LIST_VIEW_H
#define WASMOS_LIBUI_LIST_VIEW_H

/* libui_list_view.h - List view component: rows of text with an optional
 * icon per row and optional columns under a header. Geometry, hit testing,
 * hover and rendering are the shared row machinery (libui_rows.h); this file
 * holds the list's own ops. */

/* Row index at (pointer_x, pointer_y) in window coordinates, or -1 when the
 * point is outside the component, on the column header, or past the last row.
 * The current scroll offset is applied, so the result indexes d->list.items
 * directly. The scrollbar gutter is not excluded: a click on the scrollbar
 * still resolves to the row beside it. */
int32_t ui_list_view_index_at(const ui_component_t* lv, const ui_list_view_data_t* d,
                              int32_t pointer_x, int32_t pointer_y);

/* Render op for UI_COMPONENT_LIST_VIEW (ui_rows_render). It paints its own
 * border, so the core skips the generic one; it has no child components. */
void ui_render_list_view(ui_context_t* ctx, const ui_component_t* c, ui_rect_t draw_bounds,
                         ui_rect_t clip, int32_t offset_y);

/* Layout op for UI_COMPONENT_LIST_VIEW. Assigns no child bounds (the rows are
 * not components); ui_rows_layout recomputes the scroll range and clamps the
 * offset and the selection. The clamp turns the initial "no selection" (-1)
 * into row 0 as soon as the list is non-empty, so a list view always shows a
 * selection. */
void ui_layout_list_view(ui_context_t* ctx, ui_component_t* p);

/* Component-owned reaction handler for pointer press (selection on list items).
 * Core (after ui_find_list_view_at) calls this so list owns its specific selection logic.
 *
 * Moves the selection to the row under the pointer and marks the context dirty.
 * A press that misses every row leaves the selection unchanged. No callback
 * fires here — activation is a double-click (ui_list_view_handle_activate). */
void ui_list_view_handle_pointer_press(ui_context_t* ctx, ui_component_t* lv, int32_t pointer_x,
                                       int32_t pointer_y);

/* Left double-click over a row: select it, then invoke on_activate with the row
 * index. Does nothing when no callback is installed, the list is empty, or the
 * point hits no row — including the case where the selection would otherwise
 * have moved, so a miss changes nothing. */
void ui_list_view_handle_activate(ui_context_t* ctx, ui_component_t* lv, int32_t pointer_x,
                                  int32_t pointer_y);

/* Right click over a row: select it, then invoke on_secondary_click with the
 * row index. Same no-op conditions as ui_list_view_handle_activate(). */
void ui_list_view_handle_secondary_click(ui_context_t* ctx, ui_component_t* lv, int32_t pointer_x,
                                         int32_t pointer_y);

/* Component-owned scroll drag handler (for active scroll during pointer drag).
 * `dy` is thumb travel in pixels (ui_rows_scroll_drag). A drag on a list that
 * fits entirely does nothing. */
void ui_list_view_handle_scroll_drag(ui_context_t* ctx, ui_component_t* c, int32_t dy);

/* destroy_data op for UI_COMPONENT_LIST_VIEW: frees the rows
 * (ui_rows_free_list), the columns and their titles, and the data struct, then
 * clears component_data. Tolerates a NULL component or already-cleared data. */
void ui_list_view_destroy_data(ui_component_t* c);

#endif /* WASMOS_LIBUI_LIST_VIEW_H */
