#include "wasmos/libui.h"

/* The CANVAS `id` names in `ctx`, in *out: WASMOS_ERR_NONE, or the packed code
 * of the refusal (wasmos/libui_canvas.h). */
static int32_t canvas_data(ui_context_t* ctx, int32_t id, ui_canvas_data_t** out) {
    if (!ctx)
        return WASMOS_INVAL;
    ui_component_t* c = ui_component_by_id(ctx, id);
    if (!c)
        return WASMOS_ERR_UI_NO_COMPONENT;
    if (c->type != UI_COMPONENT_CANVAS || !c->component_data)
        return WASMOS_ERR_UI_WRONG_KIND;
    *out = (ui_canvas_data_t*)c->component_data;
    return WASMOS_ERR_NONE;
}

int32_t ui_component_set_canvas(ui_context_t* ctx, int32_t id, ui_canvas_paint_cb_t paint,
                                ui_canvas_key_cb_t key, void* user) {
    ui_canvas_data_t* d = NULL;
    const int32_t rc = canvas_data(ctx, id, &d);
    if (rc != WASMOS_ERR_NONE)
        return rc;
    d->paint = paint;
    d->key = key;
    d->user = user;
    return WASMOS_ERR_NONE;
}

int32_t ui_component_set_canvas_wheel(ui_context_t* ctx, int32_t id, ui_canvas_wheel_cb_t wheel) {
    ui_canvas_data_t* d = NULL;
    const int32_t rc = canvas_data(ctx, id, &d);
    if (rc != WASMOS_ERR_NONE)
        return rc;
    d->wheel = wheel;
    return WASMOS_ERR_NONE;
}

int32_t ui_component_set_canvas_pointer(ui_context_t* ctx, int32_t id,
                                        ui_canvas_pointer_cb_t pointer) {
    ui_canvas_data_t* d = NULL;
    const int32_t rc = canvas_data(ctx, id, &d);
    if (rc != WASMOS_ERR_NONE)
        return rc;
    d->pointer = pointer;
    return WASMOS_ERR_NONE;
}

/* Whether component `id` (0: none) can hold keyboard focus: WASMOS_ERR_NONE,
 * or the packed code of the refusal. */
static int32_t focus_target(ui_context_t* ctx, int32_t id) {
    if (!ctx)
        return WASMOS_INVAL;
    if (id == 0)
        return WASMOS_ERR_NONE;
    const ui_component_t* c = ui_component_by_id(ctx, id);
    if (!c)
        return WASMOS_ERR_UI_NO_COMPONENT;
    if (!ui_component_ops[c->type].handle_key)
        return WASMOS_ERR_UI_WRONG_KIND;
    return WASMOS_ERR_NONE;
}

int32_t ui_component_focus(ui_context_t* ctx, int32_t id) {
    const int32_t rc = focus_target(ctx, id);
    if (rc != WASMOS_ERR_NONE)
        return rc;
    ctx->focused_component_id = id;
    ui_mark_dirty(ctx);
    return WASMOS_ERR_NONE;
}

int32_t ui_component_set_default_focus(ui_context_t* ctx, int32_t id) {
    const int32_t rc = focus_target(ctx, id);
    if (rc != WASMOS_ERR_NONE)
        return rc;
    ctx->default_focus_id = id;
    return WASMOS_ERR_NONE;
}

void ui_canvas_fill(ui_context_t* ctx, int32_t x, int32_t y, int32_t w, int32_t h, uint32_t color,
                    ui_rect_t clip) {
    if (!ctx || !ctx->mapped_base)
        return;
    ui_fill_rect_clip(ctx->mapped_base, ctx->width, ctx->height, x, y, w, h, color, clip);
}

void ui_canvas_blit(ui_context_t* ctx, int32_t x, int32_t y, int32_t w, int32_t h,
                    const uint8_t* pixels, int32_t stride, uint32_t format, ui_rect_t clip) {
    if (!ctx || !ctx->mapped_base || !pixels || w <= 0 || h <= 0)
        return;
    if (format != UI_PIXELS_RGBA8_PREMUL && format != UI_PIXELS_BGRA8_PREMUL)
        return;
    /* The image's rectangle, cut to the clip and to the surface (whose stride
     * is ctx->width pixels, as for ui_fill_rect). */
    const ui_rect_t surface = {0, 0, ctx->width, ctx->height};
    const ui_rect_t r =
        ui_rect_intersect(ui_rect_intersect((ui_rect_t){x, y, w, h}, clip), surface);
    if (r.w <= 0 || r.h <= 0)
        return;
    for (int32_t yy = r.y; yy < r.y + r.h; ++yy) {
        const uint8_t* src = pixels + (size_t)(yy - y) * (size_t)stride + (size_t)(r.x - x) * 4u;
        uint8_t* dst = ctx->mapped_base + ((size_t)yy * (size_t)ctx->width + (size_t)r.x) * 4u;
        if (format == UI_PIXELS_BGRA8_PREMUL) {
            memcpy(dst, src, (size_t)r.w * 4u);
            continue;
        }
        /* One word per pixel: the image's bytes R, G, B, A read as one
         * little-endian word 0xAABBGGRR (the image may be unaligned; a
         * constant-size __builtin_memcpy is one load, whatever -fno-builtin
         * says of memcpy), written as the surface's 0xAARRGGBB to its
         * word-aligned rows. */
        uint32_t* out = (uint32_t*)(void*)dst;
        for (int32_t xx = 0; xx < r.w; ++xx) {
            uint32_t v;
            __builtin_memcpy(&v, src + (size_t)xx * 4u, sizeof(v));
            out[xx] = (v & 0xff00ff00u) | ((v & 0xffu) << 16) | ((v >> 16) & 0xffu);
        }
    }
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
