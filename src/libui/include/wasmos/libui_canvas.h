#ifndef WASMOS_LIBUI_CANVAS_H
#define WASMOS_LIBUI_CANVAS_H

/* libui_canvas.h - CANVAS, a component whose content the application paints.
 *
 * libui lays a canvas out like any other component and fills its background;
 * then it calls the application's paint callback with the canvas's bounds and a
 * clip narrowed to them, so what the callback draws stays inside the canvas.
 * The callback draws with ui_canvas_fill, ui_canvas_blit and the text helpers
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
 * The calls that return int32_t return WASMOS_ERR_NONE (0) or a packed code
 * (abi/errors.yaml): WASMOS_INVAL for a NULL context, WASMOS_ERR_UI_NO_COMPONENT
 * for an id that names no component, WASMOS_ERR_UI_WRONG_KIND for a component
 * of a kind the call does not apply to. A refused call changes nothing.
 *
 * Included by libui.h after the core types; defined in
 * src/libui/src/libui_canvas.c. */

/* Install `paint` and `key` (either may be NULL) and `user` on canvas `id`.
 * WASMOS_ERR_UI_WRONG_KIND when `id` is not a canvas. Does not mark the window
 * dirty. */
int32_t ui_component_set_canvas(ui_context_t* ctx, int32_t id, ui_canvas_paint_cb_t paint,
                                ui_canvas_key_cb_t key, void* user);

/* Install `wheel` (NULL removes it) on canvas `id`; it gets the canvas's
 * `user`. WASMOS_ERR_UI_WRONG_KIND when `id` is not a canvas. */
int32_t ui_component_set_canvas_wheel(ui_context_t* ctx, int32_t id, ui_canvas_wheel_cb_t wheel);

/* Install `pointer` (NULL removes it) on canvas `id`; it gets the canvas's
 * `user`. WASMOS_ERR_UI_WRONG_KIND when `id` is not a canvas. */
int32_t ui_component_set_canvas_pointer(ui_context_t* ctx, int32_t id,
                                        ui_canvas_pointer_cb_t pointer);

/* Give component `id` keyboard focus, or take it away from every component
 * with 0. Only a kind that takes keys can hold focus (a CANVAS, TEXT_INPUT,
 * DROPDOWN): WASMOS_ERR_UI_WRONG_KIND for a kind that takes no keys. Marks
 * the window dirty, since a focused text
 * input or dropdown draws differently. */
int32_t ui_component_focus(ui_context_t* ctx, int32_t id);

/* Name component `id` the window's default keyboard target, or name none
 * with 0. A left press on a component that takes no keys then gives `id`
 * focus instead of clearing it, so a window whose one keyboard target is
 * surrounded by padding or labels keeps the keyboard wherever it is clicked.
 * A press on another kind that takes keys still focuses that one.
 * WASMOS_ERR_UI_WRONG_KIND for a kind that takes no keys. Focus itself is not
 * moved; see ui_component_focus. */
int32_t ui_component_set_default_focus(ui_context_t* ctx, int32_t id);

/* Fill the rectangle (x, y, w, h), in window coordinates, with `color`
 * (0xAARRGGBB, written as is), inside `clip` only. For a paint callback; does
 * nothing without a mapped surface. */
void ui_canvas_fill(ui_context_t* ctx, int32_t x, int32_t y, int32_t w, int32_t h, uint32_t color,
                    ui_rect_t clip);

/* The pixel layouts ui_canvas_blit reads: four bytes per pixel, alpha
 * premultiplied. UI_PIXELS_RGBA8_PREMUL is R, G, B, A in memory order (what
 * Vello's CPU renderer produces); UI_PIXELS_BGRA8_PREMUL is B, G, R, A, the
 * surface's own layout (0xAARRGGBB read as a little-endian word). */
typedef enum {
    UI_PIXELS_RGBA8_PREMUL = 0,
    UI_PIXELS_BGRA8_PREMUL = 1,
} ui_pixel_format_t;

/* Copy the `w` x `h` image at `pixels` (`stride` bytes from one row's start to
 * the next, layout `format`, a ui_pixel_format_t) to (x, y) in window coordinates, inside `clip`
 * only. The pixels replace what is there, converted to the surface's layout
 * and not blended: a translucent pixel stays translucent in the surface,
 * which the compositor shows as if over black. For a paint callback; does
 * nothing without a mapped surface or for an unknown format. */
void ui_canvas_blit(ui_context_t* ctx, int32_t x, int32_t y, int32_t w, int32_t h,
                    const uint8_t* pixels, int32_t stride, uint32_t format, ui_rect_t clip);

/* Render op for UI_COMPONENT_CANVAS: the application's paint callback, with
 * the clip narrowed to the canvas. */
void ui_render_canvas(ui_context_t* ctx, const ui_component_t* c, ui_rect_t draw_bounds,
                      ui_rect_t clip, int32_t offset_y);

/* Key op for UI_COMPONENT_CANVAS: the application's key callback, with the
 * flags of the key being dispatched (ctx->key_flags). */
void ui_canvas_handle_key(ui_context_t* ctx, ui_component_t* c, uint32_t key);

/* GFX_EVENT_WHEEL at window coordinates (x, y): the wheel callback of the
 * canvas there, if it has one. */
void ui_canvas_handle_wheel(ui_context_t* ctx, int32_t x, int32_t y, int32_t notches);

/* Hand a pointer gesture at window coordinates (x, y) to the canvas there,
 * if it has a pointer callback. */
void ui_canvas_handle_gesture(ui_context_t* ctx, int32_t x, int32_t y, uint32_t button,
                              uint32_t gesture);

#endif /* WASMOS_LIBUI_CANVAS_H */
