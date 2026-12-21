#ifndef WASMOS_LIBUI_LABEL_H
#define WASMOS_LIBUI_LABEL_H

/* libui_label.h - Label component specific rendering and behavior.
 * Included by libui.h after the core types; defined in
 * src/libui/src/libui_label.c, so the core stays small.
 */

/* Render op for UI_COMPONENT_LABEL. Draws the label's text left-aligned inside
 * padding_px and vertically centred on the font size, in fg_color. The
 * background is already filled by the core, and the core also strokes the
 * border afterwards. An unset text renders as empty rather than crashing. */
void ui_render_label(ui_context_t* ctx, const ui_component_t* c, ui_rect_t draw_bounds,
                     ui_rect_t clip, int32_t offset_y);

#endif /* WASMOS_LIBUI_LABEL_H */
