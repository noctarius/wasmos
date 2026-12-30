#include "wasmos/libui.h"

ui_component_ops_t ui_component_ops[UI_COMPONENT_SLIDER + 1];

wasmos_sys_event_loop_t* ui_ctx_loop(ui_context_t* ctx) {
    return ctx->app ? &ctx->app->loop : &ctx->loop;
}

/* The wake of the loop the window runs on: its app's, or its own. */
static ui_loop_wake_t* ui_ctx_wake(ui_context_t* ctx) {
    return ctx->app ? &ctx->app->wake : &ctx->wake;
}

/* Wake the window's loop within 20 ms, and no later than the app's own clock
 * would, while the window owes a frame it cannot present yet. The first window
 * of the loop to owe one keeps the app's poll_timeout_ms for the last one's
 * ui_loop_wake_done. */
static void ui_loop_wake_soon(ui_context_t* ctx) {
    wasmos_sys_event_loop_t* loop = ui_ctx_loop(ctx);
    ui_loop_wake_t* wake = ui_ctx_wake(ctx);
    if (!ctx->loop_woken) {
        ctx->loop_woken = 1;
        if (wake->owing++ == 0)
            wake->app_poll_timeout_ms = loop->poll_timeout_ms;
    }
    const int32_t app = wake->app_poll_timeout_ms;
    loop->poll_timeout_ms = (app > 0 && app < 20) ? app : 20;
}

/* The window owes no frame any more (it was sent, or the window ends); once no
 * window of the loop owes one, the loop's clock is the app's again. */
static void ui_loop_wake_done(ui_context_t* ctx) {
    if (!ctx->loop_woken)
        return;
    ctx->loop_woken = 0;
    ui_loop_wake_t* wake = ui_ctx_wake(ctx);
    if (--wake->owing == 0)
        ui_ctx_loop(ctx)->poll_timeout_ms = wake->app_poll_timeout_ms;
}

int ui_font_peer_gone(int32_t rc) {
    return rc == WASMOS_PEER_GONE || rc == WASMOS_NOENT ||
           rc == WASMOS_ERR_XFER_BUFFER_INVALID_CONTEXT;
}

void ui_peer_gone(ui_context_t* ctx) {
    ctx->peer_gone = 1;
    ctx->close_requested = 1;
}

int32_t ui_u16_lo(int32_t packed) {
    return (packed & 0xFFFF);
}

int32_t ui_u16_hi(int32_t packed) {
    return ((packed >> 16) & 0xFFFF);
}

int32_t ui_i16_lo(int32_t packed) {
    return (int16_t)(packed & 0xFFFF);
}

int32_t ui_i16_hi(int32_t packed) {
    return (int16_t)((packed >> 16) & 0xFFFF);
}

int32_t ui_ptr_evt_x(int32_t packed) {
    return (packed & 0xFFF);
}

int32_t ui_ptr_evt_y(int32_t packed) {
    return ((packed >> 12) & 0xFFF);
}

uint32_t ui_ptr_evt_buttons(int32_t packed) {
    return (uint32_t)((packed >> 24) & 0xFF);
}

int32_t ui_ptr_gesture_x(int32_t packed) {
    return (packed & 0xFFF);
}

int32_t ui_ptr_gesture_y(int32_t packed) {
    return ((packed >> 12) & 0xFFF);
}

uint32_t ui_ptr_gesture_button(int32_t packed) {
    return (uint32_t)((packed >> 24) & 0xF);
}

uint32_t ui_ptr_gesture_kind(int32_t packed) {
    return (uint32_t)((packed >> 28) & 0xF);
}

void ui_mark_dirty(ui_context_t* ctx) {
    if (ctx)
        ctx->dirty = 1;
}

int32_t ui_scroll_drag_delta(int32_t dy, int32_t viewport_h, int32_t scroll_max) {
    if (dy == 0 || viewport_h <= 8 || scroll_max <= 0)
        return 0;
    int32_t thumb_h = (viewport_h * viewport_h) / (viewport_h + scroll_max);
    if (thumb_h < 12)
        thumb_h = 12;
    if (thumb_h > viewport_h - 12)
        thumb_h = viewport_h - 12;
    if (thumb_h < 8)
        thumb_h = 8;
    if (thumb_h > viewport_h)
        thumb_h = viewport_h;
    const int32_t travel = viewport_h - thumb_h;
    if (travel <= 0)
        return dy;
    int32_t delta = (dy * scroll_max) / travel;
    if (delta == 0)
        delta = (dy > 0) ? 1 : -1;
    return delta;
}

void ui_fill_rect(uint8_t* base, int32_t bw, int32_t bh, int32_t x, int32_t y, int32_t w, int32_t h,
                  uint32_t color) {
    if (!base || bw <= 0 || bh <= 0 || w <= 0 || h <= 0)
        return;
    int32_t x0 = x < 0 ? 0 : x;
    int32_t y0 = y < 0 ? 0 : y;
    int32_t x1 = x + w;
    int32_t y1 = y + h;
    if (x1 > bw)
        x1 = bw;
    if (y1 > bh)
        y1 = bh;
    if (x0 >= x1 || y0 >= y1)
        return;
    const int32_t stride_px = bw;
    for (int32_t yy = y0; yy < y1; ++yy) {
        uint32_t* row = (uint32_t*)(void*)(base + (yy * stride_px * 4));
        for (int32_t xx = x0; xx < x1; ++xx) {
            row[xx] = color;
        }
    }
}

ui_rect_t ui_rect_intersect(ui_rect_t a, ui_rect_t b) {
    ui_rect_t r;
    const int32_t x0 = (a.x > b.x) ? a.x : b.x;
    const int32_t y0 = (a.y > b.y) ? a.y : b.y;
    const int32_t x1a = a.x + a.w;
    const int32_t y1a = a.y + a.h;
    const int32_t x1b = b.x + b.w;
    const int32_t y1b = b.y + b.h;
    const int32_t x1 = (x1a < x1b) ? x1a : x1b;
    const int32_t y1 = (y1a < y1b) ? y1a : y1b;
    r.x = x0;
    r.y = y0;
    r.w = x1 - x0;
    r.h = y1 - y0;
    if (r.w < 0)
        r.w = 0;
    if (r.h < 0)
        r.h = 0;
    return r;
}

void ui_fill_rect_clip(uint8_t* base, int32_t bw, int32_t bh, int32_t x, int32_t y, int32_t w,
                       int32_t h, uint32_t color, ui_rect_t clip) {
    ui_rect_t r = {x, y, w, h};
    ui_rect_t i = ui_rect_intersect(r, clip);
    if (i.w <= 0 || i.h <= 0)
        return;
    ui_fill_rect(base, bw, bh, i.x, i.y, i.w, i.h, color);
}

void ui_stroke_rect_clip(uint8_t* base, int32_t bw, int32_t bh, ui_rect_t r, int32_t border_px,
                         uint32_t color, ui_rect_t clip) {
    if (border_px <= 0)
        return;
    ui_fill_rect_clip(base, bw, bh, r.x, r.y, r.w, border_px, color, clip);
    ui_fill_rect_clip(base, bw, bh, r.x, r.y + r.h - border_px, r.w, border_px, color, clip);
    ui_fill_rect_clip(base, bw, bh, r.x, r.y, border_px, r.h, color, clip);
    ui_fill_rect_clip(base, bw, bh, r.x + r.w - border_px, r.y, border_px, r.h, color, clip);
}

void ui_draw_v_scrollbar(uint8_t* base, int32_t bw, int32_t bh, int32_t x, int32_t y, int32_t w,
                         int32_t h, int32_t scroll_y, int32_t scroll_max, uint32_t track_color,
                         uint32_t thumb_color, uint32_t thumb_border_color, ui_rect_t clip) {
    if (!base || w <= 2 || h <= 8 || scroll_max <= 0)
        return;
    ui_fill_rect_clip(base, bw, bh, x, y, w, h, track_color, clip);

    int32_t thumb_h = (h * h) / (h + scroll_max);
    if (thumb_h < 12)
        thumb_h = 12;
    if (thumb_h > h - 12)
        thumb_h = h - 12;
    if (thumb_h < 8)
        thumb_h = 8;
    if (thumb_h > h)
        thumb_h = h;

    const int32_t travel = h - thumb_h;
    const int32_t thumb_y = y + ((travel > 0) ? ((travel * scroll_y) / scroll_max) : 0);
    ui_fill_rect_clip(base, bw, bh, x + 1, thumb_y, w - 2, thumb_h, thumb_color, clip);
    ui_stroke_rect_clip(
        base, bw, bh, (ui_rect_t){x + 1, thumb_y, w - 2, thumb_h}, 1, thumb_border_color, clip);
}

uint32_t ui_blend_u8(uint32_t dst, uint32_t src, uint8_t alpha) {
    const uint32_t a = (uint32_t)alpha;
    const uint32_t inv = 255u - a;
    const uint32_t dr = (dst >> 16) & 0xFFu;
    const uint32_t dg = (dst >> 8) & 0xFFu;
    const uint32_t db = dst & 0xFFu;
    const uint32_t sr = (src >> 16) & 0xFFu;
    const uint32_t sg = (src >> 8) & 0xFFu;
    const uint32_t sb = src & 0xFFu;
    const uint32_t r = (sr * a + dr * inv) / 255u;
    const uint32_t g = (sg * a + dg * inv) / 255u;
    const uint32_t b = (sb * a + db * inv) / 255u;
    return 0xFF000000u | (r << 16) | (g << 8) | b;
}

void ui_fill_round_rect_clip(uint8_t* base, int32_t bw, int32_t bh, int32_t x, int32_t y, int32_t w,
                             int32_t h, int32_t radius, uint32_t color, ui_rect_t clip) {
    if (!base || w <= 0 || h <= 0)
        return;
    int32_t r = radius;
    if (r > w / 2)
        r = w / 2;
    if (r > h / 2)
        r = h / 2;
    if (r <= 0) {
        ui_fill_rect_clip(base, bw, bh, x, y, w, h, color, clip);
        return;
    }
    /* The body: a cross of the full-height middle and the two side bands
     * between the corners. */
    ui_fill_rect_clip(base, bw, bh, x + r, y, w - 2 * r, h, color, clip);
    ui_fill_rect_clip(base, bw, bh, x, y + r, r, h - 2 * r, color, clip);
    ui_fill_rect_clip(base, bw, bh, x + w - r, y + r, r, h - 2 * r, color, clip);
    const ui_rect_t area = ui_rect_intersect(clip, (ui_rect_t){0, 0, bw, bh});
    /* Corner pixels. Within the top-left corner box [0, r) x [0, r) the arc's
     * centre is (r, r); positions are in eighths of a pixel so that every
     * sample centre ((4 * c + s) * 2 + 1) / 8 is an integer. The other three
     * corners are its mirror images. */
    const int32_t r8 = r * 8;
    for (int32_t cy = 0; cy < r; ++cy) {
        for (int32_t cx = 0; cx < r; ++cx) {
            int32_t inside = 0;
            for (int32_t sy = 0; sy < 4; ++sy) {
                for (int32_t sx = 0; sx < 4; ++sx) {
                    const int32_t dx = r8 - ((cx * 4 + sx) * 2 + 1);
                    const int32_t dy = r8 - ((cy * 4 + sy) * 2 + 1);
                    if (dx * dx + dy * dy <= r8 * r8)
                        inside++;
                }
            }
            if (inside == 0)
                continue;
            const uint8_t a = (uint8_t)(inside >= 16 ? 255 : inside * 16);
            const int32_t px[4] = {x + cx, x + w - 1 - cx, x + cx, x + w - 1 - cx};
            const int32_t py[4] = {y + cy, y + cy, y + h - 1 - cy, y + h - 1 - cy};
            for (int32_t k = 0; k < 4; ++k) {
                if (px[k] < area.x || py[k] < area.y || px[k] >= area.x + area.w ||
                    py[k] >= area.y + area.h)
                    continue;
                uint32_t* p =
                    (uint32_t*)(void*)(base + ((size_t)py[k] * (size_t)bw + (size_t)px[k]) * 4u);
                *p = (a == 255) ? color : ui_blend_u8(*p, color, a);
            }
        }
    }
}

uint32_t ui_key_char(uint32_t key) {
    return key & 0x00FFFFFFu;
}

uint32_t ui_key_scancode(uint32_t key) {
    return key >> 24;
}

uint32_t ui_key_pack(uint32_t code_point, uint32_t scancode) {
    /* A value above U+10FFFF is no character. */
    const uint32_t cp = code_point <= 0x10FFFFu ? code_point : 0u;
    return cp | ((scancode & 0xFFu) << 24);
}

int32_t ui_utf8_encode(uint32_t cp, uint8_t out[4]) {
    if (!out)
        return 0;
    if (cp <= 0x7Fu) {
        out[0] = (uint8_t)cp;
        return 1;
    }
    if (cp <= 0x7FFu) {
        out[0] = (uint8_t)(0xC0u | (cp >> 6));
        out[1] = (uint8_t)(0x80u | (cp & 0x3Fu));
        return 2;
    }
    if (cp >= 0xD800u && cp <= 0xDFFFu)
        return 0;
    if (cp <= 0xFFFFu) {
        out[0] = (uint8_t)(0xE0u | (cp >> 12));
        out[1] = (uint8_t)(0x80u | ((cp >> 6) & 0x3Fu));
        out[2] = (uint8_t)(0x80u | (cp & 0x3Fu));
        return 3;
    }
    if (cp <= 0x10FFFFu) {
        out[0] = (uint8_t)(0xF0u | (cp >> 18));
        out[1] = (uint8_t)(0x80u | ((cp >> 12) & 0x3Fu));
        out[2] = (uint8_t)(0x80u | ((cp >> 6) & 0x3Fu));
        out[3] = (uint8_t)(0x80u | (cp & 0x3Fu));
        return 4;
    }
    return 0;
}

int32_t ui_utf8_prev_boundary(const char* s, int32_t len) {
    if (!s || len <= 0)
        return 0;
    int32_t i = len - 1;
    while (i > 0) {
        const uint8_t b = (uint8_t)s[i];
        if ((b & 0xC0u) != 0x80u)
            break;
        i -= 1;
    }
    return i;
}

int32_t ui_font_ensure_buffer(int32_t font_endpoint, int32_t* buffer_id, int32_t* borrow_id,
                              uint8_t** mapped_ptr, int32_t* cap, int32_t need_bytes,
                              int32_t grant_flags) {
    if (!buffer_id || !borrow_id || !mapped_ptr || !cap || need_bytes <= 0)
        return -1;
    if (*buffer_id > 0 && *mapped_ptr && *cap >= need_bytes)
        return 0;
    const int32_t pages = (need_bytes + (UI_PAGE_SIZE - 1)) / UI_PAGE_SIZE;
    const int32_t bytes = pages * UI_PAGE_SIZE;
    const int32_t new_id = wasmos_xfer_buffer_acquire(bytes);
    if (new_id <= 0)
        return -1;
    const int32_t new_borrow = wasmos_xfer_buffer_borrow(font_endpoint, new_id, grant_flags);
    if (new_borrow <= 0) {
        (void)wasmos_xfer_buffer_release(new_id);
        return new_borrow < 0 ? new_borrow : -1;
    }
    const int32_t mapped = wasmos_xfer_buffer_map(new_id);
    if (mapped < 0) {
        (void)wasmos_xfer_buffer_release(new_id);
        return -1;
    }
    /* Growing replaces the buffer, so the old one is released here rather than
     * leaked; the release cascade-revokes its borrow, which is why no explicit
     * unborrow is needed. */
    if (*buffer_id > 0) {
        (void)wasmos_xfer_buffer_unmap(*buffer_id);
        (void)wasmos_xfer_buffer_release(*buffer_id);
    }
    *buffer_id = new_id;
    *borrow_id = new_borrow;
    *mapped_ptr = ptr_cast(uint8_t, (uint32_t)mapped);
    *cap = bytes;
    return 0;
}

