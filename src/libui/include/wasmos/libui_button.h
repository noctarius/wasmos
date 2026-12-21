#ifndef WASMOS_LIBUI_BUTTON_H
#define WASMOS_LIBUI_BUTTON_H

/* libui_button.h - Button component specific rendering and behavior.
 * Included by libui.h after the core types; defined in
 * src/libui/src/libui_button.c.
 */

/* Render op for UI_COMPONENT_BUTTON. The core has already filled bg_color (in
 * the button's shape: rounded when c->radius > 0) and strokes a square border
 * after. A pressed button is refilled 25 % darker, a hovered one (hover_bg set
 * and the pointer over it) in hover_bg. Then the icon and the label are drawn
 * in fg_color, centred together both ways with a 6 px gap between them.
 * Centring costs one text measurement per frame. */
void ui_render_button(ui_context_t* ctx, const ui_component_t* c, ui_rect_t draw_bounds,
                      ui_rect_t clip, int32_t offset_y);

/* Release op for UI_COMPONENT_BUTTON: fires the application's on_click, if any.
 * Reached only when the press and the release both landed on this component. It
 * does not mark the context dirty — the core clears `pressed` and does that. */
void ui_button_handle_pointer_release(ui_context_t* ctx, ui_component_t* c);

#endif /* WASMOS_LIBUI_BUTTON_H */
