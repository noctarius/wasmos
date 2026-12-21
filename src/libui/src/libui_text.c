#include "wasmos/libui.h"

uint32_t ui_text_hash(int32_t handle, const char* text, int32_t len) {
    uint32_t h = 2166136261u;
    for (int32_t i = 0; i < 4; ++i) {
        h = (h ^ (((uint32_t)handle >> (i * 8)) & 0xFFu)) * 16777619u;
    }
    for (int32_t i = 0; i < len; ++i) {
        h = (h ^ (uint8_t)text[i]) * 16777619u;
    }
    return h;
}

void ui_text_list_remove(ui_text_run_t** head, ui_text_run_t** tail, ui_text_run_t* run) {
    if (run->prev)
        run->prev->next = run->next;
    else
        *head = run->next;
    if (run->next)
        run->next->prev = run->prev;
    else
        *tail = run->prev;
    run->prev = run->next = NULL;
}

void ui_text_list_push_front(ui_text_run_t** head, ui_text_run_t** tail, ui_text_run_t* run) {
    run->prev = NULL;
    run->next = *head;
    if (*head)
        (*head)->prev = run;
    else
        *tail = run;
    *head = run;
}

void ui_text_list_push_back(ui_text_run_t** head, ui_text_run_t** tail, ui_text_run_t* run) {
    run->next = NULL;
    run->prev = *tail;
    if (*tail)
        (*tail)->next = run;
    else
        *head = run;
    *tail = run;
}

void ui_text_run_free(ui_text_cache_t* cache, ui_text_run_t* run) {
    ui_text_run_t** link = &cache->buckets[run->hash % UI_TEXT_BUCKETS];
    while (*link && *link != run)
        link = &(*link)->hash_next;
    if (*link)
        *link = run->hash_next;
    if (run->state == UI_RUN_QUEUED)
        ui_text_list_remove(&cache->queue_head, &cache->queue_tail, run);
    else if (run->state == UI_RUN_READY || run->state == UI_RUN_FAILED)
        ui_text_list_remove(&cache->lru_head, &cache->lru_tail, run);
    if (run->mask)
        cache->bytes -= run->w * run->h;
    free(run->mask);
    free(run->text);
    free(run);
}

void ui_text_evict(ui_text_cache_t* cache) {
    int32_t budget = cache->budget > 0 ? cache->budget : UI_TEXT_CACHE_BYTES;
    while (cache->bytes > budget && cache->lru_tail) {
        ui_text_run_free(cache, cache->lru_tail);
    }
}

void ui_set_text_cache_budget(ui_context_t* ctx, int32_t bytes) {
    if (ctx)
        ctx->text.budget = bytes > 0 ? bytes : 0;
}

void ui_text_fetch_done(ui_context_t* ctx, ui_run_state_t state) {
    ui_text_cache_t* cache = &ctx->text;
    ui_text_run_t* run = cache->fetching;
    cache->fetching = NULL;
    cache->busy = 0;
    if (!run)
        return;
    run->state = state;
    cache->generation++;
    ui_text_list_push_front(&cache->lru_head, &cache->lru_tail, run);
    if (run->mask)
        cache->bytes += run->w * run->h;
    ui_text_evict(cache);
    ui_mark_dirty(ctx);
    ui_text_pump(ctx);
}

void ui_text_abandoned_answered(ui_context_t* ctx) {
    ctx->text.busy = 0;
    ui_text_pump(ctx);
}

void ui_text_on_raster(void* user, const wasmos_ipc_message_t* reply) {
    ui_context_t* ctx = (ui_context_t*)user;
    ui_text_run_t* run = ctx->text.fetching;
    if (!run) {
        ui_text_abandoned_answered(ctx);
        return;
    }
    if (reply->type != FONT_IPC_RESP || reply->arg0 != WASMOS_ERR_NONE || !ctx->font_mask_ptr) {
        ui_text_fetch_done(ctx, UI_RUN_FAILED);
        return;
    }
    const int32_t bytes = run->w * run->h;
    run->mask = (uint8_t*)malloc((size_t)bytes);
    if (!run->mask) {
        ui_text_fetch_done(ctx, UI_RUN_FAILED);
        return;
    }
    /* No read-back: the mask mapping IS the buffer's frames, so what the
     * service wrote through its borrow is already visible here. */
    memcpy(run->mask, ctx->font_mask_ptr, (size_t)bytes);
    ui_text_fetch_done(ctx, UI_RUN_READY);
}

