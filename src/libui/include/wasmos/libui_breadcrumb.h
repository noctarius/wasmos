#ifndef WASMOS_LIBUI_BREADCRUMB_H
#define WASMOS_LIBUI_BREADCRUMB_H

/* libui_breadcrumb.h - Breadcrumb component: an absolute path drawn as
 * clickable segments, the root as an icon and every further component as its
 * name, separated by chevrons. Clicking a segment calls on_segment with its
 * level: 0 for the root, n for the path's first n components. The component
 * does not navigate itself; the application maps the level to a path.
 *
 * A path wider than the component keeps the root and the deepest segments that
 * fit, with an ellipsis between them, so the segment the user is in stays
 * visible; when not even that fits, the deepest segment is shown alone. The
 * text is the path (ui_component_set_text); it is split at '/'
 * and empty components ("//") are skipped. */

#define UI_BREADCRUMB_PAD 6     /* inner padding and space around a chevron */
#define UI_BREADCRUMB_ICON 16   /* root icon and chevron size */
#define UI_BREADCRUMB_SEG_PAD 6 /* horizontal padding inside a segment's hover fill */

/* One laid-out segment: its level, its text span inside the path (empty for
 * the root), and where it is drawn. */
typedef struct {
    int32_t level;
    int32_t start;
    int32_t len;
    int32_t x;
    int32_t w;
} ui_breadcrumb_seg_t;

/* Visit every segment of `path` from the root in order, measuring each, and
 * lay them out left to right from `x0` within `max_w`. Writes the visible
 * segments to `out` (at most `cap`, which must hold every component of the
 * path plus one) and returns how many; *elided is set when segments between the
 * root and the first visible deeper one were dropped to fit. Segments whose
 * text is not in the run cache yet measure 0 wide; the frame that has them lays
 * out again. */
int32_t ui_breadcrumb_layout(ui_context_t* ctx, const ui_font_face_t* face, const char* path,
                             int32_t x0, int32_t max_w, ui_breadcrumb_seg_t* out, int32_t cap,
                             int32_t* elided, int32_t ellipsis_w);

/* The number of segments `path` can produce: one per '/' plus the root. */
int32_t ui_breadcrumb_capacity(const char* path);

/* Run `fn` over the laid-out segments of `c` (allocating the segment array on
 * the heap when the path is deep); returns what fn returned, or -1 when the
 * array could not be allocated. */
typedef int32_t (*ui_breadcrumb_visit_t)(ui_context_t* ctx, const ui_component_t* c,
                                         const ui_breadcrumb_seg_t* segs, int32_t count,
                                         int32_t elided, void* arg);

int32_t ui_breadcrumb_with_layout(ui_context_t* ctx, const ui_component_t* c, ui_rect_t r,
                                  ui_breadcrumb_visit_t fn, void* arg);

/* The level of the segment at window x coordinate `x`, or -1 for none. */
int32_t ui_breadcrumb_hit(ui_context_t* ctx, const ui_component_t* c,
                          const ui_breadcrumb_seg_t* segs, int32_t count, int32_t elided,
                          void* arg);

int32_t ui_breadcrumb_level_at(ui_context_t* ctx, const ui_component_t* c, int32_t x, int32_t y);

typedef struct {
    ui_rect_t bounds;
    ui_rect_t clip;
} ui_breadcrumb_paint_t;

int32_t ui_breadcrumb_paint(ui_context_t* ctx, const ui_component_t* c,
                            const ui_breadcrumb_seg_t* segs, int32_t count, int32_t elided,
                            void* arg);

/* Render op for UI_COMPONENT_BREADCRUMB: the core filled the background (and,
 * for a rounded breadcrumb, its border); this draws the segments, the deepest
 * in fg_color and the others in muted_fg, with the hovered one on hover_bg. */
void ui_render_breadcrumb(ui_context_t* ctx, const ui_component_t* c, ui_rect_t draw_bounds,
                          ui_rect_t clip, int32_t offset_y);

/* Release op: the press and the release both landed on the breadcrumb; call
 * on_segment with the level of the segment under the pointer, if any. The
 * deepest segment (the path itself) is reported too. */
void ui_breadcrumb_handle_pointer_release(ui_context_t* ctx, ui_component_t* c);

/* Move the segment hover of breadcrumb `c` to the pointer, or to none when
 * `inside` is 0. Returns 1 when that changed what it draws. */
int32_t ui_breadcrumb_set_hover(ui_context_t* ctx, ui_component_t* c, int32_t inside);

/* destroy_data op for UI_COMPONENT_BREADCRUMB: frees the path and the data
 * struct, then clears component_data. Tolerates already-cleared data. */
void ui_breadcrumb_destroy_data(ui_component_t* c);

#endif /* WASMOS_LIBUI_BREADCRUMB_H */
