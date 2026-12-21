#include "wasmos/libui.h"

int32_t ui_component_set_canvas(ui_context_t* ctx, int32_t id, ui_canvas_paint_cb_t paint,
                                ui_canvas_key_cb_t key, void* user) {
    ui_component_t* c = ui_component_by_id(ctx, id);
    if (!c || c->type != UI_COMPONENT_CANVAS || !c->component_data)
        return -1;
    ui_canvas_data_t* d = (ui_canvas_data_t*)c->component_data;
    d->paint = paint;
    d->key = key;
    d->user = user;
    return 0;
}

int32_t ui_component_set_canvas_wheel(ui_context_t* ctx, int32_t id, ui_canvas_wheel_cb_t wheel) {
    ui_component_t* c = ui_component_by_id(ctx, id);
    if (!c || c->type != UI_COMPONENT_CANVAS || !c->component_data)
        return -1;
    ((ui_canvas_data_t*)c->component_data)->wheel = wheel;
    return 0;
}

int32_t ui_component_set_canvas_pointer(ui_context_t* ctx, int32_t id,
                                        ui_canvas_pointer_cb_t pointer) {
    ui_component_t* c = ui_component_by_id(ctx, id);
    if (!c || c->type != UI_COMPONENT_CANVAS || !c->component_data)
        return -1;
    ((ui_canvas_data_t*)c->component_data)->pointer = pointer;
    return 0;
}

int32_t ui_component_focus(ui_context_t* ctx, int32_t id) {
    if (!ctx)
        return -1;
    if (id != 0) {
        ui_component_t* c = ui_component_by_id(ctx, id);
        if (!c || !ui_component_ops[c->type].handle_key)
            return -1;
    }
    ctx->focused_component_id = id;
    ui_mark_dirty(ctx);
    return 0;
}

int32_t ui_component_set_default_focus(ui_context_t* ctx, int32_t id) {
    if (!ctx)
        return -1;
    if (id != 0) {
        ui_component_t* c = ui_component_by_id(ctx, id);
        if (!c || !ui_component_ops[c->type].handle_key)
            return -1;
    }
    ctx->default_focus_id = id;
    return 0;
}

void ui_canvas_fill(ui_context_t* ctx, int32_t x, int32_t y, int32_t w, int32_t h, uint32_t color,
                    ui_rect_t clip) {
    if (!ctx || !ctx->mapped_base)
        return;
    ui_fill_rect_clip(ctx->mapped_base, ctx->width, ctx->height, x, y, w, h, color, clip);
}

void ui_render_canvas(ui_context_t* ctx, const ui_component_t* c, ui_rect_t draw_bounds,
                      ui_rect_t clip, int32_t offset_y) {
    (void)offset_y;
    const ui_canvas_data_t* d = (const ui_canvas_data_t*)c->component_data;
    if (!d || !d->paint)
        return;
    const ui_rect_t inside = ui_rect_intersect(clip, draw_bounds);
    if (inside.w <= 0 || inside.h <= 0)
        return;
    d->paint(ctx, c->id, draw_bounds, inside, d->user);
}

void ui_canvas_handle_key(ui_context_t* ctx, ui_component_t* c, uint32_t key) {
    const ui_canvas_data_t* d = (const ui_canvas_data_t*)c->component_data;
    if (d && d->key)
        d->key(ctx, c->id, key, ctx->key_flags, d->user);
}

void ui_canvas_handle_wheel(ui_context_t* ctx, int32_t x, int32_t y, int32_t notches) {
    if (notches == 0)
        return;
    ui_component_t* c = ui_component_by_id(ctx, ui_find_component_at(ctx, ctx->root_id, x, y));
    if (!c || c->type != UI_COMPONENT_CANVAS)
        return;
    const ui_canvas_data_t* d = (const ui_canvas_data_t*)c->component_data;
    if (d && d->wheel)
        d->wheel(ctx, c->id, notches, d->user);
}

void ui_canvas_handle_gesture(ui_context_t* ctx, int32_t x, int32_t y, uint32_t button,
                              uint32_t gesture) {
    ui_component_t* c = ui_component_by_id(ctx, ui_find_component_at(ctx, ctx->root_id, x, y));
    if (!c || c->type != UI_COMPONENT_CANVAS)
        return;
    const ui_canvas_data_t* d = (const ui_canvas_data_t*)c->component_data;
    if (d && d->pointer)
        d->pointer(ctx, c->id, x - c->bounds.x, y - c->bounds.y, button, gesture, d->user);
}
