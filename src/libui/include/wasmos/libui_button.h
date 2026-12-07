#ifndef WASMOS_LIBUI_BUTTON_H
#define WASMOS_LIBUI_BUTTON_H

/* libui_button.h - Button component specific rendering and behavior.
 * Included by libui.h after core generic facilities are defined.
 */

/* Render op for UI_COMPONENT_BUTTON. The core has already filled bg_color (in
 * the button's shape: rounded when c->radius > 0) and strokes a square border
 * after. A pressed button is refilled 25 % darker, a hovered one (hover_bg set
 * and the pointer over it) in hover_bg. Then the icon and the label are drawn
 * in fg_color, centred together both ways with a 6 px gap between them.
 * Centring costs one text measurement per frame. */
static inline void ui_render_button(ui_context_t* ctx, const ui_component_t* c,
                                    ui_rect_t draw_bounds, ui_rect_t clip, int32_t offset_y) {
    const ui_font_face_t* face = ui_component_face(ctx, c);
    (void)offset_y;
    const ui_button_data_t* d = (const ui_button_data_t*)c->component_data;
    if (c->pressed) {
        uint32_t col = c->bg_color;
        const uint32_t r = ((col >> 16) & 0xFFu) * 3u / 4u;
        const uint32_t g = ((col >> 8) & 0xFFu) * 3u / 4u;
        const uint32_t b = (col & 0xFFu) * 3u / 4u;
        col = (col & 0xFF000000u) | (r << 16) | (g << 8) | b;
        ui_fill_component_bg(ctx, c, draw_bounds, col, clip);
    } else if (d && d->hover_bg && ctx->hover_button_id == c->id) {
        ui_fill_component_bg(ctx, c, draw_bounds, d->hover_bg, clip);
    }
    const char* text = (d && d->text.text) ? d->text.text : "";
    const int32_t tw = text[0] ? ui_measure_text_in(ctx, face, text) : 0;
    const int32_t icon_px = (d && d->icon != UI_ICON_NONE) ? d->icon_px : 0;
    const int32_t gap = (icon_px > 0 && tw > 0) ? 6 : 0;
    int32_t x = draw_bounds.x + (draw_bounds.w - (icon_px + gap + tw)) / 2;
    if (icon_px > 0) {
        (void)ui_draw_icon(ctx,
                           d->icon,
                           x,
                           draw_bounds.y + (draw_bounds.h - icon_px) / 2,
                           icon_px,
                           c->fg_color,
                           clip);
        x += icon_px + gap;
    }
    if (tw > 0)
        ui_draw_text_in(ctx,
                        face,
                        x,
                        draw_bounds.y + (draw_bounds.h - ui_face_px(ctx, face)) / 2,
                        text,
                        c->fg_color,
                        clip);
}

/* Release op for UI_COMPONENT_BUTTON: fires the application's on_click, if any.
 * Reached only when the press and the release both landed on this component. It
 * does not mark the context dirty — the core clears `pressed` and does that. */
static inline void ui_button_handle_pointer_release(ui_context_t* ctx, ui_component_t* c) {
    if (c->on_click)
        c->on_click(ctx, c->id, c->on_click_user);
}

#endif /* WASMOS_LIBUI_BUTTON_H */
