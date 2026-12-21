#include "wasmos/libui.h"

ui_slider_data_t* ui_slider_data(ui_context_t* ctx, int32_t id) {
    ui_component_t* c = ui_component_by_id(ctx, id);
    if (!c || c->type != UI_COMPONENT_SLIDER || !c->component_data)
        return NULL;
    return (ui_slider_data_t*)c->component_data;
}

void ui_slider_span(ui_rect_t b, int32_t* x0, int32_t* x1) {
    *x0 = b.x + UI_SLIDER_KNOB_W / 2;
    *x1 = b.x + b.w - UI_SLIDER_KNOB_W / 2 - 1;
    if (*x1 < *x0)
        *x1 = *x0;
}

int32_t ui_slider_value_at(const ui_component_t* c, const ui_slider_data_t* d, int32_t x) {
    int32_t x0, x1;
    if (d->max <= 0)
        return 0;
    ui_slider_span(c->bounds, &x0, &x1);
    if (x <= x0 || x1 == x0)
        return 0;
    if (x >= x1)
        return d->max;
    const int64_t num = (int64_t)(x - x0) * d->max + (x1 - x0) / 2;
    return (int32_t)(num / (x1 - x0));
}

int32_t ui_slider_clamp(const ui_slider_data_t* d, int32_t v) {
    if (v < 0)
        return 0;
    if (v > d->max)
        return d->max;
    return v;
}

void ui_slider_change(ui_context_t* ctx, ui_component_t* c, int32_t value, int32_t final) {
    ui_slider_data_t* d = (ui_slider_data_t*)c->component_data;
    d->value = ui_slider_clamp(d, value);
    ui_mark_dirty(ctx);
    if (d->on_change)
        d->on_change(ctx, c->id, d->value, final, d->user);
}

void ui_render_slider(ui_context_t* ctx, const ui_component_t* c, ui_rect_t draw_bounds,
                      ui_rect_t clip, int32_t offset_y) {
    (void)offset_y;
    const ui_slider_data_t* d = (const ui_slider_data_t*)c->component_data;
    if (!d)
        return;
    int32_t x0, x1;
    ui_slider_span(draw_bounds, &x0, &x1);
    const int32_t kx = d->max > 0 ? x0 + (int32_t)((int64_t)(x1 - x0) * d->value / d->max) : x0;
    const int32_t ty = draw_bounds.y + (draw_bounds.h - UI_SLIDER_TRACK_H) / 2;
    const uint32_t track = d->track_color ? d->track_color : UI_SLIDER_DEFAULT_TRACK;
    const uint32_t fill = d->fill_color ? d->fill_color : UI_SLIDER_DEFAULT_FILL;
    const uint32_t knob = d->knob_color ? d->knob_color : UI_SLIDER_DEFAULT_KNOB;
    ui_fill_rect_clip(ctx->mapped_base,
                      ctx->width,
                      ctx->height,
                      x0,
                      ty,
                      x1 - x0 + 1,
                      UI_SLIDER_TRACK_H,
                      track,
                      clip);
    ui_fill_rect_clip(
        ctx->mapped_base, ctx->width, ctx->height, x0, ty, kx - x0, UI_SLIDER_TRACK_H, fill, clip);
    const int32_t kh = draw_bounds.h > 4 ? draw_bounds.h - 4 : draw_bounds.h;
    ui_fill_round_rect_clip(ctx->mapped_base,
                            ctx->width,
                            ctx->height,
                            kx - UI_SLIDER_KNOB_W / 2,
                            draw_bounds.y + (draw_bounds.h - kh) / 2,
                            UI_SLIDER_KNOB_W,
                            kh,
                            3,
                            knob,
                            clip);
}

void ui_slider_handle_pointer_press(ui_context_t* ctx, ui_component_t* c, int32_t x, int32_t y) {
    (void)y;
    ui_slider_data_t* d = (ui_slider_data_t*)c->component_data;
    if (!d)
        return;
    d->dragging = 1;
    ui_slider_change(ctx, c, ui_slider_value_at(c, d, x), 0);
}

void ui_slider_handle_pointer_drag(ui_context_t* ctx, ui_component_t* c, int32_t x, int32_t y) {
    (void)y;
    ui_slider_data_t* d = (ui_slider_data_t*)c->component_data;
    if (!d || !d->dragging)
        return;
    const int32_t v = ui_slider_value_at(c, d, x);
    if (v != d->value)
        ui_slider_change(ctx, c, v, 0);
}

void ui_slider_handle_pointer_release(ui_context_t* ctx, ui_component_t* c) {
    ui_slider_data_t* d = (ui_slider_data_t*)c->component_data;
    if (!d || !d->dragging)
        return;
    d->dragging = 0;
    ui_slider_change(ctx, c, d->value, 1);
}

void ui_slider_handle_key(ui_context_t* ctx, ui_component_t* c, uint32_t key) {
    ui_slider_data_t* d = (ui_slider_data_t*)c->component_data;
    if (!d || d->dragging)
        return;
    int32_t step = d->step;
    if (step <= 0)
        step = d->max / 20 > 0 ? d->max / 20 : 1;
    switch (ui_key_scancode(key)) {
    case UI_SLIDER_SC_LEFT:
        ui_slider_change(ctx, c, d->value - step, 1);
        break;
    case UI_SLIDER_SC_RIGHT:
        ui_slider_change(ctx, c, d->value + step, 1);
        break;
    case UI_SLIDER_SC_HOME:
        ui_slider_change(ctx, c, 0, 1);
        break;
    case UI_SLIDER_SC_END:
        ui_slider_change(ctx, c, d->max, 1);
        break;
    default:
        break;
    }
}

int32_t ui_slider_set_range(ui_context_t* ctx, int32_t id, int32_t max, int32_t step) {
    ui_slider_data_t* d = ui_slider_data(ctx, id);
    if (!d)
        return -1;
    d->max = max > 0 ? max : 0;
    d->step = step > 0 ? step : 0;
    d->value = ui_slider_clamp(d, d->value);
    ui_mark_dirty(ctx);
    return 0;
}

int32_t ui_slider_set_value(ui_context_t* ctx, int32_t id, int32_t value) {
    ui_slider_data_t* d = ui_slider_data(ctx, id);
    if (!d)
        return -1;
    if (d->dragging)
        return 1;
    value = ui_slider_clamp(d, value);
    if (value != d->value) {
        d->value = value;
        ui_mark_dirty(ctx);
    }
    return 0;
}

int32_t ui_slider_get_value(ui_context_t* ctx, int32_t id) {
    const ui_slider_data_t* d = ui_slider_data(ctx, id);
    return d ? d->value : -1;
}

int32_t ui_slider_set_action(ui_context_t* ctx, int32_t id, ui_slider_cb_t cb, void* user) {
    ui_slider_data_t* d = ui_slider_data(ctx, id);
    if (!d)
        return -1;
    d->on_change = cb;
    d->user = user;
    return 0;
}

int32_t ui_slider_set_colors(ui_context_t* ctx, int32_t id, uint32_t track, uint32_t fill,
                             uint32_t knob) {
    ui_slider_data_t* d = ui_slider_data(ctx, id);
    if (!d)
        return -1;
    d->track_color = track;
    d->fill_color = fill;
    d->knob_color = knob;
    ui_mark_dirty(ctx);
    return 0;
}