void ui_fill_component_bg(ui_context_t* ctx, const ui_component_t* c, ui_rect_t r, uint32_t bg,
                          ui_rect_t clip) {
    if (c->radius <= 0) {
        ui_fill_rect_clip(ctx->mapped_base, ctx->width, ctx->height, r.x, r.y, r.w, r.h, bg, clip);
        return;
    }
    int32_t b = c->border_px > 0 ? c->border_px : 0;
    if (b > 0)
        ui_fill_round_rect_clip(ctx->mapped_base,
                                ctx->width,
                                ctx->height,
                                r.x,
                                r.y,
                                r.w,
                                r.h,
                                c->radius,
                                c->border_color,
                                clip);
    ui_fill_round_rect_clip(ctx->mapped_base,
                            ctx->width,
                            ctx->height,
                            r.x + b,
                            r.y + b,
                            r.w - 2 * b,
                            r.h - 2 * b,
                            c->radius > b ? c->radius - b : 0,
                            bg,
                            clip);
}

ui_component_t* ui_component_by_id(ui_context_t* ctx, int32_t id) {
    if (!ctx || id <= 0)
        return 0;
    for (int32_t i = 0; i < ctx->component_count; ++i) {
        if (ctx->components[i].in_use && ctx->components[i].id == id)
            return &ctx->components[i];
    }
    return 0;
}

int32_t ui_component_set_text_owned(ui_component_t* c, const char* text) {
    if (!c)
        return -1;
    if (!text)
        text = "";
    const int32_t need = (int32_t)strlen(text) + 1;
    if (need <= 0)
        return -1;

    /* Valid only for the text-bearing types, which all place ui_text_data_t at
     * offset 0 of their pre-allocated component_data: LABEL, BUTTON, TEXT_INPUT,
     * CHECKBOX, DROPDOWN, MENU_ITEM.
     * FIXME: no type check happens here, so setting text on a LIST_VIEW,
     * TREE_VIEW, SCROLL_VIEW or MENU_BAR reinterprets that component's data as
     * a string record and corrupts it. */
    ui_text_data_t* td = (ui_text_data_t*)c->component_data;
    if (!td)
        return -1;

    if (td->text_cap < need) {
        int32_t new_cap = td->text_cap > 0 ? td->text_cap : UI_TEXT_INITIAL_CAP;
        while (new_cap < need)
            new_cap *= 2;
        char* new_text = (char*)malloc((size_t)new_cap);
        if (!new_text)
            return -1;
        if (td->text)
            memcpy(new_text, td->text, (size_t)td->text_len + 1);
        if (td->text)
            free(td->text);
        td->text = new_text;
        td->text_cap = new_cap;
    }
    memcpy(td->text, text, (size_t)need);
    td->text_len = need - 1;
    return 0;
}

int32_t ui_components_reserve(ui_context_t* ctx, int32_t target) {
    if (!ctx || target <= ctx->component_capacity)
        return 0;
    int32_t cap = ctx->component_capacity > 0 ? ctx->component_capacity : UI_COMPONENTS_INITIAL_CAP;
    while (cap < target)
        cap *= 2;
    ui_component_t* new_arr = (ui_component_t*)malloc((size_t)cap * sizeof(ui_component_t));
    if (!new_arr)
        return -1;
    if (ctx->components && ctx->component_count > 0) {
        memcpy(new_arr, ctx->components, (size_t)ctx->component_count * sizeof(ui_component_t));
        free(ctx->components);
    }
    ctx->components = new_arr;
    ctx->component_capacity = cap;
    return 0;
}

int32_t ui_component_alloc(ui_context_t* ctx, ui_component_type_t type) {
    if (!ctx)
        return -1;
    int32_t slot = 0;
    while (slot < ctx->component_count && ctx->components[slot].in_use)
        ++slot;
    const int32_t appended = slot == ctx->component_count;
    if (appended && ui_components_reserve(ctx, ctx->component_count + 1) != 0)
        return -1;
    ui_component_t* c = &ctx->components[slot];
    memset(c, 0, sizeof(*c));
    c->in_use = 1;
    c->id = ctx->next_component_id++;
    c->type = type;
    c->preferred_h = 24;
    c->bg_color = 0xFF2B3440u;
    c->fg_color = 0xFFFFFFFFu;
    c->border_color = 0xFF536271u;
    c->border_px = 1;
    c->padding_px = 6;
    c->gap_px = 6;

#define UI_ALLOC_DATA(T)                                                                           \
    do {                                                                                           \
        T* _d = (T*)malloc(sizeof(T));                                                             \
        if (!_d) {                                                                                 \
            c->in_use = 0;                                                                         \
            return -1;                                                                             \
        }                                                                                          \
        memset(_d, 0, sizeof(T));                                                                  \
        c->component_data = _d;                                                                    \
    } while (0)

    switch (type) {
    case UI_COMPONENT_LABEL:
    case UI_COMPONENT_TEXT_INPUT:
        UI_ALLOC_DATA(ui_text_data_t);
        break;
    case UI_COMPONENT_BUTTON:
        UI_ALLOC_DATA(ui_button_data_t);
        break;
    case UI_COMPONENT_BREADCRUMB:
        UI_ALLOC_DATA(ui_breadcrumb_data_t);
        ((ui_breadcrumb_data_t*)c->component_data)->hovered_level = -1;
        c->clickable = 1;
        break;
    case UI_COMPONENT_CHECKBOX:
        UI_ALLOC_DATA(ui_checkbox_data_t);
        break;
    case UI_COMPONENT_CANVAS:
        /* The application draws all of it, edge to edge. */
        UI_ALLOC_DATA(ui_canvas_data_t);
        c->border_px = 0;
        c->padding_px = 0;
        c->gap_px = 0;
        break;
    case UI_COMPONENT_SLIDER:
        UI_ALLOC_DATA(ui_slider_data_t);
        c->border_px = 0;
        c->padding_px = 0;
        c->gap_px = 0;
        break;
    case UI_COMPONENT_SCROLL_VIEW:
        UI_ALLOC_DATA(ui_scroll_view_data_t);
        break;
    case UI_COMPONENT_LIST_VIEW:
        UI_ALLOC_DATA(ui_list_view_data_t);
        ((ui_list_view_data_t*)c->component_data)->list.selected = -1;
        ((ui_list_view_data_t*)c->component_data)->hovered = -1;
        break;
    case UI_COMPONENT_TREE_VIEW:
        UI_ALLOC_DATA(ui_tree_view_data_t);
        ((ui_tree_view_data_t*)c->component_data)->list.selected = -1;
        ((ui_tree_view_data_t*)c->component_data)->hovered = -1;
        break;
    case UI_COMPONENT_DROPDOWN:
        UI_ALLOC_DATA(ui_dropdown_data_t);
        ((ui_dropdown_data_t*)c->component_data)->list.selected = -1;
        break;
    case UI_COMPONENT_MENU_ITEM:
        UI_ALLOC_DATA(ui_menu_item_data_t);
        ((ui_menu_item_data_t*)c->component_data)->hovered_child_id = 0;
        break;
    case UI_COMPONENT_MENU_BAR:
        UI_ALLOC_DATA(ui_menu_bar_data_t);
        break;
    default:
        break; /* PANEL needs no per-instance data */
    }
#undef UI_ALLOC_DATA

    if (appended)
        ctx->component_count++;
    return c->id;
}

int32_t ui_component_append_child(ui_context_t* ctx, int32_t parent_id, int32_t child_id) {
    ui_component_t* parent = ui_component_by_id(ctx, parent_id);
    ui_component_t* child = ui_component_by_id(ctx, child_id);
    if (!parent || !child || parent_id == child_id)
        return -1;
    child->parent_id = parent_id;
    child->next_sibling_id = 0;
    if (parent->first_child_id == 0) {
        parent->first_child_id = child_id;
        return 0;
    }
    int32_t cur_id = parent->first_child_id;
    while (cur_id > 0) {
        ui_component_t* cur = ui_component_by_id(ctx, cur_id);
        if (!cur)
            return -1;
        if (cur->next_sibling_id == 0) {
            cur->next_sibling_id = child_id;
            return 0;
        }
        cur_id = cur->next_sibling_id;
    }
    return -1;
}

int32_t ui_component_create_panel(ui_context_t* ctx) {
    return ui_component_alloc(ctx, UI_COMPONENT_PANEL);
}

int32_t ui_component_create_row(ui_context_t* ctx) {
    return ui_component_alloc(ctx, UI_COMPONENT_ROW);
}

int32_t ui_component_create_label(ui_context_t* ctx) {
    return ui_component_alloc(ctx, UI_COMPONENT_LABEL);
}

int32_t ui_component_create_button(ui_context_t* ctx) {
    return ui_component_alloc(ctx, UI_COMPONENT_BUTTON);
}

int32_t ui_component_create_checkbox(ui_context_t* ctx) {
    return ui_component_alloc(ctx, UI_COMPONENT_CHECKBOX);
}

int32_t ui_component_create_text_input(ui_context_t* ctx) {
    return ui_component_alloc(ctx, UI_COMPONENT_TEXT_INPUT);
}

int32_t ui_component_create_scroll_view(ui_context_t* ctx) {
    return ui_component_alloc(ctx, UI_COMPONENT_SCROLL_VIEW);
}

int32_t ui_component_create_list_view(ui_context_t* ctx) {
    return ui_component_alloc(ctx, UI_COMPONENT_LIST_VIEW);
}

int32_t ui_component_create_tree_view(ui_context_t* ctx) {
    return ui_component_alloc(ctx, UI_COMPONENT_TREE_VIEW);
}

int32_t ui_component_create_dropdown(ui_context_t* ctx) {
    return ui_component_alloc(ctx, UI_COMPONENT_DROPDOWN);
}

int32_t ui_component_create_menu_bar(ui_context_t* ctx) {
    return ui_component_alloc(ctx, UI_COMPONENT_MENU_BAR);
}

int32_t ui_component_create_breadcrumb(ui_context_t* ctx) {
    return ui_component_alloc(ctx, UI_COMPONENT_BREADCRUMB);
}

int32_t ui_component_create_menu_item(ui_context_t* ctx) {
    return ui_component_alloc(ctx, UI_COMPONENT_MENU_ITEM);
}

int32_t ui_component_create_canvas(ui_context_t* ctx) {
    return ui_component_alloc(ctx, UI_COMPONENT_CANVAS);
}

int32_t ui_component_create_slider(ui_context_t* ctx) {
    return ui_component_alloc(ctx, UI_COMPONENT_SLIDER);
}

void ui_component_set_text(ui_context_t* ctx, int32_t id, const char* text) {
    ui_component_t* c = ui_component_by_id(ctx, id);
    if (!c)
        return;
    (void)ui_component_set_text_owned(c, text ? text : "");
}

int32_t ui_component_set_font(ui_context_t* ctx, int32_t id, int32_t font_id, int32_t font_px) {
    ui_component_t* c = ui_component_by_id(ctx, id);
    if (!c || font_id < 0 || font_px < 0)
        return -1;
    c->font_id = font_id;
    c->font_px = font_px;
    return 0;
}

const ui_font_face_t* ui_component_face(ui_context_t* ctx, const ui_component_t* c) {
    int32_t font_id = 0;
    int32_t font_px = 0;
    /* ui_component_append_child refuses only a self-append, so a misused tree
     * can hold a cycle: the walk stops after as many steps as there are
     * components. */
    for (int32_t depth = 0; c && depth < ctx->component_count && (!font_id || !font_px); ++depth) {
        if (!font_id)
            font_id = c->font_id;
        if (!font_px)
            font_px = c->font_px;
        c = c->parent_id > 0 ? ui_component_by_id(ctx, c->parent_id) : NULL;
    }
    if (!font_id)
        font_id = FONT_ID_ROBOTO;
    if (!font_px)
        font_px = ctx->font_px;
    if (font_id == FONT_ID_ROBOTO && font_px == ctx->font_px)
        return NULL;
    return ui_font_face(ctx, font_id, font_px);
}

int32_t ui_menu_item_add_item(ui_context_t* ctx, int32_t parent_id, const char* text) {
    const int32_t child_id = ui_component_create_menu_item(ctx);
    if (child_id < 0)
        return -1;
    ui_component_set_text(ctx, child_id, text ? text : "");
    ui_component_append_child(ctx, parent_id, child_id);
    return child_id;
}

void ui_menu_item_set_icon(ui_context_t* ctx, int32_t id, uint32_t icon) {
    ui_component_t* c = ui_component_by_id(ctx, id);
    if (!c || c->type != UI_COMPONENT_MENU_ITEM || !c->component_data)
        return;
    ((ui_menu_item_data_t*)c->component_data)->icon = icon;
    ui_mark_dirty(ctx);
}

void ui_menu_item_set_badge(ui_context_t* ctx, int32_t id, uint32_t badge) {
    ui_component_t* c = ui_component_by_id(ctx, id);
    if (!ui_badge_valid(badge) || !c || c->type != UI_COMPONENT_MENU_ITEM || !c->component_data)
        return;
    ((ui_menu_item_data_t*)c->component_data)->badge = badge;
    ui_mark_dirty(ctx);
}

void ui_component_set_button_action(ui_context_t* ctx, int32_t id, ui_button_click_cb_t cb,
                                    void* user) {
    ui_component_t* c = ui_component_by_id(ctx, id);
    if (!c)
        return;
    c->clickable = 1;
    c->on_click = cb;
    c->on_click_user = user;
}

void ui_component_set_list_view_activate_action(ui_context_t* ctx, int32_t id,
                                                ui_list_view_item_cb_t cb, void* user) {
    ui_component_t* c = ui_component_by_id(ctx, id);
    if (!c || !c->component_data)
        return;
    if (c->type == UI_COMPONENT_LIST_VIEW) {
        ((ui_list_view_data_t*)c->component_data)->on_activate = cb;
        ((ui_list_view_data_t*)c->component_data)->on_activate_user = user;
    } else if (c->type == UI_COMPONENT_TREE_VIEW) {
        ((ui_tree_view_data_t*)c->component_data)->on_activate = cb;
        ((ui_tree_view_data_t*)c->component_data)->on_activate_user = user;
    }
}

void ui_component_set_list_view_select_action(ui_context_t* ctx, int32_t id,
                                              ui_list_view_item_cb_t cb, void* user) {
    ui_component_t* c = ui_component_by_id(ctx, id);
    if (!c || !c->component_data)
        return;
    if (c->type == UI_COMPONENT_LIST_VIEW) {
        ((ui_list_view_data_t*)c->component_data)->on_select = cb;
        ((ui_list_view_data_t*)c->component_data)->on_select_user = user;
    } else if (c->type == UI_COMPONENT_TREE_VIEW) {
        ((ui_tree_view_data_t*)c->component_data)->on_select = cb;
        ((ui_tree_view_data_t*)c->component_data)->on_select_user = user;
    }
}

int32_t ui_component_set_breadcrumb_action(ui_context_t* ctx, int32_t id, ui_breadcrumb_cb_t cb,
                                           void* user, uint32_t root_icon, uint32_t muted_fg,
                                           uint32_t hover_bg) {
    ui_component_t* c = ui_component_by_id(ctx, id);
    if (!c || c->type != UI_COMPONENT_BREADCRUMB || !c->component_data)
        return -1;
    ui_breadcrumb_data_t* d = (ui_breadcrumb_data_t*)c->component_data;
    d->on_segment = cb;
    d->on_segment_user = user;
    d->root_icon = root_icon;
    d->muted_fg = muted_fg;
    d->hover_bg = hover_bg;
    ui_mark_dirty(ctx);
    return 0;
}

void ui_component_set_list_view_secondary_click_action(ui_context_t* ctx, int32_t id,
                                                       ui_list_view_item_cb_t cb, void* user) {
    ui_component_t* c = ui_component_by_id(ctx, id);
    if (!c || !c->component_data)
        return;
    if (c->type == UI_COMPONENT_LIST_VIEW) {
        ((ui_list_view_data_t*)c->component_data)->on_secondary_click = cb;
        ((ui_list_view_data_t*)c->component_data)->on_secondary_click_user = user;
    } else if (c->type == UI_COMPONENT_TREE_VIEW) {
        ((ui_tree_view_data_t*)c->component_data)->on_secondary_click = cb;
        ((ui_tree_view_data_t*)c->component_data)->on_secondary_click_user = user;
    }
}

void ui_component_set_checked(ui_context_t* ctx, int32_t id, int32_t checked) {
    ui_component_t* c = ui_component_by_id(ctx, id);
    if (!c || c->type != UI_COMPONENT_CHECKBOX || !c->component_data)
        return;
    ((ui_checkbox_data_t*)c->component_data)->checked = checked ? 1 : 0;
}