void ui_text_on_measure(void* user, const wasmos_ipc_message_t* reply) {
    ui_context_t* ctx = (ui_context_t*)user;
    ui_text_run_t* run = ctx->text.fetching;
    if (!run) {
        ui_text_abandoned_answered(ctx);
        return;
    }
    if (reply->type != FONT_IPC_RESP || reply->arg0 != WASMOS_ERR_NONE) {
        ui_text_fetch_done(ctx, UI_RUN_FAILED);
        return;
    }
    run->w = ui_u16_lo(reply->arg1);
    run->h = ui_u16_hi(reply->arg1);
    run->x0 = ui_i16_lo(reply->arg2);
    run->y0 = ui_i16_hi(reply->arg2);
    run->advance = reply->arg3;
    if (run->w <= 0 || run->h <= 0) {
        run->w = run->h = 0;
        ui_text_fetch_done(ctx, UI_RUN_READY);
        return;
    }
    /* The mask is lent WRITE: the service fills it, this client reads it. The
     * text and its descriptor are still in the text buffer from the MEASURE. */
    const int32_t lent = ui_font_ensure_buffer(ctx->font_endpoint,
                                               &ctx->font_mask_buffer_id,
                                               &ctx->font_mask_borrow_id,
                                               &ctx->font_mask_ptr,
                                               &ctx->font_mask_cap,
                                               run->w * run->h,
                                               WASMOS_BUFFER_GRANT_WRITE);
    if (lent != 0) {
        if (ui_font_peer_gone(lent))
            ui_peer_gone(ctx);
        ui_text_fetch_done(ctx, UI_RUN_FAILED);
        return;
    }
    font_raster_request_t* desc = (font_raster_request_t*)ctx->font_text_ptr;
    desc->mask_buffer_id = ctx->font_mask_buffer_id;
    desc->mask_borrow_id = ctx->font_mask_borrow_id;
    const int32_t text_off = (int32_t)sizeof(font_raster_request_t);
    if (wasmos_sys_intent_send(ui_ctx_loop(ctx),
                               ctx->font_endpoint,
                               ctx->event_endpoint,
                               FONT_IPC_RASTER_GLYPH_INTO_REQ,
                               ctx->font_text_buffer_id,
                               0,
                               text_off + run->len + 1,
                               ctx->font_text_borrow_id,
                               ui_text_on_raster,
                               ctx,
                               NULL) != 0) {
        ui_text_fetch_done(ctx, UI_RUN_FAILED);
    }
}

void ui_text_pump(ui_context_t* ctx) {
    ui_text_cache_t* cache = &ctx->text;
    if (cache->busy || !cache->queue_head || ctx->font_endpoint < 0 || ctx->font_handle <= 0)
        return;
    ui_text_run_t* run = cache->queue_head;
    ui_text_list_remove(&cache->queue_head, &cache->queue_tail, run);
    run->state = UI_RUN_FETCHING;
    cache->fetching = run;
    cache->busy = 1;
    /* The run follows a raster descriptor so one buffer and one borrow carry
     * both requests (font_ipc.h, font_raster_request_t). */
    const int32_t text_off = (int32_t)sizeof(font_raster_request_t);
    const int32_t lent = ui_font_ensure_buffer(ctx->font_endpoint,
                                               &ctx->font_text_buffer_id,
                                               &ctx->font_text_borrow_id,
                                               &ctx->font_text_ptr,
                                               &ctx->font_text_cap,
                                               text_off + run->len + 1,
                                               WASMOS_BUFFER_GRANT_READ);
    if (lent != 0) {
        if (ui_font_peer_gone(lent))
            ui_peer_gone(ctx);
        ui_text_fetch_done(ctx, UI_RUN_FAILED);
        return;
    }
    memcpy(ctx->font_text_ptr + text_off, run->text, (size_t)run->len);
    ctx->font_text_ptr[text_off + run->len] = '\0';
    font_raster_request_t* desc = (font_raster_request_t*)ctx->font_text_ptr;
    desc->handle_id = run->handle;
    desc->text_len = run->len;
    desc->mask_buffer_id = 0;
    desc->mask_borrow_id = 0;
    if (wasmos_sys_intent_send(ui_ctx_loop(ctx),
                               ctx->font_endpoint,
                               ctx->event_endpoint,
                               FONT_IPC_MEASURE_GLYPH_REQ,
                               ctx->font_text_buffer_id,
                               0,
                               text_off + run->len + 1,
                               ctx->font_text_borrow_id,
                               ui_text_on_measure,
                               ctx,
                               NULL) != 0) {
        ui_text_fetch_done(ctx, UI_RUN_FAILED);
    }
}

