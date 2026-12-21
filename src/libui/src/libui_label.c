#include "wasmos/libui.h"

void ui_render_label(ui_context_t* ctx, const ui_component_t* c, ui_rect_t draw_bounds,
                     ui_rect_t clip, int32_t offset_y) {
    const ui_font_face_t* face = ui_component_face(ctx, c);
    (void)offset_y;
    ui_text_data_t* td = (ui_text_data_t*)c->component_data;
    ui_draw_text_in(ctx,
                    face,
                    draw_bounds.x + c->padding_px,
                    draw_bounds.y + (draw_bounds.h - ui_face_px(ctx, face)) / 2,
                    (td && td->text) ? td->text : "",
                    c->fg_color,
                    clip);
}
