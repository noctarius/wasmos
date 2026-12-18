#ifndef WASMOS_LIBUI_ROWS_H
#define WASMOS_LIBUI_ROWS_H

/* libui_rows.h - the row machinery LIST_VIEW and TREE_VIEW share: geometry,
 * hit testing, scroll range, hover, and the row renderer.
 *
 * A row view draws its items as rows of ui_row_style_t.row_h pixels inside the
 * component's padding. A list view may define columns (ui_list_column_t): a
 * header row that does not scroll, and each item's text split at '\t' into one
 * cell per column. A tree view indents each row by its depth. Either may show a
 * per-row icon (ui_component_list_set_icon) in a column of style.icon_px,
 * and a badge over that icon's corner (ui_component_list_set_badge).
 *
 * Every field of a zeroed ui_row_style_t selects the classic look (20 px
 * striped rows, square selection, no hover, no icons), so a component nobody
 * styled renders as it always has. ui_row_style_modern() is the flat preset.
 * A rounded view (component radius > 0) shows its bg_color as the background,
 * since the core paints it in the rounded shape; set it to the style's bg.
 *
 * Included by libui.h after libui_text.h. */

/* Free every item string, the item array and the icon array of `l`, leaving it
 * empty. */
static inline void ui_rows_free_list(ui_list_data_t* l) {
    if (l->items) {
        for (int32_t i = 0; i < l->count; ++i)
            free(l->items[i]);
        free(l->items);
    }
    free(l->icons);
    l->items = NULL;
    l->icons = NULL;
    l->count = l->capacity = l->icon_capacity = 0;
}

/* Free a column array and its titles, leaving it empty. */
static inline void ui_rows_free_columns(ui_list_column_t** columns, int32_t* count) {
    if (*columns) {
        for (int32_t i = 0; i < *count; ++i)
            free((*columns)[i].title);
        free(*columns);
    }
    *columns = NULL;
    *count = 0;
}

/* Classic defaults, used for every style field left 0. */
#define UI_ROWS_DEFAULT_H 20
#define UI_ROWS_DEFAULT_BG 0xFF172233u
#define UI_ROWS_DEFAULT_STRIPE_EVEN 0xFF1A283Bu
#define UI_ROWS_DEFAULT_STRIPE_ODD 0xFF1F2E43u
#define UI_ROWS_DEFAULT_SELECTED 0xFF2F5C88u
#define UI_ROWS_DEFAULT_FG 0xFFFFFFFFu
#define UI_ROWS_DEFAULT_SCROLLBAR_W 10
#define UI_ROWS_TEXT_PAD 6
#define UI_ROWS_INDENT 14

/* The flat preset: taller rows, no stripes, rounded selection and hover, a
 * 16 px icon column, muted secondary columns. Colors suit the dark window
 * background libui uses; an app may adjust any field before applying it. */
static inline ui_row_style_t ui_row_style_modern(void) {
    ui_row_style_t s;
    memset(&s, 0, sizeof(s));
    s.row_h = 26;
    s.flat = 1;
    s.radius = 6;
    s.inset_px = 4;
    s.icon_px = 16;
    s.scrollbar_w = 6;
    s.bg = 0xFF141A23u;
    s.selected_bg = 0xFF2A4E7Eu;
    s.hover_bg = 0xFF1E2734u;
    s.header_bg = 0xFF141A23u;
    s.fg = 0xFFE4EAF2u;
    s.selected_fg = 0xFFFFFFFFu;
    s.muted_fg = 0xFF8798ADu;
    s.icon_fg = 0xFF9FB3C8u;
    s.separator = 0xFF263142u;
    return s;
}

/* Pointers into a LIST_VIEW's or TREE_VIEW's data, so the shared code serves
 * both. columns/depths are NULL where the kind has none. */
typedef struct {
    ui_list_data_t* list;
    const int32_t* depths;
    ui_row_style_t* style;
    int32_t* hovered;
    int32_t* scroll_y;
    int32_t* scroll_max;
    const ui_list_column_t* columns;
    int32_t column_count;
} ui_rows_ref_t;

/* Fill `out` for a LIST_VIEW or TREE_VIEW; 0 on success, -1 for any other kind
 * or a component without data. */