ui_text_run_t* ui_text_run_get(ui_context_t* ctx, int32_t handle, const char* text, int32_t len) {
    ui_text_cache_t* cache = &ctx->text;
    const uint32_t hash = ui_text_hash(handle, text, len);
    ui_text_run_t* run = cache->buckets[hash % UI_TEXT_BUCKETS];
    for (; run; run = run->hash_next) {
        if (run->hash == hash && run->handle == handle && run->len == len &&
            memcmp(run->text, text, (size_t)len) == 0) {
            if (run->state == UI_RUN_READY || run->state == UI_RUN_FAILED) {
                ui_text_list_remove(&cache->lru_head, &cache->lru_tail, run);
                ui_text_list_push_front(&cache->lru_head, &cache->lru_tail, run);
            }
            return run;
        }
    }
    run = (ui_text_run_t*)malloc(sizeof(*run));
    if (!run)
        return NULL;
    memset(run, 0, sizeof(*run));
    run->text = (char*)malloc((size_t)len + 1);
    if (!run->text) {
        free(run);
        return NULL;
    }
    memcpy(run->text, text, (size_t)len);
    run->text[len] = '\0';
    run->len = len;
    run->handle = handle;
    run->hash = hash;
    run->state = UI_RUN_QUEUED;
    run->hash_next = cache->buckets[hash % UI_TEXT_BUCKETS];
    cache->buckets[hash % UI_TEXT_BUCKETS] = run;
    ui_text_list_push_back(&cache->queue_head, &cache->queue_tail, run);
    ui_text_pump(ctx);
    return run;
}

void ui_font_face_on_metrics(void* user, const wasmos_ipc_message_t* reply) {
    ui_font_face_t* face = (ui_font_face_t*)user;
    /* A refused GET_METRICS does not fail the face: its text is placed with an
     * estimate, as the window's own font is (ui_on_font_metrics). */
    if (reply->type == FONT_IPC_RESP && reply->arg0 == WASMOS_ERR_NONE && reply->arg1 > 0 &&
        reply->arg1 <= face->px * 2) {
        face->ascent = reply->arg1;
    } else {
        face->ascent = (face->px * 4) / 5;
    }
    face->state = UI_FACE_READY;
    /* A frame that drew without the face counted a miss; draw it again. */
    ui_mark_dirty(face->ctx);
}

void ui_font_face_on_open(void* user, const wasmos_ipc_message_t* reply) {
    ui_font_face_t* face = (ui_font_face_t*)user;
    ui_context_t* ctx = face->ctx;
    if (reply->type != FONT_IPC_RESP || reply->arg0 != WASMOS_ERR_NONE || reply->arg1 <= 0) {
        face->state = reply->arg0 < 0 ? reply->arg0 : WASMOS_ERR_FONT_IO;
        ui_mark_dirty(ctx);
        return;
    }
    face->handle = reply->arg1;
    if (face->font_id == FONT_ID_ICONS) {
        /* An icon is centred by its ink box (ui_draw_icon), never placed on a
         * baseline, so its face needs no metrics. */
        face->ascent = (face->px * 4) / 5;
        face->state = UI_FACE_READY;
        ui_mark_dirty(ctx);
        return;
    }
    face->state = UI_FACE_METRICS;
    if (wasmos_sys_intent_send(ui_ctx_loop(ctx),
                               ctx->font_endpoint,
                               ctx->event_endpoint,
                               FONT_IPC_GET_METRICS_REQ,
                               face->handle,
                               0,
                               0,
                               0,
                               ui_font_face_on_metrics,
                               face,
                               NULL) != 0) {
        wasmos_ipc_message_t none;
        memset(&none, 0, sizeof(none));
        ui_font_face_on_metrics(face, &none);
    }
}