int32_t ui_component_get_checked(const ui_component_t* c) {
    if (!c || c->type != UI_COMPONENT_CHECKBOX || !c->component_data)
        return 0;
    return ((ui_checkbox_data_t*)c->component_data)->checked;
}

int32_t ui_component_list_append(ui_context_t* ctx, int32_t id, const char* item) {
    ui_component_t* c = ui_component_by_id(ctx, id);
    if (!c || !item || !c->component_data)
        return -1;

    /* MENU_ITEM has no flat list: the entry becomes a child component, and the
     * return value is that child's component id rather than a list index.
     * Callers that need a callback set the child's on_click after this call. */
    if (c->type == UI_COMPONENT_MENU_ITEM) {
        const int32_t child_id = ui_component_alloc(ctx, UI_COMPONENT_MENU_ITEM);
        if (child_id < 0)
            return -1;
        ui_component_set_text(ctx, child_id, item);
        ui_component_append_child(ctx, id, child_id);
        return child_id;
    }

    ui_list_data_t* ld;
    if (c->type == UI_COMPONENT_LIST_VIEW) {
        ld = &((ui_list_view_data_t*)c->component_data)->list;
    } else if (c->type == UI_COMPONENT_TREE_VIEW) {
        ld = &((ui_tree_view_data_t*)c->component_data)->list;
    } else if (c->type == UI_COMPONENT_DROPDOWN) {
        ld = &((ui_dropdown_data_t*)c->component_data)->list;
    } else {
        return -1;
    }

    if (ld->count >= ld->capacity) {
        int32_t cap = ld->capacity > 0 ? ld->capacity : UI_LIST_INITIAL_CAP;
        while (cap <= ld->count)
            cap *= 2;
        char** new_items = (char**)malloc((size_t)cap * sizeof(char*));
        if (!new_items)
            return -1;
        for (int32_t i = 0; i < cap; ++i)
            new_items[i] = 0;
        if (ld->items && ld->count > 0) {
            memcpy(new_items, ld->items, (size_t)ld->count * sizeof(char*));
            free(ld->items);
        }
        ld->items = new_items;
        ld->capacity = cap;
    }
    const size_t len = strlen(item) + 1;
    char* copy = (char*)malloc(len);
    if (!copy)
        return -1;
    memcpy(copy, item, len);
    ld->items[ld->count] = copy;
    ld->count += 1;
    return ld->count - 1;
}

int32_t ui_component_list_set_item(ui_context_t* ctx, int32_t id, int32_t index, const char* item) {
    ui_component_t* c = ui_component_by_id(ctx, id);
    if (!c || !item || !c->component_data)
        return -1;
    ui_list_data_t* ld;
    if (c->type == UI_COMPONENT_LIST_VIEW)
        ld = &((ui_list_view_data_t*)c->component_data)->list;
    else if (c->type == UI_COMPONENT_TREE_VIEW)
        ld = &((ui_tree_view_data_t*)c->component_data)->list;
    else if (c->type == UI_COMPONENT_DROPDOWN)
        ld = &((ui_dropdown_data_t*)c->component_data)->list;
    else
        return -1;
    if (index < 0 || index >= ld->count)
        return -1;
    const size_t len = strlen(item) + 1;
    char* copy = (char*)malloc(len);
    if (!copy)
        return -1;
    memcpy(copy, item, len);
    free(ld->items[index]);
    ld->items[index] = copy;
    ui_mark_dirty(ctx);
    return 0;
}

int32_t ui_component_tree_append(ui_context_t* ctx, int32_t id, const char* item, int32_t depth) {
    ui_component_t* c = ui_component_by_id(ctx, id);
    ui_tree_view_data_t* td;
    int32_t idx;
    int32_t cap;
    int32_t* new_depths;

    if (!c || c->type != UI_COMPONENT_TREE_VIEW || !c->component_data)
        return -1;
    td = (ui_tree_view_data_t*)c->component_data;
    idx = ui_component_list_append(ctx, id, item);
    if (idx < 0)
        return -1;

    if (td->list.capacity <= 0)
        return -1;
    if (!td->depths || td->depth_capacity < td->list.capacity) {
        cap = td->list.capacity;
        new_depths = (int32_t*)malloc((size_t)cap * sizeof(int32_t));
        if (!new_depths)
            return -1;
        for (int32_t i = 0; i < cap; ++i)
            new_depths[i] = 0;
        if (td->depths && td->depth_capacity > 0) {
            memcpy(new_depths, td->depths, (size_t)td->depth_capacity * sizeof(int32_t));
            free(td->depths);
        }
        td->depths = new_depths;
        td->depth_capacity = cap;
    }
    td->depths[idx] = depth > 0 ? depth : 0;
    return idx;
}

int32_t ui_component_list_select(ui_context_t* ctx, int32_t id, int32_t index) {
    ui_component_t* c = ui_component_by_id(ctx, id);
    ui_rows_ref_t r;
    if (!c || ui_rows_ref(c, &r) != 0 || index < -1 || index >= r.list->count)
        return -1;
    r.list->selected = index;
    if (index >= 0) {
        const int32_t row_h = ui_rows_row_h(r.style);
        const int32_t viewport_h = c->bounds.h - (c->padding_px * 2) - ui_rows_header_h(&r);
        const int32_t top = index * row_h;
        if (top < *r.scroll_y)
            *r.scroll_y = top;
        else if (viewport_h > 0 && top + row_h > *r.scroll_y + viewport_h)
            *r.scroll_y = top + row_h - viewport_h;
    }
    ui_mark_dirty(ctx);
    return 0;
}

void ui_component_collection_clear(ui_context_t* ctx, int32_t id) {
    ui_component_t* c = ui_component_by_id(ctx, id);
    ui_list_data_t* ld = NULL;
    int32_t* scroll_y = NULL;
    int32_t* scroll_max = NULL;

    if (!c || !c->component_data)
        return;
    if (c->type == UI_COMPONENT_LIST_VIEW) {
        ui_list_view_data_t* d = (ui_list_view_data_t*)c->component_data;
        ld = &d->list;
        scroll_y = &d->scroll_y;
        scroll_max = &d->scroll_max;
    } else if (c->type == UI_COMPONENT_TREE_VIEW) {
        ui_tree_view_data_t* d = (ui_tree_view_data_t*)c->component_data;
        ld = &d->list;
        scroll_y = &d->scroll_y;
        scroll_max = &d->scroll_max;
    } else if (c->type == UI_COMPONENT_DROPDOWN) {
        ld = &((ui_dropdown_data_t*)c->component_data)->list;
    } else {
        return;
    }

    for (int32_t i = 0; i < ld->count; ++i) {
        if (ld->items && ld->items[i]) {
            free(ld->items[i]);
            ld->items[i] = NULL;
        }
    }
    ld->count = 0;
    ld->selected = -1;
    if (c->type == UI_COMPONENT_LIST_VIEW)
        ((ui_list_view_data_t*)c->component_data)->hovered = -1;
    else if (c->type == UI_COMPONENT_TREE_VIEW)
        ((ui_tree_view_data_t*)c->component_data)->hovered = -1;
    if (ld->icons)
        memset(ld->icons, 0, (size_t)ld->icon_capacity * sizeof(ui_row_icon_t));
    if (scroll_y)
        *scroll_y = 0;
    if (scroll_max)
        *scroll_max = 0;
}

int32_t ui_component_set_button_icon(ui_context_t* ctx, int32_t id, uint32_t icon, int32_t icon_px,
                                     uint32_t hover_bg) {
    ui_component_t* c = ui_component_by_id(ctx, id);
    if (!c || c->type != UI_COMPONENT_BUTTON || !c->component_data)
        return -1;
    ui_button_data_t* d = (ui_button_data_t*)c->component_data;
    d->icon = icon;
    d->icon_px = icon_px > 0 ? icon_px : 16;
    d->hover_bg = hover_bg;
    ui_mark_dirty(ctx);
    return 0;
}

int32_t ui_component_set_row_style(ui_context_t* ctx, int32_t id, const ui_row_style_t* style) {
    ui_component_t* c = ui_component_by_id(ctx, id);
    if (!c || !c->component_data || !style)
        return -1;
    if (c->type == UI_COMPONENT_LIST_VIEW) {
        ui_list_view_data_t* d = (ui_list_view_data_t*)c->component_data;
        d->style = *style;
        d->hovered = -1;
    } else if (c->type == UI_COMPONENT_TREE_VIEW) {
        ui_tree_view_data_t* d = (ui_tree_view_data_t*)c->component_data;
        d->style = *style;
        d->hovered = -1;
    } else {
        return -1;
    }
    ui_mark_dirty(ctx);
    return 0;
}

int32_t ui_component_list_row_rect(ui_context_t* ctx, int32_t id, int32_t index, ui_rect_t* out) {
    const ui_component_t* c = ui_component_by_id(ctx, id);
    ui_rows_ref_t r;
    if (!c || !out || ui_rows_ref(c, &r) != 0)
        return -1;
    if (index < 0 || index >= r.list->count)
        return 0;
    const int32_t row_h = ui_rows_row_h(r.style);
    const int32_t top = c->bounds.y + c->padding_px + ui_rows_header_h(&r);
    out->x = c->bounds.x;
    out->y = top + index * row_h - *r.scroll_y;
    out->w = c->bounds.w;
    out->h = row_h;
    return out->y + row_h > top && out->y < c->bounds.y + c->bounds.h;
}

ui_row_icon_t* ui_list_row_icon(ui_context_t* ctx, int32_t id, int32_t index) {
    ui_component_t* c = ui_component_by_id(ctx, id);
    if (!c || !c->component_data)
        return NULL;
    ui_list_data_t* ld;
    if (c->type == UI_COMPONENT_LIST_VIEW)
        ld = &((ui_list_view_data_t*)c->component_data)->list;
    else if (c->type == UI_COMPONENT_TREE_VIEW)
        ld = &((ui_tree_view_data_t*)c->component_data)->list;
    else
        return NULL;
    if (index < 0 || index >= ld->count)
        return NULL;
    if (ld->icon_capacity < ld->capacity) {
        ui_row_icon_t* icons = (ui_row_icon_t*)malloc((size_t)ld->capacity * sizeof(ui_row_icon_t));
        if (!icons)
            return NULL;
        memset(icons, 0, (size_t)ld->capacity * sizeof(ui_row_icon_t));
        if (ld->icons) {
            memcpy(icons, ld->icons, (size_t)ld->icon_capacity * sizeof(ui_row_icon_t));
            free(ld->icons);
        }
        ld->icons = icons;
        ld->icon_capacity = ld->capacity;
    }
    return &ld->icons[index];
}

int32_t ui_component_list_set_icon(ui_context_t* ctx, int32_t id, int32_t index, uint32_t icon,
                                   uint32_t color) {
    ui_row_icon_t* r = ui_list_row_icon(ctx, id, index);
    if (!r)
        return -1;
    r->icon = icon;
    r->color = color;
    ui_mark_dirty(ctx);
    return 0;
}

int32_t ui_component_list_set_badge(ui_context_t* ctx, int32_t id, int32_t index, uint32_t badge) {
    if (!ui_badge_valid(badge))
        return -1;
    ui_row_icon_t* r = ui_list_row_icon(ctx, id, index);
    if (!r)
        return -1;
    r->badge = badge;
    ui_mark_dirty(ctx);
    return 0;
}

int32_t ui_list_view_set_columns(ui_context_t* ctx, int32_t id, const ui_list_column_t* columns,
                                 int32_t count) {
    ui_component_t* c = ui_component_by_id(ctx, id);
    if (!c || c->type != UI_COMPONENT_LIST_VIEW || !c->component_data || count < 0 ||
        (count > 0 && !columns))
        return -1;
    ui_list_view_data_t* d = (ui_list_view_data_t*)c->component_data;
    ui_list_column_t* copy = NULL;
    if (count > 0) {
        copy = (ui_list_column_t*)malloc((size_t)count * sizeof(ui_list_column_t));
        if (!copy)
            return -1;
        memset(copy, 0, (size_t)count * sizeof(ui_list_column_t));
        for (int32_t i = 0; i < count; ++i) {
            const char* title = columns[i].title ? columns[i].title : "";
            const size_t len = strlen(title) + 1;
            copy[i].title = (char*)malloc(len);
            if (!copy[i].title) {
                int32_t n = i;
                ui_rows_free_columns(&copy, &n);
                return -1;
            }
            memcpy(copy[i].title, title, len);
            copy[i].width_px = columns[i].width_px;
            copy[i].align_right = columns[i].align_right;
        }
    }
    ui_rows_free_columns(&d->columns, &d->column_count);
    d->columns = copy;
    d->column_count = count;
    ui_mark_dirty(ctx);
    return 0;
}

int32_t ui_component_text_len(const ui_component_t* c) {
    if (!c || !c->component_data)
        return 0;
    /* For components that use ui_text_data_t as (or starting as) their data. */
    ui_text_data_t* td = (ui_text_data_t*)c->component_data;
    return td->text_len;
}

const char* ui_component_get_text(ui_context_t* ctx, int32_t id) {
    ui_component_t* c = ui_component_by_id(ctx, id);
    if (!c || !c->component_data ||
        (c->type != UI_COMPONENT_TEXT_INPUT && c->type != UI_COMPONENT_LABEL &&
         c->type != UI_COMPONENT_MENU_ITEM))
        return NULL;
    const ui_text_data_t* td = (const ui_text_data_t*)c->component_data;
    return td->text ? td->text : "";
}

int32_t ui_component_set_submit_action(ui_context_t* ctx, int32_t id, ui_button_click_cb_t cb,
                                       void* user) {
    ui_component_t* c = ui_component_by_id(ctx, id);
    if (!c || c->type != UI_COMPONENT_TEXT_INPUT)
        return -1;
    c->on_click = cb;
    c->on_click_user = user;
    return 0;
}

int32_t ui_gfx_request(ui_context_t* ctx, int32_t opcode, int32_t arg0, int32_t arg1, int32_t arg2,
                       int32_t arg3,
                       void (*on_reply)(void* user, const wasmos_ipc_message_t* msg)) {
    const int32_t rc = wasmos_sys_intent_send(ui_ctx_loop(ctx),
                                              ctx->gfx_endpoint,
                                              ctx->event_endpoint,
                                              opcode,
                                              arg0,
                                              arg1,
                                              arg2,
                                              arg3,
                                              on_reply,
                                              ctx,
                                              NULL);
    return rc;
}

int32_t ui_gfx_status(const wasmos_ipc_message_t* msg) {
    if (msg->type == GFX_IPC_RESP || msg->type == GFX_IPC_ERROR)
        return msg->arg0;
    return WASMOS_ERR_GFX_NO_REPLY;
}

void ui_open_fail(ui_context_t* ctx, int32_t status) {
    ctx->open_step = UI_OPEN_FAILED;
    ctx->close_requested = 1;
    if (ctx->on_ready)
        ctx->on_ready(
            ctx, status != WASMOS_ERR_NONE ? status : WASMOS_ERR_GFX_IO, ctx->on_ready_user);
}

void ui_on_font_metrics(void* user, const wasmos_ipc_message_t* reply) {
    ui_context_t* ctx = (ui_context_t*)user;
    if (reply->type == FONT_IPC_RESP && reply->arg0 == WASMOS_ERR_NONE && reply->arg1 > 0 &&
        reply->arg1 <= ctx->font_px * 2) {
        ctx->font_ascent = reply->arg1;
    } else {
        ctx->font_ascent = (ctx->font_px * 4) / 5;
    }
    ctx->open_step = UI_OPEN_READY;
    ctx->dirty = 1;
    /* A window that can be drawn is the app being up. Announced explicitly:
     * the kernel's implicit READY comes only from a blocking receive, which a
     * libui app no longer makes, and a supervised one (the menu bar) would
     * otherwise be killed for never becoming ready. */
    if (!ctx->app || !ctx->app->ready_announced) {
        (void)wasmos_proc_notify_ready();
        if (ctx->app)
            ctx->app->ready_announced = 1;
    }
    ui_surface_end(ctx);
    ui_title_pump(ctx);
    ui_font_faces_open(ctx);
    ui_text_pump(ctx);
    if (ctx->on_ready)
        ctx->on_ready(ctx, WASMOS_ERR_NONE, ctx->on_ready_user);
}