static inline int32_t ui_rows_ref(const ui_component_t* c, ui_rows_ref_t* out) {
    memset(out, 0, sizeof(*out));
    if (!c || !c->component_data)
        return -1;
    if (c->type == UI_COMPONENT_LIST_VIEW) {
        ui_list_view_data_t* d = (ui_list_view_data_t*)c->component_data;
        out->list = &d->list;
        out->style = &d->style;
        out->hovered = &d->hovered;
        out->scroll_y = &d->scroll_y;
        out->scroll_max = &d->scroll_max;
        out->columns = d->columns;
        out->column_count = d->column_count;
        return 0;
    }
    if (c->type == UI_COMPONENT_TREE_VIEW) {
        ui_tree_view_data_t* d = (ui_tree_view_data_t*)c->component_data;
        out->list = &d->list;
        out->depths = d->depths;
        out->style = &d->style;
        out->hovered = &d->hovered;
        out->scroll_y = &d->scroll_y;
        out->scroll_max = &d->scroll_max;
        return 0;
    }
    return -1;
}

static inline uint32_t ui_rows_color(uint32_t value, uint32_t fallback) {
    return value ? value : fallback;
}

static inline int32_t ui_rows_row_h(const ui_row_style_t* s) {
    return s->row_h > 0 ? s->row_h : UI_ROWS_DEFAULT_H;
}

/* Height of the column header: one row when the view has columns, else 0. */
static inline int32_t ui_rows_header_h(const ui_rows_ref_t* r) {
    return r->column_count > 0 ? ui_rows_row_h(r->style) : 0;
}

/* Row index at (x, y) in window coordinates, or -1 outside the component, on
 * the header, or past the last row. Scroll is applied; indentation, icons and
 * the scrollbar gutter do not affect the result. */
static inline int32_t ui_rows_index_at(const ui_component_t* c, int32_t x, int32_t y) {
    ui_rows_ref_t r;
    if (ui_rows_ref(c, &r) != 0 || x < c->bounds.x || y < c->bounds.y ||
        x >= c->bounds.x + c->bounds.w || y >= c->bounds.y + c->bounds.h)
        return -1;
    const int32_t top = c->bounds.y + c->padding_px + ui_rows_header_h(&r);
    if (y < top)
        return -1;
    const int32_t idx = ((y - top) + *r.scroll_y) / ui_rows_row_h(r.style);
    return (idx >= 0 && idx < r.list->count) ? idx : -1;
}

/* Recompute the scroll range from the row count against the viewport below the
 * header, clamp the offset, and clamp the selection into [0, count) (so a
 * non-empty view always shows one, unless style.keep_unselected lets it stay
 * -1) and the hovered row to a valid row or -1. */
static inline void ui_rows_layout(ui_component_t* c) {
    ui_rows_ref_t r;
    if (ui_rows_ref(c, &r) != 0)
        return;
    const int32_t viewport_h = c->bounds.h - (c->padding_px * 2) - ui_rows_header_h(&r);
    const int32_t content_h = r.list->count * ui_rows_row_h(r.style);
    *r.scroll_max = (content_h > viewport_h) ? (content_h - viewport_h) : 0;
    if (*r.scroll_y > *r.scroll_max)
        *r.scroll_y = *r.scroll_max;
    if (*r.scroll_y < 0)
        *r.scroll_y = 0;
    if (r.list->selected < 0 && !r.style->keep_unselected)
        r.list->selected = 0;
    if (r.list->selected >= r.list->count)
        r.list->selected =
            (r.list->count > 0) ? (r.list->count - 1) : (r.style->keep_unselected ? -1 : 0);
    if (*r.hovered >= r.list->count)
        *r.hovered = -1;
}

/* Move the hover of row view `c` to the row at (x, y), or to none (-1) when
 * `inside` is 0. Returns 1 when that changed what the view draws. A view whose
 * style has no hover_bg draws no hover and never changes. */
static inline int32_t ui_rows_set_hover(ui_component_t* c, int32_t inside, int32_t x, int32_t y) {
    ui_rows_ref_t r;
    if (ui_rows_ref(c, &r) != 0 || !r.style->hover_bg)
        return 0;
    const int32_t idx = inside ? ui_rows_index_at(c, x, y) : -1;
    if (idx == *r.hovered)
        return 0;
    *r.hovered = idx;
    return 1;
}

/* Scroll by `dy` pixels of thumb travel (a drag on the scrollbar track, which
 * spans the viewport below the header): converted to content pixels by
 * ui_scroll_drag_delta() and clamped into [0, scroll_max]. Returns 1 when the
 * offset moved. */
