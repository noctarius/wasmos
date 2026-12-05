#ifndef WASMOS_LIBUI_TEXT_H
#define WASMOS_LIBUI_TEXT_H

/* libui_text.h - text without blocking: the run cache and its fetch pipeline.
 *
 * Layout and render never wait for the font service. Every text run a frame
 * draws or measures is looked up in the context's run cache (ui_text_cache_t),
 * keyed by (font handle, UTF-8 string). A ready run draws from its own copy of
 * the coverage mask; a run the cache does not hold yet is queued, counted as a
 * miss for the frame (ctx->text_misses), and drawn as nothing, with width 0.
 *
 * The queue is fetched one run at a time through the context's two scratch
 * transfer buffers, which this client owns and lends the font service (the
 * text buffer READ, the mask buffer WRITE): FONT_IPC_MEASURE_GLYPH_REQ, then,
 * for a run with ink, FONT_IPC_RASTER_GLYPH_INTO_REQ. Each request is an intent
 * on the context's loop, and its answer sends the next; one in flight at a time
 * because both requests name the same buffers. A finished run marks the window
 * dirty, so the next frame lays out and draws with it.
 *
 * Ready runs are kept in least-recently-drawn order and evicted from the old
 * end once their masks exceed UI_TEXT_CACHE_BYTES; an evicted run is simply
 * fetched again the next time it is drawn. A run the service refused stays
 * FAILED (drawn as nothing) rather than being retried every frame.
 *
 * Included by libui.h after ui_font_ensure_buffer and ui_blend_u8. */

/* FNV-1a over the handle and the bytes of the run. */
static inline uint32_t ui_text_hash(int32_t handle, const char* text, int32_t len) {
    uint32_t h = 2166136261u;
    for (int32_t i = 0; i < 4; ++i) {
        h = (h ^ (((uint32_t)handle >> (i * 8)) & 0xFFu)) * 16777619u;
    }
    for (int32_t i = 0; i < len; ++i) {
        h = (h ^ (uint8_t)text[i]) * 16777619u;
    }
    return h;
}

/* Unlink `run` from the doubly linked list (head, tail) it is on. */
static inline void ui_text_list_remove(ui_text_run_t** head, ui_text_run_t** tail,
                                       ui_text_run_t* run) {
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

static inline void ui_text_list_push_front(ui_text_run_t** head, ui_text_run_t** tail,
                                           ui_text_run_t* run) {
    run->prev = NULL;
    run->next = *head;
    if (*head)
        (*head)->prev = run;
    else
        *tail = run;
    *head = run;
}

static inline void ui_text_list_push_back(ui_text_run_t** head, ui_text_run_t** tail,
                                          ui_text_run_t* run) {
    run->next = NULL;
    run->prev = *tail;
    if (*tail)
        (*tail)->next = run;
    else
        *head = run;
    *tail = run;
}

/* Remove `run` from the cache entirely and free it. The run must not be the one
 * being fetched. */
static inline void ui_text_run_free(ui_text_cache_t* cache, ui_text_run_t* run) {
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

/* Evict least recently drawn runs until the masks fit UI_TEXT_CACHE_BYTES. */
static inline void ui_text_evict(ui_text_cache_t* cache) {
    while (cache->bytes > UI_TEXT_CACHE_BYTES && cache->lru_tail) {
        ui_text_run_free(cache, cache->lru_tail);
    }
}

static inline void ui_text_pump(ui_context_t* ctx);

/* The run being fetched is settled (ready or failed): move it to the LRU list,
 * redraw, and fetch the next queued run. */
static inline void ui_text_fetch_done(ui_context_t* ctx, ui_run_state_t state) {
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

/* The answer to a request whose run was abandoned by ui_text_cache_clear():
 * dropped, and the scratch buffers are free for the next queued run. */
static inline void ui_text_abandoned_answered(ui_context_t* ctx) {
    ctx->text.busy = 0;
    ui_text_pump(ctx);
}

static inline void ui_text_on_raster(void* user, const wasmos_ipc_message_t* reply) {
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

static inline void ui_text_on_measure(void* user, const wasmos_ipc_message_t* reply) {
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
    if (wasmos_sys_intent_send(&ctx->loop,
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

/* Start fetching the oldest queued run, unless a request is in flight or the
 * font is not open yet. */
static inline void ui_text_pump(ui_context_t* ctx) {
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
    if (wasmos_sys_intent_send(&ctx->loop,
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

/* The cached run for `text` (the first `len` bytes) at font `handle`, queued
 * for fetching when the cache does not hold it; NULL only when memory runs out.
 * A ready run becomes the most recently drawn. */
static inline ui_text_run_t* ui_text_run_get(ui_context_t* ctx, int32_t handle, const char* text,
                                             int32_t len) {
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

/* The ready run for `text` at the context's font, or NULL after counting a
 * miss for the frame being rendered. */
static inline const ui_text_run_t* ui_text_ready(ui_context_t* ctx, const char* text) {
    if (!ctx || !text)
        return NULL;
    const int32_t len = (int32_t)strlen(text);
    if (len <= 0)
        return NULL;
    const ui_text_run_t* run = ui_text_run_get(ctx, ctx->font_handle, text, len);
    if (run && run->state == UI_RUN_READY)
        return run;
    if (!run || run->state != UI_RUN_FAILED)
        ctx->text_misses++;
    return NULL;
}

/* Free every run and empty the cache. Every run, queued, in flight or ready,
 * is on a hash chain, so freeing the chains frees them all. A fetch in flight
 * is abandoned: its answer finds no run and is dropped, and the cache stays
 * busy until then, so a run queued meanwhile is not sent over scratch buffers
 * the service may still be using. */
static inline void ui_text_cache_clear(ui_context_t* ctx) {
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

/* Draw `text` into ctx->mapped_base with its top-left at (x, y), alpha-blended
 * with `color` through the run's coverage mask and clipped to both `clip` and
 * the context's width/height. A run the cache does not hold yet draws nothing
 * this frame (and is counted in ctx->text_misses).
 *
 * The destination is always ctx->mapped_base at ctx->width x ctx->height, never
 * a caller-supplied surface — painting into a different framebuffer means
 * temporarily repointing those three fields (ui_menu_item_popup_render() does
 * exactly that). */
static inline void ui_draw_text_clip(ui_context_t* ctx, int32_t x, int32_t y, const char* text,
                                     uint32_t color, ui_rect_t clip) {
    if (!ctx || !ctx->mapped_base)
        return;
    const ui_text_run_t* run = ui_text_ready(ctx, text);
    if (!run || !run->mask)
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

/* Advance width of `text` in pixels, for centring and caret placement: 0 for an
 * empty string, a refused run, and a run the cache does not hold yet (counted in
 * ctx->text_misses; the frame that has it lays out again). */
static inline int32_t ui_measure_text_width(ui_context_t* ctx, const char* text) {
    const ui_text_run_t* run = ui_text_ready(ctx, text);
    return run ? run->advance : 0;
}

#endif /* WASMOS_LIBUI_TEXT_H */