void ui_on_font_open(void* user, const wasmos_ipc_message_t* reply) {
    ui_context_t* ctx = (ui_context_t*)user;
    if (reply->type != FONT_IPC_RESP || reply->arg0 != WASMOS_ERR_NONE || reply->arg1 <= 0) {
        ui_open_fail(ctx, reply->arg0 < 0 ? reply->arg0 : WASMOS_ERR_FONT_IO);
        return;
    }
    ctx->font_handle = reply->arg1;
    ctx->open_step = UI_OPEN_METRICS;
    if (wasmos_sys_intent_send(ui_ctx_loop(ctx),
                               ctx->font_endpoint,
                               ctx->event_endpoint,
                               FONT_IPC_GET_METRICS_REQ,
                               ctx->font_handle,
                               0,
                               0,
                               0,
                               ui_on_font_metrics,
                               ctx,
                               NULL) != 0) {
        wasmos_ipc_message_t none;
        memset(&none, 0, sizeof(none));
        ui_on_font_metrics(ctx, &none);
    }
}

void ui_open_font(ui_context_t* ctx) {
    ctx->open_step = UI_OPEN_FONT;
    /* A font service that ends before it first answers owes this endpoint no
     * hangup, so ask to hear of its end (doc 09, "Peer Hangup"). */
    (void)wasmos_ipc_peer_await(ctx->event_endpoint, ctx->font_endpoint);
    if (wasmos_sys_intent_send(ui_ctx_loop(ctx),
                               ctx->font_endpoint,
                               ctx->event_endpoint,
                               FONT_IPC_OPEN_FONT_REQ,
                               FONT_ID_ROBOTO,
                               ctx->font_px,
                               0,
                               0,
                               ui_on_font_open,
                               ctx,
                               NULL) != 0) {
        ui_open_fail(ctx, WASMOS_ERR_FONT_IO);
    }
}

void ui_surface_release(int32_t buffer_id) {
    if (buffer_id <= 0)
        return;
    (void)wasmos_xfer_buffer_unmap(buffer_id);
    (void)wasmos_xfer_buffer_release(buffer_id);
}

void ui_surface_retire(ui_context_t* ctx, int32_t buffer_id) {
    if (buffer_id <= 0)
        return;
    ui_retired_surface_t* r = (ui_retired_surface_t*)malloc(sizeof(*r));
    if (!r) {
        ui_surface_release(buffer_id);
        return;
    }
    r->ctx = ctx;
    r->buffer_id = buffer_id;
    r->detaching = 0;
    r->next = ctx->retiring;
    ctx->retiring = r;
}

void ui_surface_retired_free(ui_context_t* ctx, ui_retired_surface_t* r) {
    for (ui_retired_surface_t** link = &ctx->retiring; *link; link = &(*link)->next) {
        if (*link == r) {
            *link = r->next;
            break;
        }
    }
    ui_surface_release(r->buffer_id);
    free(r);
}

void ui_on_retired_detach(void* user, const wasmos_ipc_message_t* reply) {
    ui_retired_surface_t* r = (ui_retired_surface_t*)user;
    /* GFX_BUSY: the surface is still the window's current buffer; it is asked
     * again after the next successful present. Any other verdict means the
     * compositor no longer reads it. */
    if (ui_gfx_status(reply) == WASMOS_ERR_GFX_BUSY) {
        r->detaching = 0;
        return;
    }
    ui_surface_retired_free(r->ctx, r);
}

void ui_surface_detach_retired(ui_context_t* ctx) {
    ui_retired_surface_t* r = ctx->retiring;
    while (r) {
        ui_retired_surface_t* next = r->next;
        if (!r->detaching) {
            r->detaching = 1;
            if (wasmos_sys_intent_send(ui_ctx_loop(ctx),
                                       ctx->gfx_endpoint,
                                       ctx->event_endpoint,
                                       GFX_IPC_DETACH_SURFACE,
                                       ctx->window_id,
                                       r->buffer_id,
                                       0,
                                       0,
                                       ui_on_retired_detach,
                                       r,
                                       NULL) != 0)
                ui_surface_retired_free(ctx, r);
        }
        r = next;
    }
}

void ui_surface_end(ui_context_t* ctx) {
    ctx->surface_busy = 0;
    if (ctx->resize_w > 0 && ctx->resize_h > 0) {
        const int32_t w = ctx->resize_w;
        const int32_t h = ctx->resize_h;
        ctx->resize_w = ctx->resize_h = 0;
        if (w != ctx->width || h != ctx->height)
            ui_surface_start(ctx, w, h);
    }
}

void ui_surface_failed(ui_context_t* ctx, int32_t status) {
    ui_surface_release(ctx->new_buffer_id);
    ctx->new_buffer_id = 0;
    ui_surface_release(ctx->new_back_buffer_id);
    ctx->new_back_buffer_id = 0;
    ctx->surface_busy = 0;
    if (ctx->open_step == UI_OPEN_SURFACE) {
        ui_open_fail(ctx, status);
        return;
    }
    /* A failed resize keeps the current surface; the window draws at its old
     * size until the next RESIZE. */
    ui_surface_end(ctx);
}

void ui_surface_install(ui_context_t* ctx) {
    const int32_t first = (ctx->mapped_base == NULL);
    ui_surface_retire(ctx, ctx->buffer_id);
    ui_surface_retire(ctx, ctx->front_buffer_id);
    ctx->buffer_id = ctx->new_buffer_id;
    ctx->borrow_id = ctx->new_borrow_id;
    ctx->mapped_base = ptr_cast(uint8_t, (uint32_t)ctx->new_mapped);
    ctx->front_buffer_id = ctx->new_back_buffer_id;
    ctx->front_borrow_id = ctx->new_back_buffer_id ? ctx->new_back_borrow_id : 0;
    ctx->front_mapped =
        ctx->new_back_buffer_id ? ptr_cast(uint8_t, (uint32_t)ctx->new_back_mapped) : NULL;
    ctx->stride_bytes = ctx->new_stride;
    ctx->damage_offset = ctx->new_surface_bytes;
    ctx->width = ctx->surface_w;
    ctx->height = ctx->surface_h;
    ctx->new_buffer_id = 0;
    ctx->new_back_buffer_id = 0;
    if (first) {
        ctx->pointer_x = ctx->width / 2;
        ctx->pointer_y = ctx->height / 2;
    } else {
        if (ctx->pointer_x >= ctx->width)
            ctx->pointer_x = ctx->width - 1;
        if (ctx->pointer_y >= ctx->height)
            ctx->pointer_y = ctx->height - 1;
    }
    ui_component_t* root = ui_component_by_id(ctx, ctx->root_id);
    if (root) {
        root->bounds.w = ctx->width;
        root->bounds.h = ctx->height;
    }
    ctx->dirty = 1;
    if (ctx->open_step == UI_OPEN_SURFACE) {
        /* surface_busy stays set until the font is open, so a RESIZE that
         * arrives meanwhile is remembered and exchanged by ui_on_font_open. */
        ui_open_font(ctx);
        return;
    }
    ui_surface_end(ctx);
}

int32_t ui_surface_make(ui_context_t* ctx, int32_t* buffer_id, int32_t* borrow_id,
                        int32_t* mapped) {
    /* The damage list rides in the same buffer, past the pixels: the
     * compositor already holds this surface mapped, so a present's damage
     * needs no second buffer, borrow or mapping. Buffer and borrow ids are
     * issued from 1, so a zero is as impossible as a negative and is reported
     * rather than used. */
    const int32_t damage_bytes = UI_MAX_DAMAGE_RECTS * (int32_t)sizeof(gfx_rect_t);
    const int32_t id = wasmos_xfer_buffer_acquire(ctx->new_surface_bytes + damage_bytes);
    if (id <= 0)
        return id < 0 ? id : WASMOS_ERR_XFER_BUFFER_INTERNAL;
    const int32_t borrow =
        wasmos_xfer_buffer_borrow(ctx->gfx_endpoint, id, WASMOS_BUFFER_GRANT_READ);
    if (borrow <= 0) {
        ui_surface_release(id);
        return borrow < 0 ? borrow : WASMOS_ERR_XFER_BUFFER_INTERNAL;
    }
    const int32_t at = wasmos_xfer_buffer_map(id);
    if (at < 0) {
        ui_surface_release(id);
        return at;
    }
    *buffer_id = id;
    *borrow_id = borrow;
    *mapped = at;
    return 0;
}

void ui_on_surface_back_attach(void* user, const wasmos_ipc_message_t* reply) {
    ui_context_t* ctx = (ui_context_t*)user;
    if (ui_gfx_status(reply) != WASMOS_ERR_NONE) {
        ui_surface_release(ctx->new_back_buffer_id);
        ctx->new_back_buffer_id = 0;
    }
    ui_surface_install(ctx);
}

void ui_on_surface_attach(void* user, const wasmos_ipc_message_t* reply) {
    ui_context_t* ctx = (ui_context_t*)user;
    const int32_t status = ui_gfx_status(reply);
    /* A window resized between the spec and the first attach refuses a
     * surface of the old size: a fresh spec, at the size the compositor
     * announced meanwhile when it did, gives the new one. */
    if (status == WASMOS_ERR_GFX_INVALID && ctx->open_step == UI_OPEN_SURFACE &&
        ctx->surface_refusals < UI_SURFACE_REFUSALS_MAX) {
        int32_t w = ctx->surface_w;
        int32_t h = ctx->surface_h;
        if (ctx->resize_w > 0 && ctx->resize_h > 0) {
            w = ctx->resize_w;
            h = ctx->resize_h;
            ctx->resize_w = ctx->resize_h = 0;
        }
        ctx->surface_refusals++;
        ui_surface_release(ctx->new_buffer_id);
        ctx->new_buffer_id = 0;
        ctx->surface_busy = 0;
        ui_surface_start(ctx, w, h);
        return;
    }
    if (status != WASMOS_ERR_NONE) {
        ui_surface_failed(ctx, status);
        return;
    }
    /* The first surface is attached; prepare and attach its partner. */
    if (ui_surface_make(
            ctx, &ctx->new_back_buffer_id, &ctx->new_back_borrow_id, &ctx->new_back_mapped) != 0) {
        ctx->new_back_buffer_id = 0;
        ui_surface_install(ctx);
        return;
    }
    if (ui_gfx_request(ctx,
                       GFX_IPC_ATTACH_SURFACE,
                       ctx->window_id,
                       ctx->new_back_buffer_id,
                       ctx->new_back_borrow_id,
                       0,
                       ui_on_surface_back_attach) != 0) {
        ui_surface_release(ctx->new_back_buffer_id);
        ctx->new_back_buffer_id = 0;
        ui_surface_install(ctx);
    }
}

void ui_on_surface_spec(void* user, const wasmos_ipc_message_t* reply) {
    ui_context_t* ctx = (ui_context_t*)user;
    const int32_t status = ui_gfx_status(reply);
    if (status != WASMOS_ERR_NONE) {
        ui_surface_failed(ctx, status);
        return;
    }
    const int32_t stride = reply->arg1;
    const int32_t surface_bytes = reply->arg2;
    if (surface_bytes <= 0) {
        ui_surface_failed(ctx, WASMOS_ERR_GFX_IO);
        return;
    }
    ctx->new_stride = stride;
    ctx->new_surface_bytes = surface_bytes;
    const int32_t made =
        ui_surface_make(ctx, &ctx->new_buffer_id, &ctx->new_borrow_id, &ctx->new_mapped);
    if (made != 0) {
        ctx->new_buffer_id = 0;
        ui_surface_failed(ctx, made);
        return;
    }
    const int32_t rc = ui_gfx_request(ctx,
                                      GFX_IPC_ATTACH_SURFACE,
                                      ctx->window_id,
                                      ctx->new_buffer_id,
                                      ctx->new_borrow_id,
                                      0,
                                      ui_on_surface_attach);
    if (rc != 0)
        ui_surface_failed(ctx, rc);
}

void ui_surface_start(ui_context_t* ctx, int32_t w, int32_t h) {
    if (w <= 0 || h <= 0)
        return;
    if (ctx->surface_busy) {
        ctx->resize_w = w;
        ctx->resize_h = h;
        return;
    }
    ctx->surface_busy = 1;
    ctx->surface_w = w;
    ctx->surface_h = h;
    const int32_t rc =
        ui_gfx_request(ctx, GFX_IPC_GET_SURFACE_SPEC, ctx->window_id, 0, 0, 0, ui_on_surface_spec);
    if (rc != 0)
        ui_surface_failed(ctx, rc);
}

void ui_on_window_move(void* user, const wasmos_ipc_message_t* reply) {
    ui_context_t* ctx = (ui_context_t*)user;
    const int32_t status = ui_gfx_status(reply);
    if (status != WASMOS_ERR_NONE) {
        ui_open_fail(ctx, status);
        return;
    }
    ctx->open_step = UI_OPEN_SURFACE;
    ui_surface_start(ctx, ctx->surface_w, ctx->surface_h);
}

void ui_on_window_flags(void* user, const wasmos_ipc_message_t* reply) {
    ui_context_t* ctx = (ui_context_t*)user;
    const int32_t status = ui_gfx_status(reply);
    if (status != WASMOS_ERR_NONE) {
        ui_open_fail(ctx, status);
        return;
    }
    ctx->open_step = UI_OPEN_MOVE;
    const int32_t rc =
        ui_gfx_request(ctx, GFX_IPC_MOVE_WINDOW, ctx->window_id, 0, 0, 0, ui_on_window_move);
    if (rc != 0)
        ui_open_fail(ctx, rc);
}

void ui_on_open_flags(void* user, const wasmos_ipc_message_t* reply) {
    ui_context_t* ctx = (ui_context_t*)user;
    const int32_t status = ui_gfx_status(reply);
    if (status != WASMOS_ERR_NONE) {
        ui_open_fail(ctx, status);
        return;
    }
    ctx->open_step = UI_OPEN_SURFACE;
    ui_surface_start(ctx, ctx->surface_w, ctx->surface_h);
}

void ui_on_window_create(void* user, const wasmos_ipc_message_t* reply) {
    ui_context_t* ctx = (ui_context_t*)user;
    const int32_t status = ui_gfx_status(reply);
    if (status != WASMOS_ERR_NONE || reply->arg1 <= 0) {
        ui_open_fail(ctx, status != WASMOS_ERR_NONE ? status : WASMOS_ERR_GFX_IO);
        return;
    }
    ctx->window_id = reply->arg1;
    if (!ctx->open_menu_bar && ctx->open_window_flags != 0) {
        /* Before the first present, so an INVISIBLE window is never seen. */
        ctx->open_step = UI_OPEN_FLAGS;
        const int32_t rc = ui_gfx_request(ctx,
                                          GFX_IPC_SET_WINDOW_FLAGS,
                                          ctx->window_id,
                                          (int32_t)ctx->open_window_flags,
                                          0,
                                          0,
                                          ui_on_open_flags);
        if (rc != 0)
            ui_open_fail(ctx, rc);
        return;
    }
    if (ctx->open_menu_bar || ctx->open_desktop) {
        /* The bar and the desktop are pinned to the top-left, each in its
         * layer, and neither is itself a manageable window. */
        const uint32_t layer =
            ctx->open_menu_bar ? GFX_WINDOW_FLAG_TOPMOST : GFX_WINDOW_FLAG_BOTTOM;
        ctx->open_step = UI_OPEN_FLAGS;
        const int32_t rc = ui_gfx_request(
            ctx,
            GFX_IPC_SET_WINDOW_FLAGS,
            ctx->window_id,
            (int32_t)(layer | GFX_WINDOW_FLAG_NO_CHROME | GFX_WINDOW_FLAG_NO_TASK_LIST),
            0,
            0,
            ui_on_window_flags);
        if (rc != 0)
            ui_open_fail(ctx, rc);
        return;
    }
    ctx->open_step = UI_OPEN_SURFACE;
    ui_surface_start(ctx, ctx->surface_w, ctx->surface_h);
}

