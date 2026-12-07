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
static inline int32_t ui_breadcrumb_layout(ui_context_t* ctx, const ui_font_face_t* face,
                                           const char* path, int32_t x0, int32_t max_w,
                                           ui_breadcrumb_seg_t* out, int32_t cap, int32_t* elided,
                                           int32_t ellipsis_w) {
    int32_t n = 0;
    *elided = 0;
    if (cap <= 0)
        return 0;
    out[n++] = (ui_breadcrumb_seg_t){0, 0, 0, 0, UI_BREADCRUMB_ICON + 2 * UI_BREADCRUMB_SEG_PAD};
    char name[128];
    const int32_t len = path ? (int32_t)strlen(path) : 0;
    int32_t level = 0;
    for (int32_t i = 0; i < len && n < cap;) {
        while (i < len && path[i] == '/')
            i++;
        const int32_t start = i;
        while (i < len && path[i] != '/')
            i++;
        if (i == start)
            break;
        int32_t seg_len = i - start;
        if (seg_len >= (int32_t)sizeof(name))
            seg_len = (int32_t)sizeof(name) - 1;
        memcpy(name, path + start, (size_t)seg_len);
        name[seg_len] = '\0';
        level++;
        out[n++] =
            (ui_breadcrumb_seg_t){level,
                                  start,
                                  seg_len,
                                  0,
                                  ui_measure_text_in(ctx, face, name) + 2 * UI_BREADCRUMB_SEG_PAD};
    }
    /* Each segment after the root is preceded by a chevron. */
    const int32_t chevron_w = UI_BREADCRUMB_ICON;
    int32_t total = 0;
    for (int32_t i = 0; i < n; ++i)
        total += out[i].w + (i > 0 ? chevron_w : 0);
    int32_t first = 1;
    while (total > max_w && first < n - 1) {
        total -= out[first].w + chevron_w;
        if (!*elided)
            total += ellipsis_w + chevron_w;
        *elided = 1;
        first++;
    }
    if (total > max_w && n > 1) {
        /* Not even the root, an ellipsis and the deepest segment fit: the
         * deepest alone is what the user needs to see and click. */
        out[0] = out[n - 1];
        n = 1;
        *elided = 1;
    } else if (first > 1) {
        for (int32_t i = first; i < n; ++i)
            out[1 + i - first] = out[i];
        n -= first - 1;
    }
    int32_t x = x0;
    for (int32_t i = 0; i < n; ++i) {
        if (i > 0)
            x += chevron_w;
        if (i == 1 && *elided)
            x += ellipsis_w + chevron_w;
        out[i].x = x;
        x += out[i].w;
    }
    return n;
}

/* The number of segments `path` can produce: one per '/' plus the root. */
static inline int32_t ui_breadcrumb_capacity(const char* path) {
    int32_t cap = 2;
    for (const char* p = path; p && *p; ++p)
        cap += (*p == '/');
    return cap;
}

/* Run `fn` over the laid-out segments of `c` (allocating the segment array on
 * the heap when the path is deep); returns what fn returned, or -1 when the
 * array could not be allocated. */
typedef int32_t (*ui_breadcrumb_visit_t)(ui_context_t* ctx, const ui_component_t* c,
                                         const ui_breadcrumb_seg_t* segs, int32_t count,
                                         int32_t elided, void* arg);

static inline int32_t ui_breadcrumb_with_layout(ui_context_t* ctx, const ui_component_t* c,
                                                ui_rect_t r, ui_breadcrumb_visit_t fn, void* arg) {
    const ui_breadcrumb_data_t* d = (const ui_breadcrumb_data_t*)c->component_data;
    const char* path = (d && d->text.text) ? d->text.text : "/";
    const int32_t cap = ui_breadcrumb_capacity(path);
    ui_breadcrumb_seg_t stack[16];
    ui_breadcrumb_seg_t* segs = stack;
    if (cap > (int32_t)(sizeof(stack) / sizeof(stack[0]))) {
        segs = (ui_breadcrumb_seg_t*)malloc((size_t)cap * sizeof(*segs));
        if (!segs)
            return -1;
    }
    int32_t elided = 0;
    const ui_font_face_t* face = ui_component_face(ctx, c);
    const int32_t ellipsis_w = ui_measure_text_in(ctx, face, "...");
    const int32_t n = ui_breadcrumb_layout(ctx,
                                           face,
                                           path,
                                           r.x + UI_BREADCRUMB_PAD,
                                           r.w - 2 * UI_BREADCRUMB_PAD,
                                           segs,
                                           cap,
                                           &elided,
                                           ellipsis_w);
    const int32_t rc = fn(ctx, c, segs, n, elided, arg);
    if (segs != stack)
        free(segs);
    return rc;
}

/* The level of the segment at window x coordinate `x`, or -1 for none. */
static inline int32_t ui_breadcrumb_hit(ui_context_t* ctx, const ui_component_t* c,
                                        const ui_breadcrumb_seg_t* segs, int32_t count,
                                        int32_t elided, void* arg) {
    (void)ctx;
    (void)c;
    (void)elided;
    const int32_t x = *(const int32_t*)arg;
    for (int32_t i = 0; i < count; ++i) {
        if (x >= segs[i].x && x < segs[i].x + segs[i].w)
            return segs[i].level;
    }
    return -1;
}

static inline int32_t ui_breadcrumb_level_at(ui_context_t* ctx, const ui_component_t* c, int32_t x,
                                             int32_t y) {
    if (!c || !c->component_data || x < c->bounds.x || y < c->bounds.y ||
        x >= c->bounds.x + c->bounds.w || y >= c->bounds.y + c->bounds.h)
        return -1;
    return ui_breadcrumb_with_layout(ctx, c, c->bounds, ui_breadcrumb_hit, &x);
}