void ui_font_face_open(ui_context_t* ctx, ui_font_face_t* face) {
    if (face->state != 0 || ctx->font_endpoint < 0 || ctx->font_handle <= 0)
        return;
    if (wasmos_sys_intent_send(ui_ctx_loop(ctx),
                               ctx->font_endpoint,
                               ctx->event_endpoint,
                               FONT_IPC_OPEN_FONT_REQ,
                               face->font_id,
                               face->px,
                               0,
                               0,
                               ui_font_face_on_open,
                               face,
                               NULL) != 0) {
        face->state = WASMOS_ERR_FONT_IO;
        return;
    }
    face->state = UI_FACE_OPENING;
}

void ui_font_faces_open(ui_context_t* ctx) {
    for (ui_font_face_t* f = ctx->faces; f; f = f->next)
        ui_font_face_open(ctx, f);
}

ui_font_face_t* ui_font_face(ui_context_t* ctx, int32_t font_id, int32_t px) {
    if (!ctx || font_id <= 0 || px <= 0)
        return NULL;
    for (ui_font_face_t* f = ctx->faces; f; f = f->next) {
        if (f->font_id == font_id && f->px == px)
            return f;
    }
    ui_font_face_t* face = (ui_font_face_t*)malloc(sizeof(*face));
    if (!face)
        return NULL;
    memset(face, 0, sizeof(*face));
    face->ctx = ctx;
    face->font_id = font_id;
    face->px = px;
    face->next = ctx->faces;
    ctx->faces = face;
    ui_font_face_open(ctx, face);
    return face;
}

void ui_font_faces_free(ui_context_t* ctx) {
    while (ctx->faces) {
        ui_font_face_t* f = ctx->faces;
        ctx->faces = f->next;
        free(f);
    }
}

int32_t ui_face_is_window_font(const ui_font_face_t* face) {
    return !face || face->state < 0;
}

int32_t ui_face_px(const ui_context_t* ctx, const ui_font_face_t* face) {
    return ui_face_is_window_font(face) ? ctx->font_px : face->px;
}

int32_t ui_face_ascent(const ui_context_t* ctx, const ui_font_face_t* face) {
    if (ui_face_is_window_font(face))
        return ctx->font_ascent;
    return face->state == UI_FACE_READY ? face->ascent : (face->px * 4) / 5;
}

const ui_text_run_t* ui_text_ready_in(ui_context_t* ctx, const ui_font_face_t* face,
                                      const char* text) {
    if (!ctx || !text)
        return NULL;
    const int32_t len = (int32_t)strlen(text);
    if (len <= 0)
        return NULL;
    const int32_t handle = ui_face_is_window_font(face)
                               ? ctx->font_handle
                               : (face->state == UI_FACE_READY ? face->handle : 0);
    if (handle <= 0) {
        ctx->text_misses++;
        return NULL;
    }
    const ui_text_run_t* run = ui_text_run_get(ctx, handle, text, len);
    if (run && run->state == UI_RUN_READY)
        return run;
    if (!run || run->state != UI_RUN_FAILED)
        ctx->text_misses++;
    return NULL;
}

const ui_text_run_t* ui_text_ready(ui_context_t* ctx, const char* text) {
    return ui_text_ready_in(ctx, NULL, text);
}

void ui_text_cache_clear(ui_context_t* ctx) {
    ui_text_cache_t* cache = &ctx->text;
    for (int32_t b = 0; b < UI_TEXT_BUCKETS; ++b) {
        ui_text_run_t* run = cache->buckets[b];
        while (run) {
            ui_text_run_t* next = run->hash_next;
            free(run->mask);
            free(run->text);
            free(run);
            run = next;
        }
        cache->buckets[b] = NULL;
    }
    cache->fetching = NULL;
    cache->queue_head = cache->queue_tail = NULL;
    cache->lru_head = cache->lru_tail = NULL;
    cache->bytes = 0;
}