void ui_open_create(ui_context_t* ctx) {
    ctx->open_step = UI_OPEN_CREATE;
    /* Sent from the event endpoint, which makes it the window's owner endpoint:
     * the compositor pushes this window's events there. */
    const int32_t rc =
        ui_gfx_request(ctx,
                       GFX_IPC_CREATE_WINDOW,
                       ctx->surface_w,
                       ctx->surface_h,
                       (int32_t)GFX_IPC_ABI_MAGIC,
                       (int32_t)gfx_ipc_header_pack(GFX_IPC_ABI_VERSION, GFX_IPC_CREATE_WINDOW),
                       ui_on_window_create);
    if (rc != 0)
        ui_open_fail(ctx, rc);
}

void ui_on_display_info(void* user, const wasmos_ipc_message_t* reply) {
    ui_context_t* ctx = (ui_context_t*)user;
    const int32_t status = ui_gfx_status(reply);
    if (status != WASMOS_ERR_NONE || reply->arg1 <= 0) {
        ui_open_fail(ctx, status != WASMOS_ERR_NONE ? status : WASMOS_ERR_GFX_IO);
        return;
    }
    ctx->surface_w = reply->arg1; /* the full display width */
    ctx->display_w = reply->arg1;
    ctx->display_h = reply->arg2 > 0 ? reply->arg2 : 0;
    if (ctx->open_desktop) {
        if (reply->arg2 <= 0) {
            ui_open_fail(ctx, WASMOS_ERR_GFX_IO);
            return;
        }
        ctx->surface_h = reply->arg2; /* and height */
    }
    ui_open_create(ctx);
}

void ui_open_services_bound(ui_context_t* ctx) {
    if (ctx->open_step != UI_OPEN_WAIT_SERVICES || ctx->gfx_endpoint < 0 || ctx->font_endpoint < 0)
        return;
    /* Only the first binding is used; a restarted compositor or font service
     * takes this window with it (WASMOS_IPC_HANGUP), so later binds are not
     * followed. */
    wasmos_sys_svc_watch_stop(&ctx->gfx_watch);
    wasmos_sys_svc_watch_stop(&ctx->font_watch);
    /* A compositor that ends before it first answers owes this endpoint no
     * hangup; ask to hear of its end (doc 09, "Peer Hangup"). */
    (void)wasmos_ipc_peer_await(ctx->event_endpoint, ctx->gfx_endpoint);
    if (ctx->open_menu_bar || ctx->open_desktop) {
        ctx->open_step = UI_OPEN_DISPLAY_INFO;
        const int32_t rc =
            ui_gfx_request(ctx, GFX_IPC_GET_DISPLAY_INFO, 0, 0, 0, 0, ui_on_display_info);
        if (rc != 0)
            ui_open_fail(ctx, rc);
        return;
    }
    ui_open_create(ctx);
}

void ui_on_gfx_bound(void* user, wasmos_sys_svc_watch_t* watch, int32_t endpoint) {
    ui_context_t* ctx = (ui_context_t*)user;
    (void)watch;
    if (ctx->gfx_endpoint < 0) {
        ctx->gfx_endpoint = endpoint;
        if (wasmos_gfx_events_bind(&ctx->events, endpoint) != 0) {
            ui_open_fail(ctx, WASMOS_ERR_GFX_IO);
            return;
        }
    }
    ui_open_services_bound(ctx);
}

void ui_on_watch_failed(void* user, wasmos_sys_svc_watch_t* watch, int32_t status) {
    ui_context_t* ctx = (ui_context_t*)user;
    (void)watch;
    if (ctx->open_step != UI_OPEN_WAIT_SERVICES)
        return;
    wasmos_sys_svc_watch_stop(&ctx->gfx_watch);
    wasmos_sys_svc_watch_stop(&ctx->font_watch);
    ui_open_fail(ctx, status < 0 ? status : WASMOS_ERR_GFX_NO_REPLY);
}

void ui_on_font_bound(void* user, wasmos_sys_svc_watch_t* watch, int32_t endpoint) {
    ui_context_t* ctx = (ui_context_t*)user;
    (void)watch;
    if (ctx->font_endpoint < 0)
        ctx->font_endpoint = endpoint;
    ui_open_services_bound(ctx);
}

void ui_on_title_set(void* user, const wasmos_ipc_message_t* reply) {
    ui_context_t* ctx = (ui_context_t*)user;
    (void)reply;
    /* Releasing the buffer cascade-revokes the compositor's borrow. */
    ui_surface_release(ctx->title_buffer_id);
    ctx->title_buffer_id = 0;
    ui_title_pump(ctx);
}

void ui_title_pump(ui_context_t* ctx) {
    if (!ctx->title_pending || ctx->title_buffer_id > 0 || ctx->window_id <= 0 ||
        ctx->open_step != UI_OPEN_READY)
        return;
    const int32_t len = (int32_t)strlen(ctx->title);
    ctx->title_pending = 0;
    /* The title travels in a transfer buffer this client OWNS and lends READ to
     * the compositor until it answers: the client of an exchange owns the
     * buffer and the server is a transient grantee
     * (docs/architecture/12-dma-transfers.md). No write-back after the copy --
     * the mapping IS the buffer's frames. */
    const int32_t buffer_id = wasmos_xfer_buffer_acquire(UI_PAGE_SIZE);
    if (buffer_id <= 0)
        return;
    const int32_t borrow_id =
        wasmos_xfer_buffer_borrow(ctx->gfx_endpoint, buffer_id, WASMOS_BUFFER_GRANT_READ);
    const int32_t mapped = borrow_id > 0 ? wasmos_xfer_buffer_map(buffer_id) : -1;
    if (mapped < 0) {
        (void)wasmos_xfer_buffer_release(buffer_id);
        return;
    }
    uint8_t* ptr = ptr_cast(uint8_t, (uint32_t)mapped);
    memcpy(ptr, ctx->title, (size_t)len);
    ptr[len] = '\0';
    ctx->title_buffer_id = buffer_id;
    if (ui_gfx_request(ctx,
                       GFX_IPC_SET_WINDOW_TITLE,
                       ctx->window_id,
                       buffer_id,
                       borrow_id,
                       len,
                       ui_on_title_set) != 0) {
        ui_surface_release(buffer_id);
        ctx->title_buffer_id = 0;
    }
}

int32_t ui_window_set_title(ui_context_t* ctx, const char* title) {
    if (!ctx || !title)
        return WASMOS_ERR_GFX_INVALID;
    const size_t len = strlen(title);
    if (len == 0 || len >= sizeof(ctx->title))
        return WASMOS_ERR_GFX_INVALID;
    memcpy(ctx->title, title, len + 1);
    ctx->title_pending = 1;
    ui_title_pump(ctx);
    return WASMOS_ERR_NONE;
}

void ui_on_window_request(void* user, const wasmos_ipc_message_t* reply) {
    (void)user;
    (void)reply;
}

int32_t ui_window_request(ui_context_t* ctx, int32_t opcode, int32_t arg1) {
    if (!ctx || ctx->window_id <= 0 || ctx->gfx_endpoint < 0)
        return WASMOS_ERR_GFX_INVALID;
    return ui_gfx_request(ctx, opcode, ctx->window_id, arg1, 0, 0, ui_on_window_request);
}

void ui_on_window_position(void* user, const wasmos_ipc_message_t* reply) {
    ui_context_t* ctx = (ui_context_t*)user;
    void (*cb)(ui_context_t*, int32_t, int32_t, int32_t, void*) = ctx->locate_cb;
    ctx->locate_cb = NULL;
    const int32_t status = ui_gfx_status(reply);
    if (cb)
        cb(ctx,
           status,
           status == WASMOS_ERR_NONE ? reply->arg1 : 0,
           status == WASMOS_ERR_NONE ? reply->arg2 : 0,
           ctx->locate_user);
}

int32_t ui_window_locate(ui_context_t* ctx,
                         void (*cb)(ui_context_t* ctx, int32_t status, int32_t x, int32_t y,
                                    void* user),
                         void* user) {
    if (!ctx || !cb || ctx->window_id <= 0 || ctx->gfx_endpoint < 0)
        return WASMOS_ERR_GFX_INVALID;
    if (ctx->locate_cb)
        return WASMOS_ERR_GFX_BUSY;
    const int32_t rc = ui_gfx_request(
        ctx, GFX_IPC_GET_WINDOW_POSITION, ctx->window_id, 0, 0, 0, ui_on_window_position);
    if (rc != 0)
        return rc;
    ctx->locate_cb = cb;
    ctx->locate_user = user;
    return WASMOS_ERR_NONE;
}

int32_t ui_window_set_flags(ui_context_t* ctx, uint32_t flags) {
    return ui_window_request(ctx, GFX_IPC_SET_WINDOW_FLAGS, (int32_t)flags);
}

void ui_window_on_spaces(ui_context_t* ctx,
                         void (*cb)(ui_context_t* ctx, int32_t active, int32_t count, void* user),
                         void* user) {
    if (!ctx)
        return;
    ctx->on_spaces = cb;
    ctx->on_spaces_user = user;
}

int32_t ui_window_set_parent(ui_context_t* ctx, int32_t parent_window_id) {
    return ui_window_request(ctx, GFX_IPC_SET_WINDOW_PARENT, parent_window_id);
}

int32_t ui_window_allow_transient(ui_context_t* ctx, int32_t endpoint) {
    return ui_window_request(ctx, GFX_IPC_ALLOW_TRANSIENT, endpoint);
}

int32_t ui_window_focus(ui_context_t* ctx) {
    return ui_window_request(ctx, GFX_IPC_FOCUS_WINDOW, 0);
}

void ui_on_gfx_event(void* user, const gfx_event_record_t* ev) {
    (void)ui_loop_handle_event((ui_context_t*)user, ev);
}

void ui_on_hangup(void* user, const wasmos_ipc_message_t* msg) {
    ui_context_t* ctx = (ui_context_t*)user;
    if ((ctx->gfx_endpoint >= 0 && msg->arg0 == ctx->gfx_endpoint) ||
        (ctx->font_endpoint >= 0 && msg->arg0 == ctx->font_endpoint)) {
        ui_peer_gone(ctx);
        return;
    }
    if (ctx->on_hangup)
        ctx->on_hangup(ctx, msg);
}

int32_t ui_ctx_setup(ui_context_t* ctx, int32_t proc_endpoint, int32_t width, int32_t height,
                     int32_t kind, uint32_t window_flags, ui_ready_cb_t on_ready, void* user) {
    const int32_t menu_bar = kind == UI_OPEN_KIND_MENU_BAR;
    memset(ctx, 0, sizeof(*ctx));
    ctx->proc_endpoint = proc_endpoint;
    ctx->open_window_flags = window_flags;
    ctx->gfx_endpoint = -1;
    ctx->font_endpoint = -1;
    ctx->on_ready = on_ready;
    ctx->on_ready_user = user;
    ctx->open_menu_bar = menu_bar;
    ctx->open_desktop = kind == UI_OPEN_KIND_DESKTOP;
    ctx->req_id = UI_REQ_BASE;
    ctx->font_px = menu_bar ? 13 : 14;
    ctx->next_component_id = 1;
    ctx->surface_w = width;
    ctx->surface_h = height;
    ctx->event_endpoint = -1;
    if (ui_components_reserve(ctx, UI_COMPONENTS_INITIAL_CAP) != 0)
        return -1;
    ui_init_component_ops();
    ctx->root_id = menu_bar ? ui_component_create_menu_bar(ctx) : ui_component_create_panel(ctx);
    ui_component_t* root = ui_component_by_id(ctx, ctx->root_id);
    if (!root)
        return -1;
    root->bounds.x = 0;
    root->bounds.y = 0;
    root->bounds.w = width;
    root->bounds.h = height;
    if (menu_bar) {
        root->padding_px = 2;
        root->gap_px = 0;
        root->bg_color = 0xFF1A2233u;
    } else if (ctx->open_desktop) {
        root->padding_px = 0;
        root->gap_px = 0;
        root->bg_color = 0xFF101820u;
    } else {
        root->padding_px = 8;
        root->gap_px = 8;
        root->bg_color = 0xFF202833u;
    }
    ctx->open_step = UI_OPEN_WAIT_SERVICES;
    return 0;
}

int32_t ui_open_common(ui_context_t* ctx, int32_t proc_endpoint, int32_t width, int32_t height,
                       int32_t kind, uint32_t window_flags, ui_ready_cb_t on_ready, void* user) {
    if (ui_ctx_setup(ctx, proc_endpoint, width, height, kind, window_flags, on_ready, user) != 0)
        return -1;
    ctx->event_endpoint = wasmos_ipc_create_endpoint();
    if (ctx->event_endpoint < 0)
        return -1;
    wasmos_sys_event_loop_init(&ctx->loop, ctx->event_endpoint, UI_REQ_BASE);
    if (wasmos_gfx_events_init(
            &ctx->events, &ctx->loop, ctx->event_endpoint, ui_on_gfx_event, ctx) != 0 ||
        wasmos_sys_event_register(&ctx->loop, WASMOS_IPC_HANGUP, ui_on_hangup, ctx) != 0 ||
        wasmos_sys_svc_watch_set_init(&ctx->watches, &ctx->loop, proc_endpoint) != 0)
        return -1;
    if (wasmos_sys_svc_watch_start(
            &ctx->watches, &ctx->gfx_watch, "gfx", 0, ui_on_gfx_bound, ui_on_watch_failed, ctx) !=
            0 ||
        wasmos_sys_svc_watch_start(&ctx->watches,
                                   &ctx->font_watch,
                                   "font",
                                   0,
                                   ui_on_font_bound,
                                   ui_on_watch_failed,
                                   ctx) != 0)
        return -1;
    return 0;
}

int32_t ui_open(ui_context_t* ctx, int32_t proc_endpoint, int32_t width, int32_t height,
                ui_ready_cb_t on_ready, void* user) {
    if (!ctx || proc_endpoint <= 0 || width <= 0 || height <= 0)
        return -1;
    return ui_open_common(
        ctx, proc_endpoint, width, height, UI_OPEN_KIND_WINDOW, 0, on_ready, user);
}

int32_t ui_open_with_flags(ui_context_t* ctx, int32_t proc_endpoint, int32_t width, int32_t height,
                           uint32_t flags, ui_ready_cb_t on_ready, void* user) {
    if (!ctx || proc_endpoint <= 0 || width <= 0 || height <= 0)
        return -1;
    return ui_open_common(
        ctx, proc_endpoint, width, height, UI_OPEN_KIND_WINDOW, flags, on_ready, user);
}

int32_t ui_open_menu_bar(ui_context_t* ctx, int32_t proc_endpoint, ui_ready_cb_t on_ready,
                         void* user) {
    if (!ctx || proc_endpoint <= 0)
        return -1;
    return ui_open_common(ctx, proc_endpoint, 0, 28, UI_OPEN_KIND_MENU_BAR, 0, on_ready, user);
}

wasmos_sys_event_loop_t* ui_loop(ui_context_t* ctx) {
    return ctx ? ui_ctx_loop(ctx) : NULL;
}

ui_context_t* ui_app_window_for(ui_app_t* app, int32_t window_id) {
    for (ui_context_t* w = app->windows; w; w = w->app_next) {
        if (w->window_id > 0 && w->window_id == window_id)
            return w;
    }
    for (ui_context_t* w = app->windows; w; w = w->app_next) {
        for (int32_t i = 0; i < w->component_count; ++i) {
            const ui_component_t* c = &w->components[i];
            if (c->type != UI_COMPONENT_MENU_ITEM || !c->component_data)
                continue;
            const ui_menu_item_data_t* d = (const ui_menu_item_data_t*)c->component_data;
            if (d->popup_win_id > 0 && d->popup_win_id == window_id)
                return w;
        }
    }
    return NULL;
}

void ui_app_on_gfx_event(void* user, const gfx_event_record_t* ev) {
    ui_context_t* w = ui_app_window_for((ui_app_t*)user, (int32_t)ev->window_id);
    if (w)
        (void)ui_loop_handle_event(w, ev);
}

void ui_app_on_hangup(void* user, const wasmos_ipc_message_t* msg) {
    ui_app_t* app = (ui_app_t*)user;
    for (ui_context_t* w = app->windows; w; w = w->app_next)
        ui_on_hangup(w, msg);
}

void ui_app_services_ready(ui_app_t* app) {
    if (app->gfx_endpoint < 0 || app->font_endpoint < 0)
        return;
    for (ui_context_t* w = app->windows; w; w = w->app_next) {
        if (w->open_step != UI_OPEN_WAIT_SERVICES || w->gfx_endpoint >= 0)
            continue;
        w->gfx_endpoint = app->gfx_endpoint;
        w->font_endpoint = app->font_endpoint;
        ui_open_services_bound(w);
    }
}

