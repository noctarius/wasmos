#ifndef WASMOS_LIBUI_SLIDER_H
#define WASMOS_LIBUI_SLIDER_H

/* libui_slider.h - SLIDER: a horizontal value in 0..max.
 *
 * The knob is dragged with the left button: the press moves it to the
 * pointer and captures the pointer (ui_find_draggable_at), every move while
 * the button stays down moves it again, also beyond the slider's bounds, and
 * the release ends the drag. Nothing follows the pointer out of the window:
 * a window that loses the focus mid-drag ends the drag there, with its last
 * value. With keyboard focus, Left and Right step the value
 * by `step` and Home and End jump to 0 and max. The application hears every
 * change through on_change: with final = 0 for each move of a drag, 1 for its
 * release and for each key. ui_slider_set_value, the application's own
 * setter, reports nothing, and is ignored while the user drags, so a value
 * the application keeps updating (a playback position) never fights the
 * pointer. */

/* The knob's width in pixels; the track's thickness. */
#define UI_SLIDER_KNOB_W 10
#define UI_SLIDER_TRACK_H 4

/* The defaults are the modern palette explorer uses (border, accent, text). */
#define UI_SLIDER_DEFAULT_TRACK 0xFF2A3546u
#define UI_SLIDER_DEFAULT_FILL 0xFF5B9BE6u
#define UI_SLIDER_DEFAULT_KNOB 0xFFE4EAF2u

/* Set-1 scancodes of the keys a slider takes (the extended navigation block). */
#define UI_SLIDER_SC_LEFT 0x4Bu
#define UI_SLIDER_SC_RIGHT 0x4Du
#define UI_SLIDER_SC_HOME 0x47u
#define UI_SLIDER_SC_END 0x4Fu

ui_slider_data_t* ui_slider_data(ui_context_t* ctx, int32_t id);

/* The knob's travel: the x of value 0 and of value max, knob centres. */
void ui_slider_span(ui_rect_t b, int32_t* x0, int32_t* x1);

/* The value at window x, rounded to the nearest and clamped to 0..max. */
int32_t ui_slider_value_at(const ui_component_t* c, const ui_slider_data_t* d, int32_t x);

int32_t ui_slider_clamp(const ui_slider_data_t* d, int32_t v);

/* Store `value` and tell the application, even when it did not change: a
 * release must always reach it with final = 1. */
void ui_slider_change(ui_context_t* ctx, ui_component_t* c, int32_t value, int32_t final);

void ui_render_slider(ui_context_t* ctx, const ui_component_t* c, ui_rect_t draw_bounds,
                      ui_rect_t clip, int32_t offset_y);

void ui_slider_handle_pointer_press(ui_context_t* ctx, ui_component_t* c, int32_t x, int32_t y);

void ui_slider_handle_pointer_drag(ui_context_t* ctx, ui_component_t* c, int32_t x, int32_t y);

void ui_slider_handle_pointer_release(ui_context_t* ctx, ui_component_t* c);

void ui_slider_handle_key(ui_context_t* ctx, ui_component_t* c, uint32_t key);

/* Set the range to 0..max (a negative max stores 0) and the keyboard step (0:
 * max / 20, at least 1); the value is clamped into it. Returns 0, or -1 for
 * another kind or an unknown id. */
int32_t ui_slider_set_range(ui_context_t* ctx, int32_t id, int32_t max, int32_t step);

/* Move the knob to `value` (clamped) without reporting it. Ignored while the
 * user drags. Returns 0, 1 when ignored, or -1 for another kind. */
int32_t ui_slider_set_value(ui_context_t* ctx, int32_t id, int32_t value);

/* The slider's value, or -1 for another kind or an unknown id. */
int32_t ui_slider_get_value(ui_context_t* ctx, int32_t id);

/* Install the change callback (NULL: none). Returns 0, or -1 for another kind. */
int32_t ui_slider_set_action(ui_context_t* ctx, int32_t id, ui_slider_cb_t cb, void* user);

/* Colors of the track, the part left of the knob and the knob; 0 keeps the
 * default. Returns 0, or -1 for another kind. */
int32_t ui_slider_set_colors(ui_context_t* ctx, int32_t id, uint32_t track, uint32_t fill,
                             uint32_t knob);

#endif /* WASMOS_LIBUI_SLIDER_H */
