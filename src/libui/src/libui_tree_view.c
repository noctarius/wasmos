#include "wasmos/libui.h"

int32_t ui_tree_view_index_at(const ui_component_t* tv, const ui_tree_view_data_t* d,
                              int32_t pointer_x, int32_t pointer_y) {
    if (!tv || !d)
        return -1;
    return ui_rows_index_at(tv, pointer_x, pointer_y);
}

void ui_render_tree_view(ui_context_t* ctx, const ui_component_t* c, ui_rect_t draw_bounds,
                         ui_rect_t clip, int32_t offset_y) {
    (void)offset_y;
    ui_rows_render(ctx, c, draw_bounds, clip);
}

void ui_layout_tree_view(ui_context_t* ctx, ui_component_t* p) {
    (void)ctx;
    ui_rows_layout(p);
}

void ui_tree_view_handle_pointer_press(ui_context_t* ctx, ui_component_t* tv, int32_t pointer_x,
                                       int32_t pointer_y) {
    ui_tree_view_data_t* d = (ui_tree_view_data_t*)tv->component_data;
    if (d && d->list.count > 0) {
        const int32_t idx = ui_tree_view_index_at(tv, d, pointer_x, pointer_y);
        if (idx >= 0 && idx < d->list.count) {
            d->list.selected = idx;
            ui_mark_dirty(ctx);
            if (d->on_select)
                d->on_select(ctx, tv->id, idx, d->on_select_user);
        }
    }
}

void ui_tree_view_handle_activate(ui_context_t* ctx, ui_component_t* tv, int32_t pointer_x,
                                  int32_t pointer_y) {
    ui_tree_view_data_t* d = (ui_tree_view_data_t*)tv->component_data;
    if (!d || d->list.count <= 0 || !d->on_activate)
        return;
    const int32_t idx = ui_tree_view_index_at(tv, d, pointer_x, pointer_y);
    if (idx < 0 || idx >= d->list.count)
        return;
    d->list.selected = idx;
    d->on_activate(ctx, tv->id, idx, d->on_activate_user);
    ui_mark_dirty(ctx);
}

void ui_tree_view_handle_secondary_click(ui_context_t* ctx, ui_component_t* tv, int32_t pointer_x,
                                         int32_t pointer_y) {
    ui_tree_view_data_t* d = (ui_tree_view_data_t*)tv->component_data;
    if (!d || d->list.count <= 0 || !d->on_secondary_click)
        return;
    const int32_t idx = ui_tree_view_index_at(tv, d, pointer_x, pointer_y);
    if (idx < 0 || idx >= d->list.count)
        return;
    d->list.selected = idx;
    d->on_secondary_click(ctx, tv->id, idx, d->on_secondary_click_user);
    ui_mark_dirty(ctx);
}

void ui_tree_view_handle_scroll_drag(ui_context_t* ctx, ui_component_t* c, int32_t dy) {
    if (ui_rows_scroll_drag(c, dy))
        ui_mark_dirty(ctx);
}

void ui_tree_view_destroy_data(ui_component_t* c) {
    if (!c || !c->component_data)
        return;
    ui_tree_view_data_t* d = (ui_tree_view_data_t*)c->component_data;
    ui_rows_free_list(&d->list);
    free(d->depths);
    free(d);
    c->component_data = NULL;
}