void ui_app_on_gfx_bound(void* user, wasmos_sys_svc_watch_t* watch, int32_t endpoint) {
    ui_app_t* app = (ui_app_t*)user;
    wasmos_sys_svc_watch_stop(watch);
    app->gfx_endpoint = endpoint;
    if (wasmos_gfx_events_bind(&app->events, endpoint) != 0) {
        for (ui_context_t* w = app->windows; w; w = w->app_next) {
            if (w->open_step == UI_OPEN_WAIT_SERVICES)
                ui_open_fail(w, WASMOS_ERR_GFX_IO);
        }
        return;
    }
    ui_app_services_ready(app);
}

void ui_app_on_font_bound(void* user, wasmos_sys_svc_watch_t* watch, int32_t endpoint) {
    ui_app_t* app = (ui_app_t*)user;
    wasmos_sys_svc_watch_stop(watch);
    app->font_endpoint = endpoint;
    ui_app_services_ready(app);
}

void ui_app_on_watch_failed(void* user, wasmos_sys_svc_watch_t* watch, int32_t status) {
    (void)watch;
    ui_app_t* app = (ui_app_t*)user;
    for (ui_context_t* w = app->windows; w; w = w->app_next) {
        if (w->open_step == UI_OPEN_WAIT_SERVICES)
            ui_open_fail(w, status);
    }
}

int32_t ui_app_init(ui_app_t* app, int32_t proc_endpoint) {
    if (!app || proc_endpoint <= 0)
        return -1;
    memset(app, 0, sizeof(*app));
    app->proc_endpoint = proc_endpoint;
    app->gfx_endpoint = -1;
    app->font_endpoint = -1;
    app->endpoint = wasmos_ipc_create_endpoint();
    if (app->endpoint < 0)
        return -1;
    wasmos_sys_event_loop_init(&app->loop, app->endpoint, UI_REQ_BASE);
    if (wasmos_gfx_events_init(&app->events, &app->loop, app->endpoint, ui_app_on_gfx_event, app) !=
            0 ||
        wasmos_sys_event_register(&app->loop, WASMOS_IPC_HANGUP, ui_app_on_hangup, app) != 0 ||
        wasmos_sys_svc_watch_set_init(&app->watches, &app->loop, proc_endpoint) != 0 ||
        wasmos_sys_svc_watch_start(&app->watches,
                                   &app->gfx_watch,
                                   "gfx",
                                   0,
                                   ui_app_on_gfx_bound,
                                   ui_app_on_watch_failed,
                                   app) != 0 ||
        wasmos_sys_svc_watch_start(&app->watches,
                                   &app->font_watch,
                                   "font",
                                   0,
                                   ui_app_on_font_bound,
                                   ui_app_on_watch_failed,
                                   app) != 0)
        return -1;
    return 0;
}

int32_t ui_app_open_common(ui_app_t* app, ui_context_t* ctx, int32_t width, int32_t height,
                           int32_t kind, uint32_t flags, ui_ready_cb_t on_ready, void* user) {
    if (ui_ctx_setup(ctx, app->proc_endpoint, width, height, kind, flags, on_ready, user) != 0)
        return -1;
    ctx->app = app;
    ctx->event_endpoint = app->endpoint;
    ctx->gfx_endpoint = -1;
    ctx->font_endpoint = -1;
    ctx->app_next = app->windows;
    app->windows = ctx;
    ui_app_services_ready(app);
    return 0;
}

int32_t ui_app_open(ui_app_t* app, ui_context_t* ctx, int32_t width, int32_t height, uint32_t flags,
                    ui_ready_cb_t on_ready, void* user) {
    if (!app || !ctx || width <= 0 || height <= 0 || app->endpoint < 0)
        return -1;
    return ui_app_open_common(app, ctx, width, height, UI_OPEN_KIND_WINDOW, flags, on_ready, user);
}

int32_t ui_app_open_menu_bar(ui_app_t* app, ui_context_t* ctx, ui_ready_cb_t on_ready, void* user) {
    if (!app || !ctx || app->endpoint < 0)
        return -1;
    return ui_app_open_common(app, ctx, 0, 28, UI_OPEN_KIND_MENU_BAR, 0, on_ready, user);
}

int32_t ui_app_open_desktop(ui_app_t* app, ui_context_t* ctx, ui_ready_cb_t on_ready, void* user) {
    if (!app || !ctx || app->endpoint < 0)
        return -1;
    return ui_app_open_common(app, ctx, 1, 1, UI_OPEN_KIND_DESKTOP, 0, on_ready, user);
}

wasmos_sys_event_loop_t* ui_app_loop(ui_app_t* app) {
    return app ? &app->loop : NULL;
}

void ui_component_free_data(ui_component_t* c) {
    const ui_component_ops_t* ops = &ui_component_ops[c->type];
    if (ops->destroy_data) {
        ops->destroy_data(c);
    } else if (c->component_data) {
        free(c->component_data);
        c->component_data = NULL;
    }
}

void ui_component_remove_children(ui_context_t* ctx, int32_t parent_id) {
    ui_component_t* parent = ui_component_by_id(ctx, parent_id);
    if (!parent)
        return;
    int32_t child_id = parent->first_child_id;
    parent->first_child_id = 0;
    while (child_id > 0) {
        ui_component_remove_children(ctx, child_id);
        ui_component_t* child = ui_component_by_id(ctx, child_id);
        if (!child)
            break;
        const int32_t next = child->next_sibling_id;
        ui_component_free_data(child);
        if (ctx->focused_component_id == child_id)
            ctx->focused_component_id = 0;
        if (ctx->default_focus_id == child_id)
            ctx->default_focus_id = 0;
        if (ctx->drag_component_id == child_id)
            ctx->drag_component_id = 0;
        if (ctx->active_scroll_component_id == child_id)
            ctx->active_scroll_component_id = 0;
        if (ctx->hover_rows_id == child_id)
            ctx->hover_rows_id = 0;
        if (ctx->hover_button_id == child_id)
            ctx->hover_button_id = 0;
        memset(child, 0, sizeof(*child));
        child_id = next;
    }
    ui_mark_dirty(ctx);
}

int ui_intent_belongs_to(const ui_context_t* ctx, const void* user) {
    if (user == ctx)
        return 1;
    for (const ui_font_face_t* f = ctx->faces; f; f = f->next)
        if (user == f)
            return 1;
    for (const ui_retired_surface_t* r = ctx->retiring; r; r = r->next)
        if (user == r)
            return 1;
    return 0;
}

void ui_app_cancel_window_intents(ui_context_t* ctx) {
    wasmos_sys_event_loop_t* loop = ui_ctx_loop(ctx);
    for (int32_t i = 0; i < WASMOS_SYS_INTENT_MAX; ++i) {
        if (loop->intents[i].in_use && ui_intent_belongs_to(ctx, loop->intents[i].user))
            wasmos_sys_intent_cancel(loop, loop->intents[i].request_id);
    }
}

void ui_destroy(ui_context_t* ctx) {
    if (!ctx)
        return;
    ui_loop_wake_done(ctx);
    if (ctx->app)
        ui_app_cancel_window_intents(ctx);
    if (ctx->window_id > 0 && ctx->close_step != 2 && !ctx->peer_gone && ctx->gfx_endpoint >= 0) {
        (void)wasmos_ipc_send(ctx->gfx_endpoint,
                              ctx->event_endpoint,
                              GFX_IPC_DESTROY_WINDOW,
                              ctx->req_id++,
                              ctx->window_id,
                              0,
                              0,
                              0);
    }
    /* Attached surfaces still held: each is withdrawn without waiting (each
     * is one of the compositor's capped borrowed mappings), then released. */
    ui_surface_retire(ctx, ctx->buffer_id);
    ui_surface_retire(ctx, ctx->front_buffer_id);
    ctx->buffer_id = 0;
    ctx->front_buffer_id = 0;
    /* A surface exchange in flight: its first surface is attached once the
     * second is being prepared, and the second's ATTACH may have landed, so
     * both are withdrawn like attached ones (DETACH of a surface the
     * compositor never took is refused harmlessly). */
    ui_surface_retire(ctx, ctx->new_buffer_id);
    ui_surface_retire(ctx, ctx->new_back_buffer_id);
    ctx->new_buffer_id = 0;
    ctx->new_back_buffer_id = 0;
    while (ctx->retiring) {
        ui_retired_surface_t* r = ctx->retiring;
        if (!r->detaching && !ctx->peer_gone && ctx->gfx_endpoint >= 0 && ctx->window_id > 0)
            (void)wasmos_ipc_send(ctx->gfx_endpoint,
                                  ctx->event_endpoint,
                                  GFX_IPC_DETACH_SURFACE,
                                  ctx->req_id++,
                                  ctx->window_id,
                                  r->buffer_id,
                                  0,
                                  0);
        ui_surface_retired_free(ctx, r);
    }
    ui_surface_release(ctx->title_buffer_id);
    ui_surface_release(ctx->font_text_buffer_id);
    ui_surface_release(ctx->font_mask_buffer_id);
    ui_text_cache_clear(ctx);
    ui_font_faces_free(ctx);
    if (ctx->svg_free)
        ctx->svg_free(ctx);
    if (ctx->app) {
        /* The loop, endpoint and service watches are the app's: the window
         * only leaves its list. */
        ui_context_t** link = &ctx->app->windows;
        while (*link && *link != ctx)
            link = &(*link)->app_next;
        if (*link)
            *link = ctx->app_next;
    } else {
        wasmos_gfx_events_unbind(&ctx->events);
        wasmos_sys_svc_watch_stop(&ctx->gfx_watch);
        wasmos_sys_svc_watch_stop(&ctx->font_watch);
        if (ctx->loop.select_id > 0)
            (void)wasmos_ipc_select_destroy(ctx->loop.select_id);
    }

    for (int32_t i = 0; i < ctx->component_count; ++i)
        ui_component_free_data(&ctx->components[i]);
    if (ctx->components)
        free(ctx->components);
    memset(ctx, 0, sizeof(*ctx));
}

int32_t ui_point_in_bounds(int32_t x, int32_t y, ui_rect_t r) {
    return x >= r.x && y >= r.y && x < (r.x + r.w) && y < (r.y + r.h);
}

void ui_init_component_ops(void) {
    memset(ui_component_ops, 0, sizeof(ui_component_ops));

    ui_component_ops[UI_COMPONENT_LABEL].render = ui_render_label;

    ui_component_ops[UI_COMPONENT_ROW].layout = ui_layout_row;

    ui_component_ops[UI_COMPONENT_BUTTON].render = ui_render_button;
    ui_component_ops[UI_COMPONENT_BUTTON].handle_pointer_release = ui_button_handle_pointer_release;

    ui_component_ops[UI_COMPONENT_CHECKBOX].render = ui_render_checkbox;
    ui_component_ops[UI_COMPONENT_CHECKBOX].handle_pointer_release =
        ui_checkbox_handle_pointer_release;

    ui_component_ops[UI_COMPONENT_TEXT_INPUT].render = ui_render_text_input;
    ui_component_ops[UI_COMPONENT_TEXT_INPUT].handle_key = ui_text_input_handle_key;

    ui_component_ops[UI_COMPONENT_LIST_VIEW].render = ui_render_list_view;
    ui_component_ops[UI_COMPONENT_LIST_VIEW].layout = ui_layout_list_view;
    ui_component_ops[UI_COMPONENT_LIST_VIEW].handle_pointer_press =
        ui_list_view_handle_pointer_press;
    ui_component_ops[UI_COMPONENT_LIST_VIEW].handle_scroll_drag = ui_list_view_handle_scroll_drag;
    ui_component_ops[UI_COMPONENT_LIST_VIEW].destroy_data = ui_list_view_destroy_data;

    ui_component_ops[UI_COMPONENT_TREE_VIEW].render = ui_render_tree_view;
    ui_component_ops[UI_COMPONENT_TREE_VIEW].layout = ui_layout_tree_view;
    ui_component_ops[UI_COMPONENT_TREE_VIEW].handle_pointer_press =
        ui_tree_view_handle_pointer_press;
    ui_component_ops[UI_COMPONENT_TREE_VIEW].handle_scroll_drag = ui_tree_view_handle_scroll_drag;
    ui_component_ops[UI_COMPONENT_TREE_VIEW].destroy_data = ui_tree_view_destroy_data;

    ui_component_ops[UI_COMPONENT_DROPDOWN].render = ui_render_dropdown;
    ui_component_ops[UI_COMPONENT_DROPDOWN].layout = ui_layout_dropdown;
    ui_component_ops[UI_COMPONENT_DROPDOWN].handle_pointer_press = ui_dropdown_handle_pointer_press;
    ui_component_ops[UI_COMPONENT_DROPDOWN].handle_key = ui_dropdown_handle_key;
    ui_component_ops[UI_COMPONENT_DROPDOWN].popup_contains = ui_dropdown_popup_contains;
    ui_component_ops[UI_COMPONENT_DROPDOWN].destroy_data =
        NULL; /* data freed via generic or explicit close */

    ui_component_ops[UI_COMPONENT_SCROLL_VIEW].render = ui_render_scroll_view;
    ui_component_ops[UI_COMPONENT_SCROLL_VIEW].layout = ui_layout_scroll_view;
    ui_component_ops[UI_COMPONENT_SCROLL_VIEW].handle_scroll_drag =
        ui_scroll_view_handle_scroll_drag;

    ui_component_ops[UI_COMPONENT_MENU_BAR].render = ui_render_menu_bar;
    ui_component_ops[UI_COMPONENT_MENU_BAR].layout = ui_layout_menu_bar;

    ui_component_ops[UI_COMPONENT_MENU_ITEM].render = ui_render_menu_item;
    ui_component_ops[UI_COMPONENT_MENU_ITEM].handle_pointer_release =
        NULL; /* handled via the global ui_menu_item_handle_pointer_release */
    ui_component_ops[UI_COMPONENT_MENU_ITEM].popup_contains = ui_menu_item_popup_contains;
    ui_component_ops[UI_COMPONENT_MENU_ITEM].destroy_data = ui_menu_item_destroy_data;

    ui_component_ops[UI_COMPONENT_BREADCRUMB].render = ui_render_breadcrumb;
    ui_component_ops[UI_COMPONENT_BREADCRUMB].handle_pointer_release =
        ui_breadcrumb_handle_pointer_release;
    ui_component_ops[UI_COMPONENT_BREADCRUMB].destroy_data = ui_breadcrumb_destroy_data;

    ui_component_ops[UI_COMPONENT_CANVAS].render = ui_render_canvas;
    ui_component_ops[UI_COMPONENT_CANVAS].handle_key = ui_canvas_handle_key;

    ui_component_ops[UI_COMPONENT_SLIDER].render = ui_render_slider;
    ui_component_ops[UI_COMPONENT_SLIDER].handle_key = ui_slider_handle_key;
    ui_component_ops[UI_COMPONENT_SLIDER].handle_pointer_press = ui_slider_handle_pointer_press;
    ui_component_ops[UI_COMPONENT_SLIDER].handle_pointer_drag = ui_slider_handle_pointer_drag;
    ui_component_ops[UI_COMPONENT_SLIDER].handle_pointer_release = ui_slider_handle_pointer_release;
}

void ui_layout_vertical(ui_context_t* ctx, int32_t parent_id) {
    ui_component_t* p = ui_component_by_id(ctx, parent_id);
    if (!p)
        return;

    const ui_component_ops_t* ops = &ui_component_ops[p->type];
    if (ops->layout) {
        ops->layout(ctx, p);
        return;
    }

    /* Generic vertical layout for panels, labels, buttons, etc. */
    int32_t x = p->bounds.x + p->padding_px;
    int32_t y = p->bounds.y + p->padding_px;
    const int32_t w = p->bounds.w - (p->padding_px * 2);

    int32_t child_id = p->first_child_id;
    while (child_id > 0) {
        ui_component_t* c = ui_component_by_id(ctx, child_id);
        if (!c)
            break;
        const int32_t h = c->preferred_h > 8 ? c->preferred_h : 8;
        c->bounds.x = x;
        c->bounds.y = y;
        c->bounds.w = w;
        c->bounds.h = h;

        const ui_component_ops_t* child_ops = &ui_component_ops[c->type];
        if (child_ops->layout) {
            child_ops->layout(ctx, c);
        } else if (c->first_child_id > 0) {
            ui_layout_vertical(ctx, c->id);
        }

        y += h + p->gap_px;
        child_id = c->next_sibling_id;
    }
}

