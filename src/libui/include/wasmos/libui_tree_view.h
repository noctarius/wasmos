#ifndef WASMOS_LIBUI_TREE_VIEW_H
#define WASMOS_LIBUI_TREE_VIEW_H

/* libui_tree_view.h - Tree view component: a list view whose rows carry an
 * indentation depth. The nesting is presentational only — every appended row is
 * always visible, there is no collapse/expand state. Geometry, hit testing,
 * hover and rendering are the shared row machinery (libui_rows.h). */

/* Row index at (pointer_x, pointer_y) in window coordinates, or -1 when the
 * point is outside the component or past the last row. The scroll offset is
 * applied; indentation does not affect hit testing, so the blank indent area of
 * a row still selects that row. */
int32_t ui_tree_view_index_at(const ui_component_t* tv, const ui_tree_view_data_t* d,
                              int32_t pointer_x, int32_t pointer_y);

/* Render op for UI_COMPONENT_TREE_VIEW (ui_rows_render): rows indented 14 px per
 * depth level, with one vertical guide line per level in the classic (striped)
 * style. Paints its own border, so the core skips the generic one. Rows with no
 * recorded depth (the depths array absent) are drawn at level 0. */
void ui_render_tree_view(ui_context_t* ctx, const ui_component_t* c, ui_rect_t draw_bounds,
                         ui_rect_t clip, int32_t offset_y);

/* Layout op: the tree has no child components, so this only recomputes the
 * scroll range and clamps the offset and the selection (ui_rows_layout). */
void ui_layout_tree_view(ui_context_t* ctx, ui_component_t* p);

/* Pointer-press op: select the row under the pointer and mark the context
 * dirty. A press below the last row changes nothing; no callback fires. */
void ui_tree_view_handle_pointer_press(ui_context_t* ctx, ui_component_t* tv, int32_t pointer_x,
                                       int32_t pointer_y);

/* Left double-click over a row: select it, then invoke on_activate with the
 * row index. Does nothing when no callback is installed or no row is hit. */
void ui_tree_view_handle_activate(ui_context_t* ctx, ui_component_t* tv, int32_t pointer_x,
                                  int32_t pointer_y);

/* Right click over a row: select it, then invoke on_secondary_click. Same no-op
 * conditions as ui_tree_view_handle_activate(). */
void ui_tree_view_handle_secondary_click(ui_context_t* ctx, ui_component_t* tv, int32_t pointer_x,
                                         int32_t pointer_y);

/* Scroll-drag op: `dy` is thumb travel (ui_rows_scroll_drag). A tree that fits
 * entirely does not scroll. */
void ui_tree_view_handle_scroll_drag(ui_context_t* ctx, ui_component_t* c, int32_t dy);

/* destroy_data op for UI_COMPONENT_TREE_VIEW: frees the rows
 * (ui_rows_free_list), the depth array and the data struct itself, then clears
 * component_data. Tolerates a NULL component or already-cleared data. */
void ui_tree_view_destroy_data(ui_component_t* c);

#endif /* WASMOS_LIBUI_TREE_VIEW_H */