void ui_blit_run(ui_context_t* ctx, const ui_text_run_t* run, int32_t x, int32_t y, uint32_t color,
                 ui_rect_t clip) {
    if (!run->mask)
        return;
    const uint8_t* mask = run->mask;
    for (int32_t gy = 0; gy < run->h; ++gy) {
        const int32_t py = y + gy;
        if (py < clip.y || py >= (clip.y + clip.h) || py < 0 || py >= ctx->height)
            continue;
        uint32_t* row =
            (uint32_t*)(void*)(ctx->mapped_base + ((size_t)py * (size_t)ctx->width * 4u));
        for (int32_t gx = 0; gx < run->w; ++gx) {
            const int32_t px = x + gx;
            if (px < clip.x || px >= (clip.x + clip.w) || px < 0 || px >= ctx->width)
                continue;
            const uint8_t a = mask[gy * run->w + gx];
            if (a == 0)
                continue;
            row[px] = ui_blend_u8(row[px], color, a);
        }
    }
}

void ui_draw_text_in(ui_context_t* ctx, const ui_font_face_t* face, int32_t x, int32_t y,
                     const char* text, uint32_t color, ui_rect_t clip) {
    if (!ctx || !ctx->mapped_base)
        return;
    const ui_text_run_t* run = ui_text_ready_in(ctx, face, text);
    if (run)
        ui_blit_run(ctx, run, x + run->x0, y + ui_face_ascent(ctx, face) + run->y0, color, clip);
}

void ui_draw_text_clip(ui_context_t* ctx, int32_t x, int32_t y, const char* text, uint32_t color,
                       ui_rect_t clip) {
    ui_draw_text_in(ctx, NULL, x, y, text, color, clip);
}

int32_t ui_draw_icon(ui_context_t* ctx, uint32_t icon, int32_t x, int32_t y, int32_t size_px,
                     uint32_t color, ui_rect_t clip) {
    if (!ctx || icon == UI_ICON_NONE || size_px <= 0)
        return WASMOS_INVAL;
    if (icon & UI_ICON_SVG_BIT)
        return ctx->svg_draw ? ctx->svg_draw(ctx, icon, x, y, size_px, color, clip)
                             : WASMOS_ERR_UI_ICON_UNKNOWN;
    ui_font_face_t* face = ui_font_face(ctx, FONT_ID_ICONS, size_px);
    if (!face)
        return WASMOS_NOMEM;
    if (face->state < 0)
        return face->state;
    if (face->state != UI_FACE_READY) {
        ctx->text_misses++;
        return WASMOS_ERR_NONE;
    }
    uint8_t utf8[4];
    const int32_t n = ui_utf8_encode(icon, utf8);
    if (n <= 0)
        return WASMOS_INVAL;
    const ui_text_run_t* run = ui_text_run_get(ctx, face->handle, (const char*)utf8, n);
    if (!run)
        return WASMOS_NOMEM;
    if (run->state == UI_RUN_FAILED)
        return WASMOS_ERR_FONT_IO;
    if (run->state != UI_RUN_READY) {
        ctx->text_misses++;
        return WASMOS_ERR_NONE;
    }
    if (ctx->mapped_base)
        ui_blit_run(ctx, run, x + (size_px - run->w) / 2, y + (size_px - run->h) / 2, color, clip);
    return WASMOS_ERR_NONE;
}

int32_t ui_badge_valid(uint32_t badge) {
    return (badge & ~UI_BADGE_LINK) <= UI_BADGE_ALTERED;
}

int32_t ui_badge_glyph(ui_context_t* ctx, uint32_t icon, int32_t x, int32_t y, int32_t size_px,
                       uint32_t color, ui_rect_t clip) {
    static const int8_t ring[8][2] = {
        {-1, -1}, {0, -1}, {1, -1}, {-1, 0}, {1, 0}, {-1, 1}, {0, 1}, {1, 1}};
    const int32_t misses = ctx->text_misses;
    for (int32_t i = 0; i < 8; ++i) {
        const int32_t rc = ui_draw_icon(
            ctx, icon, x + ring[i][0], y + ring[i][1], size_px, UI_BADGE_OUTLINE, clip);
        if (rc != WASMOS_ERR_NONE || ctx->text_misses != misses)
            return rc;
    }
    return ui_draw_icon(ctx, icon, x, y, size_px, color, clip);
}