void ui_render_component_clip(ui_context_t* ctx, int32_t id, ui_rect_t clip, int32_t offset_y) {
    ui_component_t* c = ui_component_by_id(ctx, id);
    if (!c || !ctx->mapped_base)
        return;
    const int32_t draw_y = c->bounds.y - offset_y;
    const ui_rect_t draw_bounds = {c->bounds.x, draw_y, c->bounds.w, c->bounds.h};

    ui_fill_component_bg(ctx, c, draw_bounds, c->bg_color, clip);

    const ui_component_ops_t* ops = &ui_component_ops[c->type];
    if (ops->render) {
        ops->render(ctx, c, draw_bounds, clip, offset_y);
    }

    /* These kinds are self-contained painters: they stroke their own border
     * where they want one, and they own what is inside them — rows and a
     * scrollbar (list/tree), a scrolled child pass (scroll view), bar items
     * (menu bar), or a popup drawn into a separate window (dropdown, menu
     * item). Adding the generic border and child descent below would
     * double-stroke them, and for a menu item would paint its popup rows into
     * this window. Everything else gets both here. */
    if (c->type == UI_COMPONENT_LIST_VIEW || c->type == UI_COMPONENT_TREE_VIEW ||
        c->type == UI_COMPONENT_DROPDOWN || c->type == UI_COMPONENT_SCROLL_VIEW ||
        c->type == UI_COMPONENT_MENU_BAR || c->type == UI_COMPONENT_MENU_ITEM) {
        return;
    }

    if (c->radius <= 0)
        ui_stroke_rect_clip(ctx->mapped_base,
                            ctx->width,
                            ctx->height,
                            draw_bounds,
                            c->border_px,
                            c->border_color,
                            clip);

    int32_t child_id = c->first_child_id;
    while (child_id > 0) {
        ui_render_component_clip(ctx, child_id, clip, offset_y);
        ui_component_t* child = ui_component_by_id(ctx, child_id);
        if (!child)
            break;
        child_id = child->next_sibling_id;
    }
}

void ui_render_component(ui_context_t* ctx, int32_t id) {
    ui_rect_t clip = {0, 0, ctx->width, ctx->height};
    ui_render_component_clip(ctx, id, clip, 0);
}

int32_t ui_find_component_at(ui_context_t* ctx, int32_t id, int32_t x, int32_t y) {
    ui_component_t* c = ui_component_by_id(ctx, id);
    if (!c)
        return -1;
    int32_t child_id = c->first_child_id;
    while (child_id > 0) {
        const int32_t hit = ui_find_component_at(ctx, child_id, x, y);
        if (hit > 0)
            return hit;
        ui_component_t* child = ui_component_by_id(ctx, child_id);
        if (!child)
            break;
        child_id = child->next_sibling_id;
    }
    const ui_component_ops_t* ops = &ui_component_ops[c->type];
    if (ops->popup_contains && ops->popup_contains(ctx, c, x, y))
        return c->id;
    if (ui_point_in_bounds(x, y, c->bounds))
        return c->id;
    return -1;
}

int32_t ui_find_scrollable_at(ui_context_t* ctx, int32_t id, int32_t x, int32_t y) {
    ui_component_t* c = ui_component_by_id(ctx, id);
    if (!c)
        return -1;
    int32_t child_id = c->first_child_id;
    while (child_id > 0) {
        const int32_t hit = ui_find_scrollable_at(ctx, child_id, x, y);
        if (hit > 0)
            return hit;
        ui_component_t* child = ui_component_by_id(ctx, child_id);
        if (!child)
            break;
        child_id = child->next_sibling_id;
    }
    if ((c->type == UI_COMPONENT_SCROLL_VIEW || c->type == UI_COMPONENT_LIST_VIEW ||
         c->type == UI_COMPONENT_TREE_VIEW) &&
        ui_point_in_bounds(x, y, c->bounds))
        return c->id;
    return -1;
}

int32_t ui_find_list_view_at(ui_context_t* ctx, int32_t id, int32_t x, int32_t y) {
    ui_component_t* c = ui_component_by_id(ctx, id);
    if (!c)
        return -1;
    int32_t child_id = c->first_child_id;
    while (child_id > 0) {
        const int32_t hit = ui_find_list_view_at(ctx, child_id, x, y);
        if (hit > 0)
            return hit;
        ui_component_t* child = ui_component_by_id(ctx, child_id);
        if (!child)
            break;
        child_id = child->next_sibling_id;
    }
    const ui_component_ops_t* ops = &ui_component_ops[c->type];
    if ((c->type == UI_COMPONENT_LIST_VIEW || c->type == UI_COMPONENT_TREE_VIEW) &&
        ui_point_in_bounds(x, y, c->bounds))
        return c->id;
    if (ops->popup_contains && ops->popup_contains(ctx, c, x, y))
        return c->id;
    return -1;
}

int32_t ui_find_draggable_at(ui_context_t* ctx, int32_t id, int32_t x, int32_t y) {
    ui_component_t* c = ui_component_by_id(ctx, id);
    if (!c)
        return -1;
    int32_t child_id = c->first_child_id;
    while (child_id > 0) {
        const int32_t hit = ui_find_draggable_at(ctx, child_id, x, y);
        if (hit > 0)
            return hit;
        ui_component_t* child = ui_component_by_id(ctx, child_id);
        if (!child)
            break;
        child_id = child->next_sibling_id;
    }
    if (ui_component_ops[c->type].handle_pointer_drag && ui_point_in_bounds(x, y, c->bounds))
        return c->id;
    return -1;
}

void ui_rows_track_hover(ui_context_t* ctx, int32_t inside) {
    ui_component_t* c = NULL;
    if (inside) {
        c = ui_component_by_id(
            ctx, ui_find_list_view_at(ctx, ctx->root_id, ctx->pointer_x, ctx->pointer_y));
        if (c && c->type != UI_COMPONENT_LIST_VIEW && c->type != UI_COMPONENT_TREE_VIEW)
            c = NULL;
    }
    ui_component_t* prev = ui_component_by_id(ctx, ctx->hover_rows_id);
    if (prev && prev != c && ui_rows_set_hover(prev, 0, 0, 0))
        ui_mark_dirty(ctx);
    ctx->hover_rows_id = c ? c->id : 0;
    if (c && ui_rows_set_hover(c, 1, ctx->pointer_x, ctx->pointer_y))
        ui_mark_dirty(ctx);
}

int32_t ui_find_clickable_at(ui_context_t* ctx, int32_t id, int32_t x, int32_t y) {
    ui_component_t* c = ui_component_by_id(ctx, id);
    if (!c)
        return -1;
    int32_t child_id = c->first_child_id;
    while (child_id > 0) {
        int32_t hit = ui_find_clickable_at(ctx, child_id, x, y);
        if (hit > 0)
            return hit;
        ui_component_t* child = ui_component_by_id(ctx, child_id);
        if (!child)
            break;
        child_id = child->next_sibling_id;
    }
    if (c->clickable && ui_point_in_bounds(x, y, c->bounds))
        return c->id;

    const ui_component_ops_t* ops = &ui_component_ops[c->type];
    if (ops->popup_contains && ops->popup_contains(ctx, c, x, y))
        return c->id;
    /* A DROPDOWN or MENU_ITEM answers to a press on its own bounds whether or
     * not the application marked it clickable: opening the popup is intrinsic
     * behaviour, not an application-installed action. */
    if ((c->type == UI_COMPONENT_DROPDOWN || c->type == UI_COMPONENT_MENU_ITEM) &&
        ui_point_in_bounds(x, y, c->bounds))
        return c->id;

    return -1;
}

void ui_button_track_hover(ui_context_t* ctx, int32_t inside) {
    ui_component_t* c = NULL;
    if (inside) {
        c = ui_component_by_id(
            ctx, ui_find_clickable_at(ctx, ctx->root_id, ctx->pointer_x, ctx->pointer_y));
        if (c && c->type == UI_COMPONENT_BUTTON &&
            (!c->component_data || !((ui_button_data_t*)c->component_data)->hover_bg))
            c = NULL;
        if (c && c->type != UI_COMPONENT_BUTTON && c->type != UI_COMPONENT_BREADCRUMB)
            c = NULL;
    }
    ui_component_t* prev = ui_component_by_id(ctx, ctx->hover_button_id);
    if (prev && prev != c && prev->type == UI_COMPONENT_BREADCRUMB &&
        ui_breadcrumb_set_hover(ctx, prev, 0))
        ui_mark_dirty(ctx);
    const int32_t id = c ? c->id : 0;
    if (id != ctx->hover_button_id) {
        ctx->hover_button_id = id;
        ui_mark_dirty(ctx);
    }
    if (c && c->type == UI_COMPONENT_BREADCRUMB && ui_breadcrumb_set_hover(ctx, c, 1))
        ui_mark_dirty(ctx);
}