static inline int32_t ui_rows_scroll_drag(ui_component_t* c, int32_t dy) {
    ui_rows_ref_t r;
    if (ui_rows_ref(c, &r) != 0 || *r.scroll_max <= 0)
        return 0;
    const int32_t before = *r.scroll_y;
    const int32_t viewport_h = c->bounds.h - (c->padding_px * 2) - ui_rows_header_h(&r);
    *r.scroll_y += ui_scroll_drag_delta(dy, viewport_h, *r.scroll_max);
    if (*r.scroll_y < 0)
        *r.scroll_y = 0;
    if (*r.scroll_y > *r.scroll_max)
        *r.scroll_y = *r.scroll_max;
    return *r.scroll_y != before;
}

/* Width in pixels of each column for a content area `content_w` wide: a column
 * with width_px > 0 gets that, and the columns with width_px <= 0 share what is
 * left equally (at least 0). Writes column_count values to `out`. */
static inline void ui_rows_column_widths(const ui_rows_ref_t* r, int32_t content_w, int32_t* out) {
    int32_t fixed = 0;
    int32_t fills = 0;
    for (int32_t i = 0; i < r->column_count; ++i) {
        if (r->columns[i].width_px > 0)
            fixed += r->columns[i].width_px;
        else
            fills++;
    }
    int32_t rest = content_w - fixed;
    if (rest < 0)
        rest = 0;
    for (int32_t i = 0; i < r->column_count; ++i) {
        out[i] = r->columns[i].width_px > 0 ? r->columns[i].width_px : (fills ? rest / fills : 0);
    }
}

/* Draw `len` bytes of `text` in `face` as one cell inside [x, x + w) on a row
 * whose top is `row_y`, left- or right-aligned, clipped to the cell and to
 * `clip`. */
static inline void ui_rows_draw_cell(ui_context_t* ctx, const ui_font_face_t* face,
                                     const char* text, int32_t len, int32_t x, int32_t w,
                                     int32_t row_y, int32_t row_h, int32_t align_right,
                                     uint32_t color, ui_rect_t clip) {
    if (len <= 0 || w <= 0)
        return;
    char stack[96];
    char* cell = stack;
    if (len >= (int32_t)sizeof(stack)) {
        cell = (char*)malloc((size_t)len + 1);
        if (!cell)
            return;
    }
    memcpy(cell, text, (size_t)len);
    cell[len] = '\0';
    const ui_rect_t cell_rect = {x, row_y, w, row_h};
    const ui_rect_t cell_clip = ui_rect_intersect(clip, cell_rect);
    int32_t tx = x;
    if (align_right) {
        const int32_t tw = ui_measure_text_in(ctx, face, cell);
        tx = x + w - tw;
        if (tx < x)
            tx = x;
    }
    ui_draw_text_in(
        ctx, face, tx, row_y + (row_h - ui_face_px(ctx, face)) / 2, cell, color, cell_clip);
    if (cell != stack)
        free(cell);
}

/* The row highlight (selection or hover) behind row `row_y`: a rounded fill
 * inset from the content edges when the style has a radius, else the full
 * row. */
static inline void ui_rows_highlight(ui_context_t* ctx, const ui_row_style_t* s, int32_t x,
                                     int32_t row_y, int32_t w, int32_t row_h, uint32_t color,
                                     ui_rect_t clip) {
    if (s->radius > 0) {
        const int32_t inset = s->inset_px > 0 ? s->inset_px : 0;
        ui_fill_round_rect_clip(ctx->mapped_base,
                                ctx->width,
                                ctx->height,
                                x + inset,
                                row_y + 1,
                                w - inset * 2,
                                row_h - 2,
                                s->radius,
                                color,
                                clip);
    } else {
        ui_fill_rect_clip(
            ctx->mapped_base, ctx->width, ctx->height, x, row_y, w, row_h, color, clip);
    }
}

/* Render op shared by LIST_VIEW and TREE_VIEW: the background, the header (list
 * columns), every row (stripes or flat, selection and hover highlight, tree
 * guides in the classic style, icon, cells), the component's own border, and a
 * scrollbar when the rows overflow. Rows outside the viewport are skipped, so
 * a long list fetches text only for what is visible. */