int32_t ui_draw_badge(ui_context_t* ctx, uint32_t badge, int32_t x, int32_t y, int32_t size_px,
                      ui_rect_t clip) {
    if (!ctx || size_px <= 0 || !ui_badge_valid(badge))
        return WASMOS_INVAL;
    /* The glyphs of the mark, in drawing order: a slash is drawn last, so its
     * outline cuts it out of the padlock. */
    uint32_t glyphs[2];
    uint32_t color;
    int32_t count;
    if ((badge & ~UI_BADGE_LINK) == UI_BADGE_UNVERIFIED) {
        glyphs[0] = UI_ICON_LOCK_OPEN;
        color = UI_BADGE_AMBER;
        count = 1;
    } else if ((badge & ~UI_BADGE_LINK) == UI_BADGE_ALTERED) {
        glyphs[0] = UI_ICON_LOCK;
        glyphs[1] = UI_ICON_SLASH;
        color = UI_BADGE_RED;
        count = 2;
    } else if (badge & UI_BADGE_LINK) {
        glyphs[0] = UI_ICON_ARROW_UP_RIGHT;
        color = UI_BADGE_LINK_COLOR;
        count = 1;
    } else {
        return WASMOS_ERR_NONE;
    }
    /* Every glyph is asked for once with nothing to draw into: a glyph not yet
     * fetched is queued and counted as a miss, and none is drawn this frame. */
    uint8_t* const base = ctx->mapped_base;
    const int32_t misses = ctx->text_misses;
    int32_t rc = WASMOS_ERR_NONE;
    ctx->mapped_base = NULL;
    for (int32_t i = 0; i < count; ++i) {
        const int32_t glyph_rc = ui_draw_icon(ctx, glyphs[i], x, y, size_px, color, clip);
        if (rc == WASMOS_ERR_NONE)
            rc = glyph_rc;
    }
    ctx->mapped_base = base;
    if (rc != WASMOS_ERR_NONE || ctx->text_misses != misses)
        return rc;
    for (int32_t i = 0; i < count; ++i) {
        rc = ui_badge_glyph(ctx, glyphs[i], x, y, size_px, color, clip);
        if (rc != WASMOS_ERR_NONE)
            return rc;
    }
    return WASMOS_ERR_NONE;
}

ui_rect_t ui_badge_corner(int32_t x, int32_t y, int32_t icon_px) {
    int32_t edge = (icon_px * UI_BADGE_CORNER_PERCENT) / 100;
    if (edge < UI_BADGE_MIN_PX)
        edge = UI_BADGE_MIN_PX;
    if (edge > icon_px)
        edge = icon_px;
    const ui_rect_t r = {x + icon_px - edge, y + icon_px - edge, edge, edge};
    return r;
}

int32_t ui_draw_icon_badged(ui_context_t* ctx, uint32_t icon, uint32_t badge, int32_t x, int32_t y,
                            int32_t size_px, uint32_t color, ui_rect_t clip) {
    const int32_t icon_rc = icon == UI_ICON_NONE
                                ? WASMOS_ERR_NONE
                                : ui_draw_icon(ctx, icon, x, y, size_px, color, clip);
    if (badge == UI_BADGE_NONE || size_px <= 0)
        return icon_rc;
    const ui_rect_t r = ui_badge_corner(x, y, size_px);
    int32_t badge_rc = WASMOS_ERR_NONE;
    if (badge & ~UI_BADGE_LINK)
        badge_rc = ui_draw_badge(ctx, badge & ~UI_BADGE_LINK, r.x, r.y, r.w, clip);
    if (badge & UI_BADGE_LINK) {
        const int32_t link_rc = ui_draw_badge(ctx, UI_BADGE_LINK, x, r.y, r.w, clip);
        if (badge_rc == WASMOS_ERR_NONE)
            badge_rc = link_rc;
    }
    return icon_rc != WASMOS_ERR_NONE ? icon_rc : badge_rc;
}

int32_t ui_measure_text_in(ui_context_t* ctx, const ui_font_face_t* face, const char* text) {
    const ui_text_run_t* run = ui_text_ready_in(ctx, face, text);
    return run ? run->advance : 0;
}

int32_t ui_measure_text_width(ui_context_t* ctx, const char* text) {
    return ui_measure_text_in(ctx, NULL, text);
}