typedef struct {
    ui_rect_t bounds;
    ui_rect_t clip;
} ui_breadcrumb_paint_t;

static inline int32_t ui_breadcrumb_paint(ui_context_t* ctx, const ui_component_t* c,
                                          const ui_breadcrumb_seg_t* segs, int32_t count,
                                          int32_t elided, void* arg) {
    const ui_breadcrumb_paint_t* p = (const ui_breadcrumb_paint_t*)arg;
    const ui_breadcrumb_data_t* d = (const ui_breadcrumb_data_t*)c->component_data;
    const char* path = (d && d->text.text) ? d->text.text : "/";
    const int32_t fill_h = p->bounds.h - 8;
    const int32_t fill_y = p->bounds.y + 4;
    const int32_t icon_y = p->bounds.y + (p->bounds.h - UI_BREADCRUMB_ICON) / 2;
    const ui_font_face_t* face = ui_component_face(ctx, c);
    const int32_t text_y = p->bounds.y + (p->bounds.h - ui_face_px(ctx, face)) / 2;
    const uint32_t muted = d && d->muted_fg ? d->muted_fg : c->fg_color;
    char name[128];
    for (int32_t i = 0; i < count; ++i) {
        const ui_breadcrumb_seg_t* s = &segs[i];
        const int32_t last = (i == count - 1);
        if (i > 0) {
            int32_t cx = s->x - UI_BREADCRUMB_ICON;
            if (i == 1 && elided) {
                const int32_t ew = ui_measure_text_in(ctx, face, "...");
                (void)ui_draw_icon(ctx,
                                   UI_ICON_CHEVRON_RIGHT,
                                   cx - ew - UI_BREADCRUMB_ICON,
                                   icon_y,
                                   UI_BREADCRUMB_ICON,
                                   muted,
                                   p->clip);
                ui_draw_text_in(ctx, face, cx - ew, text_y, "...", muted, p->clip);
            }
            (void)ui_draw_icon(
                ctx, UI_ICON_CHEVRON_RIGHT, cx, icon_y, UI_BREADCRUMB_ICON, muted, p->clip);
        }
        if (d && d->hover_bg && d->hovered_level == s->level && !last)
            ui_fill_round_rect_clip(ctx->mapped_base,
                                    ctx->width,
                                    ctx->height,
                                    s->x,
                                    fill_y,
                                    s->w,
                                    fill_h,
                                    6,
                                    d->hover_bg,
                                    p->clip);
        const uint32_t color = last ? c->fg_color : muted;
        if (s->level == 0) {
            (void)ui_draw_icon(ctx,
                               d && d->root_icon ? d->root_icon : UI_ICON_HARD_DRIVE,
                               s->x + UI_BREADCRUMB_SEG_PAD,
                               icon_y,
                               UI_BREADCRUMB_ICON,
                               color,
                               p->clip);
            continue;
        }
        memcpy(name, path + s->start, (size_t)s->len);
        name[s->len] = '\0';
        ui_draw_text_in(ctx, face, s->x + UI_BREADCRUMB_SEG_PAD, text_y, name, color, p->clip);
    }
    return 0;
}

/* Render op for UI_COMPONENT_BREADCRUMB: the core filled the background (and,
 * for a rounded breadcrumb, its border); this draws the segments, the deepest
 * in fg_color and the others in muted_fg, with the hovered one on hover_bg. */
static inline void ui_render_breadcrumb(ui_context_t* ctx, const ui_component_t* c,
                                        ui_rect_t draw_bounds, ui_rect_t clip, int32_t offset_y) {
    (void)offset_y;
    ui_breadcrumb_paint_t p = {draw_bounds, ui_rect_intersect(clip, draw_bounds)};
    (void)ui_breadcrumb_with_layout(ctx, c, draw_bounds, ui_breadcrumb_paint, &p);
}

/* Release op: the press and the release both landed on the breadcrumb; call
 * on_segment with the level of the segment under the pointer, if any. The
 * deepest segment (the path itself) is reported too. */
static inline void ui_breadcrumb_handle_pointer_release(ui_context_t* ctx, ui_component_t* c) {
    ui_breadcrumb_data_t* d = (ui_breadcrumb_data_t*)c->component_data;
    if (!d || !d->on_segment)
        return;
    const int32_t level = ui_breadcrumb_level_at(ctx, c, ctx->pointer_x, ctx->pointer_y);
    if (level >= 0)
        d->on_segment(ctx, c->id, level, d->on_segment_user);
}

/* Move the segment hover of breadcrumb `c` to the pointer, or to none when
 * `inside` is 0. Returns 1 when that changed what it draws. */
static inline int32_t ui_breadcrumb_set_hover(ui_context_t* ctx, ui_component_t* c,
                                              int32_t inside) {
    ui_breadcrumb_data_t* d = (ui_breadcrumb_data_t*)c->component_data;
    if (!d || !d->hover_bg)
        return 0;
    const int32_t level =
        inside ? ui_breadcrumb_level_at(ctx, c, ctx->pointer_x, ctx->pointer_y) : -1;
    if (level == d->hovered_level)
        return 0;
    d->hovered_level = level;
    return 1;
}

/* destroy_data op for UI_COMPONENT_BREADCRUMB: frees the path and the data
 * struct, then clears component_data. Tolerates already-cleared data. */
static inline void ui_breadcrumb_destroy_data(ui_component_t* c) {
    if (!c || !c->component_data)
        return;
    ui_breadcrumb_data_t* d = (ui_breadcrumb_data_t*)c->component_data;
    free(d->text.text);
    free(d);
    c->component_data = NULL;
}

#endif /* WASMOS_LIBUI_BREADCRUMB_H */