int32_t ui_loop_handle_event(ui_context_t* ctx, const gfx_event_record_t* ev) {
    if (!ctx || !ev)
        return UI_MSG_ERROR;
    /* Records come from the window's GFX_IPC_FETCH_EVENTS, whose reply the
     * loop accepts only from the compositor (wasmos/gfx_events.h): event_type,
     * then the payload words arg1/arg2 (decoded by the ui_ptr_evt_* / ui_u16_*
     * helpers per event type). */
    if (ev->event_type == GFX_EVENT_NONE)
        return UI_MSG_CONSUMED;

    if (ev->event_type == GFX_EVENT_CLOSE_REQUEST && ev->arg1 == ctx->window_id) {
        ctx->close_requested = 1;
        return UI_MSG_CONSUMED;
    }

    if (ev->event_type == GFX_EVENT_SPACES) {
        if (ctx->on_spaces && ev->window_id == ctx->window_id)
            ctx->on_spaces(ctx, ev->arg1, ev->arg2, ctx->on_spaces_user);
        return UI_MSG_CONSUMED;
    }

    if (ev->event_type == GFX_EVENT_WHEEL) {
        if ((int32_t)ev->arg1 == ctx->window_id) {
            const uint32_t packed = (uint32_t)ev->arg2;
            ui_canvas_handle_wheel(ctx,
                                   (int32_t)gfx_wheel_event_x(packed),
                                   (int32_t)gfx_wheel_event_y(packed),
                                   gfx_wheel_event_notches(packed));
        }
        return UI_MSG_CONSUMED;
    }

    if (ev->event_type == GFX_EVENT_RESIZE && ev->arg1 == ctx->window_id) {
        const int32_t rw = ui_u16_lo(ev->arg2);
        const int32_t rh = ui_u16_hi(ev->arg2);
        /* The surface exchange resizes the root and redraws once the new
         * surface is attached; until then frames keep the old surface. */
        if (rw > 0 && rh > 0)
            ui_surface_start(ctx, rw, rh);
        return UI_MSG_CONSUMED;
    }

    /* Route events to the popup window that currently owns focus.
     * Pointer coordinates are relative to the focused popup, not necessarily
     * the deepest open submenu. Hover-preview submenus can be open without
     * taking focus, so routing by hierarchy depth misinterprets coordinates. */
    /* No pointer event follows the pointer out of the window; losing focus is
     * the nearest signal that it went elsewhere. */
    if (ev->event_type == GFX_EVENT_FOCUS_LOST && (int32_t)ev->arg1 == ctx->window_id) {
        ui_rows_track_hover(ctx, 0);
        ui_button_track_hover(ctx, 0);
    }
    if (ev->event_type == GFX_EVENT_POINTER || ev->event_type == GFX_EVENT_FOCUS_GAINED ||
        ev->event_type == GFX_EVENT_FOCUS_LOST) {
        ui_component_t* popup_target = NULL;
        ui_component_t* popup_focused = NULL;
        ui_component_t* popup_for_window = NULL;
        for (int32_t i = 0; i < ctx->component_count; ++i) {
            ui_component_t* mc = &ctx->components[i];
            if (!mc->in_use || mc->type != UI_COMPONENT_MENU_ITEM)
                continue;
            ui_menu_item_data_t* mpd = (ui_menu_item_data_t*)mc->component_data;
            if (!mpd || mpd->popup_win_id == 0)
                continue;
            if (!popup_target)
                popup_target = mc;
            if (mpd->popup_has_focus)
                popup_focused = mc;
            if (ev->event_type == GFX_EVENT_POINTER && mpd->popup_win_id == (int32_t)ev->arg1) {
                popup_for_window = mc;
            }
        }
        if (ev->event_type == GFX_EVENT_FOCUS_GAINED || ev->event_type == GFX_EVENT_FOCUS_LOST) {
            const int32_t win_id = (int32_t)ev->arg1;
            for (int32_t i = 0; i < ctx->component_count; ++i) {
                ui_component_t* mc = &ctx->components[i];
                if (!mc->in_use || mc->type != UI_COMPONENT_MENU_ITEM)
                    continue;
                ui_menu_item_data_t* mpd = (ui_menu_item_data_t*)mc->component_data;
                if (!mpd || mpd->popup_win_id == 0)
                    continue;
                if (mpd->popup_win_id == win_id) {
                    mpd->popup_has_focus = (ev->event_type == GFX_EVENT_FOCUS_GAINED) ? 1 : 0;
                } else if (ev->event_type == GFX_EVENT_FOCUS_GAINED) {
                    mpd->popup_has_focus = 0;
                }
            }
            if (ev->event_type == GFX_EVENT_FOCUS_GAINED)
                return UI_MSG_CONSUMED;
        }
        if (popup_target) {
            ui_component_t* route_target = (ev->event_type == GFX_EVENT_POINTER && popup_for_window)
                                               ? popup_for_window
                                               : (popup_focused ? popup_focused : popup_target);
            ui_menu_item_data_t* mpd = (ui_menu_item_data_t*)route_target->component_data;
            if (ev->event_type == GFX_EVENT_POINTER) {
                ctx->pointer_buttons = ui_ptr_evt_buttons(ev->arg2);
                ui_menu_item_handle_popup_event(ctx, route_target, ev);
                return UI_MSG_CONSUMED;
            }
            if (ev->event_type == GFX_EVENT_FOCUS_LOST && (int32_t)ev->arg1 == mpd->popup_win_id) {
                /* Losing focus is not decided here: when the user presses in
                 * another of this menu's popups (a submenu, previewed or not),
                 * the compositor sends this FOCUS_LOST and then that popup's
                 * FOCUS_GAINED. ui_menu_resolve_focus_loss() decides once the
                 * pass has seen both: the menu stays if one of its popups has
                 * the focus, and is dismissed otherwise (a click outside). */
                ctx->menu_focus_left = 1;
                ui_mark_dirty(ctx);
                return UI_MSG_CONSUMED;
            }
        }
    }

    if (ev->event_type == GFX_EVENT_POINTER) {
        if ((int32_t)ev->arg1 != ctx->window_id)
            return UI_MSG_CONSUMED;
        const int32_t new_x = ui_ptr_evt_x(ev->arg2);
        const int32_t new_y = ui_ptr_evt_y(ev->arg2);
        const uint32_t buttons = ui_ptr_evt_buttons(ev->arg2);

        ctx->pointer_x = new_x;
        ctx->pointer_y = new_y;
        if (ctx->pointer_x < 0)
            ctx->pointer_x = 0;
        if (ctx->pointer_y < 0)
            ctx->pointer_y = 0;
        if (ctx->pointer_x >= ctx->width)
            ctx->pointer_x = ctx->width - 1;
        if (ctx->pointer_y >= ctx->height)
            ctx->pointer_y = ctx->height - 1;
        ui_rows_track_hover(ctx, 1);
        ui_button_track_hover(ctx, 1);

        const int32_t left_now = ((buttons & 1u) != 0u);
        const int32_t left_prev = ((ctx->pointer_buttons & 1u) != 0u);

        if (left_now && !left_prev) {
            const int32_t focus_id =
                ui_find_component_at(ctx, ctx->root_id, ctx->pointer_x, ctx->pointer_y);
            ui_component_t* focus = ui_component_by_id(ctx, focus_id);
            if (focus && ui_component_ops[focus->type].handle_key) {
                ctx->focused_component_id = focus->id;
            } else {
                const ui_component_t* fallback = ui_component_by_id(ctx, ctx->default_focus_id);
                ctx->focused_component_id =
                    (fallback && ui_component_ops[fallback->type].handle_key) ? fallback->id : 0;
            }

            const int32_t hit_id =
                ui_find_clickable_at(ctx, ctx->root_id, ctx->pointer_x, ctx->pointer_y);
            ui_component_t* hit = ui_component_by_id(ctx, hit_id);
            if (hit) {
                hit->pressed = 1;
                ui_mark_dirty(ctx);
            }

            ctx->active_scroll_component_id =
                ui_find_scrollable_at(ctx, ctx->root_id, ctx->pointer_x, ctx->pointer_y);

            const int32_t list_id =
                ui_find_list_view_at(ctx, ctx->root_id, ctx->pointer_x, ctx->pointer_y);
            ui_component_t* lv = ui_component_by_id(ctx, list_id);
            if (lv) {
                const ui_component_ops_t* ops = &ui_component_ops[lv->type];
                if (ops->handle_pointer_press) {
                    ops->handle_pointer_press(ctx, lv, ctx->pointer_x, ctx->pointer_y);
                }
            }

            /* A kind that captures the pointer hears every move until the
             * release, wherever the pointer goes. */
            ui_component_t* dc = ui_component_by_id(
                ctx, ui_find_draggable_at(ctx, ctx->root_id, ctx->pointer_x, ctx->pointer_y));
            ctx->drag_component_id = 0;
            if (dc) {
                ctx->drag_component_id = dc->id;
                if (ui_component_ops[dc->type].handle_pointer_press)
                    ui_component_ops[dc->type].handle_pointer_press(
                        ctx, dc, ctx->pointer_x, ctx->pointer_y);
            }
        } else if (left_now && left_prev && ctx->drag_component_id > 0) {
            ui_component_t* dc = ui_component_by_id(ctx, ctx->drag_component_id);
            if (dc && ui_component_ops[dc->type].handle_pointer_drag)
                ui_component_ops[dc->type].handle_pointer_drag(
                    ctx, dc, ctx->pointer_x, ctx->pointer_y);
        } else if (!left_now && left_prev) {
            if (ctx->drag_component_id > 0) {
                ui_component_t* dc = ui_component_by_id(ctx, ctx->drag_component_id);
                ctx->drag_component_id = 0;
                if (dc && ui_component_ops[dc->type].handle_pointer_release)
                    ui_component_ops[dc->type].handle_pointer_release(ctx, dc);
            }
            const int32_t hit_id =
                ui_find_clickable_at(ctx, ctx->root_id, ctx->pointer_x, ctx->pointer_y);
            ui_component_t* hit = ui_component_by_id(ctx, hit_id);
            if (hit && hit->pressed) {
                const ui_component_ops_t* ops = &ui_component_ops[hit->type];
                if (ops->handle_pointer_release) {
                    ops->handle_pointer_release(ctx, hit);
                } else if (hit->on_click && hit->type != UI_COMPONENT_MENU_ITEM) {
                    /* fallback for components that only registered an on_click.
                     * MENU_ITEM is excluded: its on_click fires via pick_and_invoke
                     * inside ui_menu_item_handle_pointer_release (below) after the
                     * correct selected index has been set. */
                    hit->on_click(ctx, hit->id, hit->on_click_user);
                }
            }

            /* Menu system release reaction is owned by the menu_item component (via its global
             * handler). */
            ui_menu_item_handle_pointer_release(ctx, ctx->pointer_x, ctx->pointer_y);

            /* Dropdown outside-click close is owned by the dropdown component. */
            if (!hit) {
                ui_dropdown_close_all_open(ctx);
            }
            for (int32_t i = 0; i < ctx->component_count; ++i) {
                if (ctx->components[i].in_use && ctx->components[i].pressed) {
                    ctx->components[i].pressed = 0;
                }
            }
            ctx->active_scroll_component_id = 0;
            ui_mark_dirty(ctx);
        }

        ctx->pointer_buttons = buttons;
        return UI_MSG_CONSUMED;
    }

    if (ev->event_type == GFX_EVENT_POINTER_GESTURE) {
        if ((int32_t)ev->arg1 != ctx->window_id)
            return UI_MSG_CONSUMED;
        const int32_t x = ui_ptr_gesture_x(ev->arg2);
        const int32_t y = ui_ptr_gesture_y(ev->arg2);
        const uint32_t button = ui_ptr_gesture_button(ev->arg2);
        const uint32_t kind = ui_ptr_gesture_kind(ev->arg2);

        ctx->pointer_x = x;
        ctx->pointer_y = y;
        ui_canvas_handle_gesture(ctx, x, y, button, kind);

        if (kind == GFX_POINTER_GESTURE_DOUBLE_CLICK && button == GFX_POINTER_BUTTON_LEFT) {
            const int32_t list_id = ui_find_list_view_at(ctx, ctx->root_id, x, y);
            ui_component_t* lv = ui_component_by_id(ctx, list_id);
            if (lv) {
                if (lv->type == UI_COMPONENT_TREE_VIEW) {
                    ui_tree_view_handle_activate(ctx, lv, x, y);
                } else {
                    ui_list_view_handle_activate(ctx, lv, x, y);
                }
            }
            return UI_MSG_CONSUMED;
        }

        if (kind == GFX_POINTER_GESTURE_CLICK && button == GFX_POINTER_BUTTON_RIGHT) {
            const int32_t list_id = ui_find_list_view_at(ctx, ctx->root_id, x, y);
            ui_component_t* lv = ui_component_by_id(ctx, list_id);
            if (lv) {
                if (lv->type == UI_COMPONENT_TREE_VIEW) {
                    ui_tree_view_handle_secondary_click(ctx, lv, x, y);
                } else {
                    ui_list_view_handle_secondary_click(ctx, lv, x, y);
                }
            }
            return UI_MSG_CONSUMED;
        }

        if (button == GFX_POINTER_BUTTON_LEFT && kind == GFX_POINTER_GESTURE_DRAG_START) {
            ctx->pointer_drag_button = button;
            ctx->pointer_drag_x = x;
            ctx->pointer_drag_y = y;
            return UI_MSG_CONSUMED;
        }

        if (button == GFX_POINTER_BUTTON_LEFT && kind == GFX_POINTER_GESTURE_DRAG_MOVE) {
            const int32_t dy = y - ctx->pointer_drag_y;
            ctx->pointer_drag_button = button;
            ctx->pointer_drag_x = x;
            ctx->pointer_drag_y = y;
            if (ctx->active_scroll_component_id > 0 && dy != 0) {
                ui_component_t* sv = ui_component_by_id(ctx, ctx->active_scroll_component_id);
                if (sv) {
                    const ui_component_ops_t* ops = &ui_component_ops[sv->type];
                    if (ops->handle_scroll_drag) {
                        ops->handle_scroll_drag(ctx, sv, dy);
                    }
                }
            }
            return UI_MSG_CONSUMED;
        }

        if (kind == GFX_POINTER_GESTURE_DRAG_END || kind == GFX_POINTER_GESTURE_UP) {
            if (ctx->pointer_drag_button == button) {
                ctx->pointer_drag_button = 0;
            }
            return UI_MSG_CONSUMED;
        }

        return UI_MSG_CONSUMED;
    }

    if (ev->event_type == GFX_EVENT_KEY) {
        const uint32_t key = ui_key_pack((uint32_t)ev->arg1, (uint32_t)ev->arg3);
        const uint32_t flags = (uint32_t)ev->arg2;
        const int32_t key_down = ((flags & 1u) != 0u);
        if (!key_down)
            return UI_MSG_CONSUMED;

        if (ctx->focused_component_id > 0) {
            ui_component_t* focus = ui_component_by_id(ctx, ctx->focused_component_id);
            if (focus) {
                const ui_component_ops_t* ops = &ui_component_ops[focus->type];
                if (ops->handle_key) {
                    ctx->key_flags = flags;
                    ops->handle_key(ctx, focus, key);
                }
            }
        }
        return UI_MSG_CONSUMED;
    }

    if (ev->event_type == GFX_EVENT_FOCUS_LOST && (int32_t)ev->arg1 == ctx->window_id) {
        /* No pointer event follows the pointer out of the window, so a
         * release there never arrives: a drag the window loses the focus in
         * ends here, with its last value, and the button counts as up. */
        if (ctx->drag_component_id > 0) {
            ui_component_t* dc = ui_component_by_id(ctx, ctx->drag_component_id);
            ctx->drag_component_id = 0;
            if (dc && ui_component_ops[dc->type].handle_pointer_release)
                ui_component_ops[dc->type].handle_pointer_release(ctx, dc);
        }
        ctx->pointer_buttons &= ~1u;
        return UI_MSG_CONSUMED;
    }
    if (ev->event_type == GFX_EVENT_FOCUS_GAINED || ev->event_type == GFX_EVENT_FOCUS_LOST) {
        return UI_MSG_CONSUMED;
    }

    return UI_MSG_IGNORED;
}

void ui_on_present(void* user, const wasmos_ipc_message_t* reply) {
    ui_context_t* ctx = (ui_context_t*)user;
    const int32_t status = ui_gfx_status(reply);
    ctx->present_inflight = 0;
    if (status == WASMOS_ERR_NONE) {
        ctx->presented_frames++;
        if (ctx->present_complete)
            ctx->complete_frame = ctx->present_seq;
        /* The frame just presented is on screen now; the next one is drawn into
         * the other surface. */
        if (ctx->front_buffer_id > 0) {
            const int32_t id = ctx->buffer_id;
            const int32_t borrow = ctx->borrow_id;
            uint8_t* base = ctx->mapped_base;
            ctx->buffer_id = ctx->front_buffer_id;
            ctx->borrow_id = ctx->front_borrow_id;
            ctx->mapped_base = ctx->front_mapped;
            ctx->front_buffer_id = id;
            ctx->front_borrow_id = borrow;
            ctx->front_mapped = base;
            /* The back surface now holds the frame before last. Nothing is
             * carried over from it: libui redraws the whole window for every
             * frame. */
        }
        /* A later surface is current now, so the ones it replaced can be
         * withdrawn (DETACH is refused while a surface is current). */
        ui_surface_detach_retired(ctx);
        return;
    }
    /* GFX_INVALID / GFX_BUSY: the window resized between render and present;
     * the surface exchange the RESIZE started redraws when it is done. Any
     * other verdict leaves the frame unshown and is retried by the next
     * change. */
    ctx->dirty = 1;
}

void ui_menu_resolve_focus_loss(ui_context_t* ctx) {
    if (!ctx->menu_focus_left)
        return;
    ctx->menu_focus_left = 0;
    for (int32_t i = 0; i < ctx->component_count; ++i) {
        const ui_component_t* c = &ctx->components[i];
        if (!c->in_use || c->type != UI_COMPONENT_MENU_ITEM)
            continue;
        const ui_menu_item_data_t* d = (const ui_menu_item_data_t*)c->component_data;
        if (d && d->popup_win_id != 0 && d->popup_has_focus)
            return;
    }
    ui_menu_item_dismiss_popup(ctx, NULL);
}

int32_t ui_loop_drain(ui_context_t* ctx) {
    if (!ctx)
        return -1;
    ui_menu_resolve_focus_loss(ctx);
    if (!ctx->dirty || ctx->open_step != UI_OPEN_READY || !ctx->mapped_base ||
        ctx->present_inflight || ctx->surface_busy)
        return 0;
    ui_component_t* root = ui_component_by_id(ctx, ctx->root_id);
    if (!root)
        return -1;

    /* Sync popup windows for all menu items (open/close/resize on state change). */
    for (int32_t i = 0; i < ctx->component_count; ++i) {
        ui_component_t* mc = &ctx->components[i];
        if (mc->in_use && mc->type == UI_COMPONENT_MENU_ITEM)
            ui_menu_item_sync_popup(ctx, mc);
    }

    ctx->text_misses = 0;
    ui_layout_vertical(ctx, root->id);
    ui_render_component(ctx, root->id);
    if (ctx->text_misses > 0) {
        const uint32_t now = (uint32_t)wasmos_sched_ticks();
        if (ctx->text_hold_since == 0)
            ctx->text_hold_since = now ? now : 1u;
        if (now - ctx->text_hold_since < (uint32_t)UI_TEXT_HOLD_TICKS) {
            ui_loop_wake_soon(ctx);
            return 0;
        }
    }

    /* No write-back before the present: xfer_buffer_map places the surface's own
     * frames in this app's linear memory, so the pixels just rendered ARE what
     * the compositor reads through its borrow (tests/test_xfer_map_alias.py). */
    const int32_t rc = ui_gfx_request(
        ctx, GFX_IPC_PRESENT_WINDOW, ctx->window_id, ctx->buffer_id, 0, 0, ui_on_present);
    if (rc == WASMOS_FULL || rc == WASMOS_ERR_LIBSYS_INTENT_TABLE_FULL) {
        /* No room yet: WASMOS_FULL from a send is the compositor's queue at
         * IPC_QUEUE_DEPTH (docs/architecture/09-process-and-ipc.md), which
         * empties as the compositor receives, and an intent slot frees as its
         * answer is taken. The frame stays owed, and so does a hold that ran
         * out, which the next pass does not start again. */
        ui_loop_wake_soon(ctx);
        return 0;
    }
    ui_loop_wake_done(ctx);
    ctx->text_hold_since = 0;
    if (rc != 0)
        return rc;
    ctx->present_inflight = 1;
    ctx->present_seq = ++ctx->frames_sent;
    ctx->present_complete = ctx->text_misses == 0;
    ctx->dirty = 0;
    return 0;
}

int32_t ui_pump(ui_context_t* ctx) {
    if (!ctx)
        return -1;
    (void)wasmos_sys_event_loop_drain(ui_ctx_loop(ctx), 64);
    return ui_loop_drain(ctx);
}

int32_t ui_app_pump(ui_app_t* app) {
    if (!app)
        return -1;
    (void)wasmos_sys_event_loop_drain(&app->loop, 64);
    int32_t rc = 0;
    for (ui_context_t* w = app->windows; w; w = w->app_next) {
        const int32_t drained = ui_loop_drain(w);
        if (drained != 0 && rc == 0)
            rc = drained;
    }
    return rc;
}

void ui_on_window_destroyed(void* user, const wasmos_ipc_message_t* reply) {
    ui_context_t* ctx = (ui_context_t*)user;
    (void)reply;
    ctx->close_step = 2;
}

int32_t ui_run(ui_context_t* ctx) {
    if (!ctx)
        return -1;
    while (!ctx->close_requested) {
        const int32_t rc = ui_loop_drain(ctx);
        if (rc != 0)
            return rc;
        if (ctx->close_requested)
            break;
        (void)wasmos_sys_event_loop_poll(ui_ctx_loop(ctx), 64);
    }
    if (ctx->peer_gone)
        return WASMOS_PEER_GONE;
    if (ctx->window_id > 0 && ctx->gfx_endpoint >= 0 &&
        ui_gfx_request(
            ctx, GFX_IPC_DESTROY_WINDOW, ctx->window_id, 0, 0, 0, ui_on_window_destroyed) == 0) {
        ctx->close_step = 1;
        ui_ctx_loop(ctx)->poll_timeout_ms = 100;
        for (int32_t waits = 0; ctx->close_step != 2 && !ctx->peer_gone && waits < 20; ++waits)
            (void)wasmos_sys_event_loop_poll(ui_ctx_loop(ctx), 64);
        /* With the window gone no surface is current, so every attached one is
         * withdrawn and released as its DETACH is answered. */
        if (ctx->close_step == 2 && !ctx->peer_gone) {
            ui_surface_retire(ctx, ctx->buffer_id);
            ui_surface_retire(ctx, ctx->front_buffer_id);
            ctx->buffer_id = 0;
            ctx->front_buffer_id = 0;
            ctx->mapped_base = NULL;
            ctx->front_mapped = NULL;
            ui_surface_detach_retired(ctx);
            for (int32_t waits = 0; ctx->retiring && !ctx->peer_gone && waits < 20; ++waits)
                (void)wasmos_sys_event_loop_poll(ui_ctx_loop(ctx), 64);
        }
    }
    return 0;
}