static inline void ui_rows_render(ui_context_t* ctx, const ui_component_t* c, ui_rect_t draw_bounds,
                                  ui_rect_t clip) {
    const ui_font_face_t* face = ui_component_face(ctx, c);
    ui_rows_ref_t r;
    if (ui_rows_ref(c, &r) != 0)
        return;
    const ui_row_style_t* s = r.style;
    const int32_t row_h = ui_rows_row_h(s);
    const int32_t header_h = ui_rows_header_h(&r);
    const int32_t scrollbar_w =
        (*r.scroll_max > 0) ? (s->scrollbar_w > 0 ? s->scrollbar_w : UI_ROWS_DEFAULT_SCROLLBAR_W)
                            : 0;
    const ui_rect_t inner = {draw_bounds.x + c->padding_px,
                             draw_bounds.y + c->padding_px,
                             draw_bounds.w - (c->padding_px * 2),
                             draw_bounds.h - (c->padding_px * 2)};
    const int32_t content_w = inner.w - scrollbar_w;
    const uint32_t fg = ui_rows_color(s->fg, UI_ROWS_DEFAULT_FG);
    const uint32_t muted = ui_rows_color(s->muted_fg, fg);
    const uint32_t selected_fg = ui_rows_color(s->selected_fg, fg);
    const uint32_t selected_bg = ui_rows_color(s->selected_bg, UI_ROWS_DEFAULT_SELECTED);
    const uint32_t icon_fg = ui_rows_color(s->icon_fg, fg);
    const int32_t icon_w = s->icon_px > 0 ? s->icon_px + UI_ROWS_TEXT_PAD : 0;

    /* A rounded view's background and border are the core's rounded fill of
     * bg_color; a square one paints the style background inside its padding. */
    if (c->radius <= 0)
        ui_fill_rect_clip(ctx->mapped_base,
                          ctx->width,
                          ctx->height,
                          inner.x,
                          inner.y,
                          inner.w,
                          inner.h,
                          ui_rows_color(s->bg, UI_ROWS_DEFAULT_BG),
                          clip);

    int32_t widths_stack[8];
    int32_t* widths = widths_stack;
    if (r.column_count > (int32_t)(sizeof(widths_stack) / sizeof(widths_stack[0]))) {
        widths = (int32_t*)malloc((size_t)r.column_count * sizeof(int32_t));
        if (!widths)
            return;
    }
    if (r.column_count > 0)
        ui_rows_column_widths(&r, content_w - UI_ROWS_TEXT_PAD, widths);

    if (header_h > 0) {
        const ui_rect_t header_clip =
            ui_rect_intersect(clip, (ui_rect_t){inner.x, inner.y, content_w, header_h});
        if (s->header_bg)
            ui_fill_rect_clip(ctx->mapped_base,
                              ctx->width,
                              ctx->height,
                              inner.x,
                              inner.y,
                              content_w,
                              header_h,
                              s->header_bg,
                              header_clip);
        int32_t cx = inner.x + UI_ROWS_TEXT_PAD;
        for (int32_t col = 0; col < r.column_count; ++col) {
            const char* title = r.columns[col].title ? r.columns[col].title : "";
            const int32_t indent = (col == 0) ? icon_w : 0;
            ui_rows_draw_cell(ctx,
                              face,
                              title,
                              (int32_t)strlen(title),
                              cx + indent,
                              widths[col] - indent - UI_ROWS_TEXT_PAD,
                              inner.y,
                              header_h,
                              r.columns[col].align_right,
                              muted,
                              header_clip);
            cx += widths[col];
        }
        ui_fill_rect_clip(ctx->mapped_base,
                          ctx->width,
                          ctx->height,
                          inner.x,
                          inner.y + header_h - 1,
                          content_w,
                          1,
                          ui_rows_color(s->separator, UI_ROWS_DEFAULT_STRIPE_ODD),
                          header_clip);
    }

    const ui_rect_t rows_area = {inner.x, inner.y + header_h, content_w, inner.h - header_h};
    const ui_rect_t item_clip = ui_rect_intersect(clip, rows_area);
    const int32_t first = *r.scroll_y / row_h;
    for (int32_t i = first < 0 ? 0 : first; i < r.list->count; ++i) {
        const int32_t row_y = rows_area.y + (i * row_h) - *r.scroll_y;
        if (row_y >= rows_area.y + rows_area.h)
            break;
        const int32_t selected = (i == r.list->selected);
        if (!s->flat) {
            ui_fill_rect_clip(ctx->mapped_base,
                              ctx->width,
                              ctx->height,
                              inner.x,
                              row_y,
                              content_w,
                              row_h,
                              (i & 1) ? ui_rows_color(s->stripe_odd, UI_ROWS_DEFAULT_STRIPE_ODD)
                                      : ui_rows_color(s->stripe_even, UI_ROWS_DEFAULT_STRIPE_EVEN),
                              item_clip);
        }
        if (selected)
            ui_rows_highlight(ctx, s, inner.x, row_y, content_w, row_h, selected_bg, item_clip);
        else if (s->hover_bg && i == *r.hovered)
            ui_rows_highlight(ctx, s, inner.x, row_y, content_w, row_h, s->hover_bg, item_clip);

        const int32_t depth = r.depths ? r.depths[i] : 0;
        int32_t x = inner.x + UI_ROWS_TEXT_PAD + depth * UI_ROWS_INDENT;
        if (r.depths && !s->flat) {
            for (int32_t level = 0; level < depth; ++level) {
                ui_fill_rect_clip(ctx->mapped_base,
                                  ctx->width,
                                  ctx->height,
                                  inner.x + 10 + (level * UI_ROWS_INDENT),
                                  row_y + 3,
                                  1,
                                  row_h - 6,
                                  0xFF3B516Au,
                                  item_clip);
            }
        }
        if (s->icon_px > 0) {
            /* The icon array grows only in ui_list_row_icon (set_icon, set_badge); rows appended
             * since are past its capacity and have no icon. */
            const ui_row_icon_t* icon =
                (r.list->icons && i < r.list->icon_capacity) ? &r.list->icons[i] : NULL;
            /* A badge keeps its own colors on a selected row. */
            if (icon)
                (void)ui_draw_icon_badged(ctx,
                                          icon->icon,
                                          icon->badge,
                                          x,
                                          row_y + (row_h - s->icon_px) / 2,
                                          s->icon_px,
                                          selected ? selected_fg
                                                   : ui_rows_color(icon->color, icon_fg),
                                          item_clip);
            x += icon_w;
        }

        const char* text = r.list->items[i] ? r.list->items[i] : "";
        if (r.column_count <= 0) {
            ui_rows_draw_cell(ctx,
                              face,
                              text,
                              (int32_t)strlen(text),
                              x,
                              inner.x + content_w - x - UI_ROWS_TEXT_PAD,
                              row_y,
                              row_h,
                              0,
                              selected ? selected_fg : fg,
                              item_clip);
            continue;
        }
        /* One cell per column, split at '\t'; the first column also holds
         * the indent and the icon. */
        int32_t cx = inner.x + UI_ROWS_TEXT_PAD;
        const char* cell = text;
        for (int32_t col = 0; col < r.column_count; ++col) {
            const char* tab = strchr(cell, '\t');
            const int32_t len = tab ? (int32_t)(tab - cell) : (int32_t)strlen(cell);
            const int32_t start = (col == 0) ? x : cx;
            ui_rows_draw_cell(ctx,
                              face,
                              cell,
                              len,
                              start,
                              cx + widths[col] - start - UI_ROWS_TEXT_PAD,
                              row_y,
                              row_h,
                              r.columns[col].align_right,
                              selected ? selected_fg : (col == 0 ? fg : muted),
                              item_clip);
            cx += widths[col];
            if (!tab)
                break;
            cell = tab + 1;
        }
    }
    if (widths != widths_stack)
        free(widths);

    if (c->radius <= 0)
        ui_stroke_rect_clip(ctx->mapped_base,
                            ctx->width,
                            ctx->height,
                            draw_bounds,
                            c->border_px,
                            c->border_color,
                            clip);
    if (*r.scroll_max > 0 && inner.h > 8) {
        const int32_t track_x = inner.x + inner.w - scrollbar_w;
        if (!s->flat)
            ui_fill_rect_clip(ctx->mapped_base,
                              ctx->width,
                              ctx->height,
                              track_x - 1,
                              rows_area.y,
                              1,
                              rows_area.h,
                              0xFF31475Fu,
                              clip);
        ui_draw_v_scrollbar(ctx->mapped_base,
                            ctx->width,
                            ctx->height,
                            track_x,
                            rows_area.y,
                            scrollbar_w,
                            rows_area.h,
                            *r.scroll_y,
                            *r.scroll_max,
                            s->flat ? ui_rows_color(s->bg, UI_ROWS_DEFAULT_BG) : 0xFF0E1622u,
                            s->flat ? 0xFF3A4A5Eu : 0xFF8CB6D8u,
                            s->flat ? 0xFF3A4A5Eu : 0xFFD7ECFFu,
                            clip);
    }
}

#endif /* WASMOS_LIBUI_ROWS_H */
