#include "wasmos/libui.h"

void ui_render_button(ui_context_t* ctx, const ui_component_t* c, ui_rect_t draw_bounds,
                      ui_rect_t clip, int32_t offset_y) {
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

void ui_button_handle_pointer_release(ui_context_t* ctx, ui_component_t* c) {
    if (c->on_click)
        c->on_click(ctx, c->id, c->on_click_user);
}
