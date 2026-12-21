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
 * Included by libui.h after libui_text.h; defined in
 * src/libui/src/libui_rows.c. */

/* Free every item string, the item array and the icon array of `l`, leaving it
 * empty. */
void ui_rows_free_list(ui_list_data_t* l);

/* Free a column array and its titles, leaving it empty. */
void ui_rows_free_columns(ui_list_column_t** columns, int32_t* count);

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
ui_row_style_t ui_row_style_modern(void);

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
int32_t ui_rows_ref(const ui_component_t* c, ui_rows_ref_t* out);

uint32_t ui_rows_color(uint32_t value, uint32_t fallback);

int32_t ui_rows_row_h(const ui_row_style_t* s);

/* Height of the column header: one row when the view has columns, else 0. */
int32_t ui_rows_header_h(const ui_rows_ref_t* r);

/* Row index at (x, y) in window coordinates, or -1 outside the component, on
 * the header, or past the last row. Scroll is applied; indentation, icons and
 * the scrollbar gutter do not affect the result. */
int32_t ui_rows_index_at(const ui_component_t* c, int32_t x, int32_t y);

/* Recompute the scroll range from the row count against the viewport below the
 * header, clamp the offset, and clamp the selection into [0, count) (so a
 * non-empty view always shows one, unless style.keep_unselected lets it stay
 * -1) and the hovered row to a valid row or -1. */
void ui_rows_layout(ui_component_t* c);

/* Move the hover of row view `c` to the row at (x, y), or to none (-1) when
 * `inside` is 0. Returns 1 when that changed what the view draws. A view whose
 * style has no hover_bg draws no hover and never changes. */
int32_t ui_rows_set_hover(ui_component_t* c, int32_t inside, int32_t x, int32_t y);

/* Scroll by `dy` pixels of thumb travel (a drag on the scrollbar track, which
 * spans the viewport below the header): converted to content pixels by
 * ui_scroll_drag_delta() and clamped into [0, scroll_max]. Returns 1 when the
 * offset moved. */
int32_t ui_rows_scroll_drag(ui_component_t* c, int32_t dy);

/* Width in pixels of each column for a content area `content_w` wide: a column
 * with width_px > 0 gets that, and the columns with width_px <= 0 share what is
 * left equally (at least 0). Writes column_count values to `out`. */
void ui_rows_column_widths(const ui_rows_ref_t* r, int32_t content_w, int32_t* out);

/* Draw `len` bytes of `text` in `face` as one cell inside [x, x + w) on a row
 * whose top is `row_y`, left- or right-aligned, clipped to the cell and to
 * `clip`. */
void ui_rows_draw_cell(ui_context_t* ctx, const ui_font_face_t* face, const char* text, int32_t len,
                       int32_t x, int32_t w, int32_t row_y, int32_t row_h, int32_t align_right,
                       uint32_t color, ui_rect_t clip);

/* The row highlight (selection or hover) behind row `row_y`: a rounded fill
 * inset from the content edges when the style has a radius, else the full
 * row. */
void ui_rows_highlight(ui_context_t* ctx, const ui_row_style_t* s, int32_t x, int32_t row_y,
                       int32_t w, int32_t row_h, uint32_t color, ui_rect_t clip);

/* Render op shared by LIST_VIEW and TREE_VIEW: the background, the header (list
 * columns), every row (stripes or flat, selection and hover highlight, tree
 * guides in the classic style, icon, cells), the component's own border, and a
 * scrollbar when the rows overflow. Rows outside the viewport are skipped, so
 * a long list fetches text only for what is visible. */
void ui_rows_render(ui_context_t* ctx, const ui_component_t* c, ui_rect_t draw_bounds,
                    ui_rect_t clip);

#endif /* WASMOS_LIBUI_ROWS_H */
