#ifndef WASMOS_LIBUI_CANVAS_H
#define WASMOS_LIBUI_CANVAS_H

/* libui_canvas.h - CANVAS, a component whose content the application paints.
 *
 * libui lays a canvas out like any other component and fills its background;
 * then it calls the application's paint callback with the canvas's bounds and a
 * clip narrowed to them, so what the callback draws stays inside the canvas.
 * The callback draws with ui_canvas_fill and the text helpers
 * (ui_draw_text_in, ui_measure_text_in, ui_face_px, ui_face_ascent), in any of
 * the window's faces (ui_font_face): a terminal draws a cell grid in a
 * monospaced face this way. A canvas has no border and no padding unless the
 * application sets them, and children are not laid out inside it.
 *
 * A canvas takes keyboard focus like a text input: when it is clicked, or when
 * the application gives it focus (ui_component_focus). Keys then go to its key
 * callback. The mouse wheel turned over a canvas goes to its wheel callback
 * (ui_component_set_canvas_wheel), focused or not, and pointer gestures over it
 * -- press, release, click, double click, drag -- to its pointer callback
 * (ui_component_set_canvas_pointer). A canvas repaints when the window does; an
 * application whose content changed calls ui_mark_dirty().
 *
 * Included by libui.h after the core and the text helpers. */

/* Install `paint` and `key` (either may be NULL) and `user` on canvas `id`.
 * Returns 0, or -1 when `id` is not a canvas. Does not mark the window dirty. */
static inline int32_t ui_component_set_canvas(ui_context_t* ctx, int32_t id,
                                              ui_canvas_paint_cb_t paint, ui_canvas_key_cb_t key,
                                              void* user) {
    ui_component_t* c = ui_component_by_id(ctx, id);
    if (!c || c->type != UI_COMPONENT_CANVAS || !c->component_data)
        return -1;
    ui_canvas_data_t* d = (ui_canvas_data_t*)c->component_data;
    d->paint = paint;
    d->key = key;
    d->user = user;
    return 0;
}

/* Install `wheel` (NULL removes it) on canvas `id`; it gets the canvas's
 * `user`. Returns 0, or -1 when `id` is not a canvas. */
static inline int32_t ui_component_set_canvas_wheel(ui_context_t* ctx, int32_t id,
                                                    ui_canvas_wheel_cb_t wheel) {
    ui_component_t* c = ui_component_by_id(ctx, id);
    if (!c || c->type != UI_COMPONENT_CANVAS || !c->component_data)
        return -1;
    ((ui_canvas_data_t*)c->component_data)->wheel = wheel;
    return 0;
}

/* Install `pointer` (NULL removes it) on canvas `id`; it gets the canvas's
 * `user`. Returns 0, or -1 when `id` is not a canvas. */
static inline int32_t ui_component_set_canvas_pointer(ui_context_t* ctx, int32_t id,
                                                      ui_canvas_pointer_cb_t pointer) {
    ui_component_t* c = ui_component_by_id(ctx, id);
    if (!c || c->type != UI_COMPONENT_CANVAS || !c->component_data)
        return -1;
    ((ui_canvas_data_t*)c->component_data)->pointer = pointer;
    return 0;
}

/* Give component `id` keyboard focus, or take it away from every component
 * with 0. Only a kind that takes keys can hold focus (a CANVAS, TEXT_INPUT,
 * DROPDOWN). Returns 0, or -1 for an unknown id or a kind that takes no keys
 * (focus is then unchanged). Marks the window dirty, since a focused text
 * input or dropdown draws differently. */
static inline int32_t ui_component_focus(ui_context_t* ctx, int32_t id) {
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

/* Name component `id` the window's default keyboard target, or name none
 * with 0. A left press on a component that takes no keys then gives `id`
 * focus instead of clearing it, so a window whose one keyboard target is
 * surrounded by padding or labels keeps the keyboard wherever it is clicked.
 * A press on another kind that takes keys still focuses that one. Returns 0,
 * or -1 for an unknown id or a kind that takes no keys (the default is then
 * unchanged). Focus itself is not moved; see ui_component_focus. */
static inline int32_t ui_component_set_default_focus(ui_context_t* ctx, int32_t id) {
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

/* Fill the rectangle (x, y, w, h), in window coordinates, with `color`
 * (0xAARRGGBB, written as is), inside `clip` only. For a paint callback; does
 * nothing without a mapped surface. */
static inline void ui_canvas_fill(ui_context_t* ctx, int32_t x, int32_t y, int32_t w, int32_t h,
                                  uint32_t color, ui_rect_t clip) {
    if (!ctx || !ctx->mapped_base)
        return;
    ui_fill_rect_clip(ctx->mapped_base, ctx->width, ctx->height, x, y, w, h, color, clip);
}

/* Render op for UI_COMPONENT_CANVAS: the application's paint callback, with
 * the clip narrowed to the canvas. */
static inline void ui_render_canvas(ui_context_t* ctx, const ui_component_t* c,
                                    ui_rect_t draw_bounds, ui_rect_t clip, int32_t offset_y) {
    (void)offset_y;
    const ui_canvas_data_t* d = (const ui_canvas_data_t*)c->component_data;
    if (!d || !d->paint)
        return;
    const ui_rect_t inside = ui_rect_intersect(clip, draw_bounds);
    if (inside.w <= 0 || inside.h <= 0)
        return;
    d->paint(ctx, c->id, draw_bounds, inside, d->user);
}

/* Key op for UI_COMPONENT_CANVAS: the application's key callback, with the
 * flags of the key being dispatched (ctx->key_flags). */
static inline void ui_canvas_handle_key(ui_context_t* ctx, ui_component_t* c, uint32_t key) {
    const ui_canvas_data_t* d = (const ui_canvas_data_t*)c->component_data;
    if (d && d->key)
        d->key(ctx, c->id, key, ctx->key_flags, d->user);
}

/* libui.h defines it after including this header. */
static inline int32_t ui_find_component_at(ui_context_t* ctx, int32_t id, int32_t x, int32_t y);

/* GFX_EVENT_WHEEL at window coordinates (x, y): the wheel callback of the
 * canvas there, if it has one. */
static inline void ui_canvas_handle_wheel(ui_context_t* ctx, int32_t x, int32_t y,
                                          int32_t notches) {
    if (notches == 0)
        return;
    ui_component_t* c = ui_component_by_id(ctx, ui_find_component_at(ctx, ctx->root_id, x, y));
    if (!c || c->type != UI_COMPONENT_CANVAS)
        return;
    const ui_canvas_data_t* d = (const ui_canvas_data_t*)c->component_data;
    if (d && d->wheel)
        d->wheel(ctx, c->id, notches, d->user);
}

/* Hand a pointer gesture at window coordinates (x, y) to the canvas there,
 * if it has a pointer callback. */
static inline void ui_canvas_handle_gesture(ui_context_t* ctx, int32_t x, int32_t y,
                                            uint32_t button, uint32_t gesture) {
    ui_component_t* c = ui_component_by_id(ctx, ui_find_component_at(ctx, ctx->root_id, x, y));
    if (!c || c->type != UI_COMPONENT_CANVAS)
        return;
    const ui_canvas_data_t* d = (const ui_canvas_data_t*)c->component_data;
    if (d && d->pointer)
        d->pointer(ctx, c->id, x - c->bounds.x, y - c->bounds.y, button, gesture, d->user);
}

#endif /* WASMOS_LIBUI_CANVAS_H */
