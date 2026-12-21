#include "wasmos/libui.h"

int32_t ui_list_view_index_at(const ui_component_t* lv, const ui_list_view_data_t* d,
                              int32_t pointer_x, int32_t pointer_y) {
    if (!lv || !d)
        return -1;
    return ui_rows_index_at(lv, pointer_x, pointer_y);
}

void ui_render_list_view(ui_context_t* ctx, const ui_component_t* c, ui_rect_t draw_bounds,
                         ui_rect_t clip, int32_t offset_y) {
    (void)offset_y;
    ui_rows_render(ctx, c, draw_bounds, clip);
}

void ui_layout_list_view(ui_context_t* ctx, ui_component_t* p) {
    (void)ctx;
    ui_rows_layout(p);
}

void ui_list_view_handle_pointer_press(ui_context_t* ctx, ui_component_t* lv, int32_t pointer_x,
                                       int32_t pointer_y) {
    ui_list_view_data_t* d = (ui_list_view_data_t*)lv->component_data;
    if (d && d->list.count > 0) {
        const int32_t idx = ui_list_view_index_at(lv, d, pointer_x, pointer_y);
        if (idx >= 0 && idx < d->list.count) {
            d->list.selected = idx;
            ui_mark_dirty(ctx);
            if (d->on_select)
                d->on_select(ctx, lv->id, idx, d->on_select_user);
        }
    }
}

void ui_list_view_handle_activate(ui_context_t* ctx, ui_component_t* lv, int32_t pointer_x,
                                  int32_t pointer_y) {
    ui_list_view_data_t* d = (ui_list_view_data_t*)lv->component_data;
    if (!d || d->list.count <= 0 || !d->on_activate)
        return;
    const int32_t idx = ui_list_view_index_at(lv, d, pointer_x, pointer_y);
    if (idx < 0 || idx >= d->list.count)
        return;
    d->list.selected = idx;
    d->on_activate(ctx, lv->id, idx, d->on_activate_user);
    ui_mark_dirty(ctx);
}

void ui_list_view_handle_secondary_click(ui_context_t* ctx, ui_component_t* lv, int32_t pointer_x,
                                         int32_t pointer_y) {
    ui_list_view_data_t* d = (ui_list_view_data_t*)lv->component_data;
    if (!d || d->list.count <= 0 || !d->on_secondary_click)
        return;
    const int32_t idx = ui_list_view_index_at(lv, d, pointer_x, pointer_y);
    if (idx < 0 || idx >= d->list.count)
        return;
    d->list.selected = idx;
    d->on_secondary_click(ctx, lv->id, idx, d->on_secondary_click_user);
    ui_mark_dirty(ctx);
}

void ui_list_view_handle_scroll_drag(ui_context_t* ctx, ui_component_t* c, int32_t dy) {
    if (ui_rows_scroll_drag(c, dy))
        ui_mark_dirty(ctx);
}

void ui_list_view_destroy_data(ui_component_t* c) {
    if (!c || !c->component_data)
        return;
    ui_list_view_data_t* d = (ui_list_view_data_t*)c->component_data;
    ui_rows_free_list(&d->list);
    ui_rows_free_columns(&d->columns, &d->column_count);
    free(d);
    c->component_data = NULL;
}
