#ifndef WASMOS_LIBUI_CHECKBOX_H
#define WASMOS_LIBUI_CHECKBOX_H

/* libui_checkbox.h - Checkbox component specific rendering. */

/* Render op for UI_COMPONENT_CHECKBOX. Draws a vertically centred box at most
 * 16 px on a side (shrinking with the component height), a green inner square
 * when checked, and the label to its right in fg_color. The box uses fixed
 * theme colours, not the component's bg/border colours. */
void ui_render_checkbox(ui_context_t* ctx, const ui_component_t* c, ui_rect_t draw_bounds,
                        ui_rect_t clip, int32_t offset_y);

/* Component-owned toggle for checkbox (before its on_click).
 * Flips `checked` and marks the context dirty; does nothing when the component
 * has no data. The component pointer must actually be a CHECKBOX — the type is
 * not verified here, unlike in ui_component_set_checked(). */
void ui_checkbox_toggle(ui_context_t* ctx, ui_component_t* c);

/* Release op for UI_COMPONENT_CHECKBOX: toggles the state first, then fires the
 * application's on_click, so the callback observes the new value (through
 * ui_component_get_checked()). */
void ui_checkbox_handle_pointer_release(ui_context_t* ctx, ui_component_t* c);

#endif /* WASMOS_LIBUI_CHECKBOX_H */
