/* Host unit test for libui's text run cache (src/libui/include/wasmos/libui_text.h).
 *
 * libui draws and measures text from a cache and fetches missing runs from the
 * font service one at a time, as intents on the window's event loop, so that
 * no frame ever waits for a reply. These cases pin that contract at the
 * message level: what is sent when a run is missing, that only one request is
 * in flight, what a reply does to the cache, and that the cache stays within
 * its byte budget.
 *
 * libui (src/libui/src) is compiled straight into this binary. The font
 * service is faked: every send is recorded instead of delivered, and a case
 * answers by handing a reply to the loop's own dispatch. The scratch transfer
 * buffers are host memory pre-seeded into the context, which ui_font_ensure_buffer
 * accepts as already big enough, so no mapping is ever requested. */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "test_shuffle.h"

#include "wasmos/libui.h"

static int g_failures;
static int g_checks;

static void expect(int cond, const char* what) {
    g_checks++;
    if (!cond) {
        g_failures++;
        printf("[fail] %s\n", what);
    }
}

/* ---- the faked transport --------------------------------------------------- */

#define SENT_MAX 1024
static wasmos_ipc_message_t g_sent[SENT_MAX];
static int g_sent_count;

int32_t wasmos_ipc_send(int32_t dest, int32_t src, int32_t type, int32_t request_id, int32_t a0,
                        int32_t a1, int32_t a2, int32_t a3) {
    expect(g_sent_count < SENT_MAX, "the send record has room (raise SENT_MAX)");
    if (g_sent_count < SENT_MAX) {
        wasmos_ipc_message_t* m = &g_sent[g_sent_count++];
        memset(m, 0, sizeof(*m));
        m->type = type;
        m->source = src;
        m->destination = dest;
        m->request_id = request_id;
        m->arg0 = a0;
        m->arg1 = a1;
        m->arg2 = a2;
        m->arg3 = a3;
    }
    return 0;
}

/* Everything else libui can reach answers the failure value, so a case that
 * strayed onto one would fail rather than proceed on a fabricated success. */
int32_t wasmos_ipc_create_endpoint(void) {
    return -1;
}
int32_t wasmos_ipc_drain(int32_t endpoint) {
    (void)endpoint;
    return 0;
}
int32_t wasmos_ipc_last_field(int32_t field) {
    (void)field;
    return -1;
}
int32_t wasmos_ipc_select_create(void) {
    return -1;
}
int32_t wasmos_ipc_select_add(int32_t s, int32_t e) {
    (void)s;
    (void)e;
    return -1;
}
int32_t wasmos_ipc_select_destroy(int32_t s) {
    (void)s;
    return -1;
}
int32_t wasmos_xfer_buffer_acquire(int32_t n) {
    (void)n;
    return -1;
}
int32_t wasmos_xfer_buffer_borrow(int32_t e, int32_t b, int32_t f) {
    (void)e;
    (void)b;
    (void)f;
    return -1;
}
int32_t wasmos_xfer_buffer_map(int32_t b) {
    (void)b;
    return -1;
}
int32_t wasmos_xfer_buffer_unmap(int32_t b) {
    (void)b;
    return -1;
}
int32_t wasmos_xfer_buffer_release(int32_t b) {
    (void)b;
    return -1;
}
/* ui_destroy stops the service watches of a window that never started any. */
void wasmos_sys_svc_watch_stop(wasmos_sys_svc_watch_t* watch) {
    (void)watch;
}

/* The frame-hold clock: tests set the tick a held frame is checked at. */
static int32_t g_ticks = 1;
int32_t wasmos_sched_ticks(void) {
    return g_ticks;
}

/* ---- the context under test -------------------------------------------------- */

#define EVENT_EP 5
#define FONT_EP 7
#define FONT_HANDLE 3
#define SCRATCH_BYTES (64 * 1024)

static ui_context_t g_ctx;
static uint8_t g_text_scratch[SCRATCH_BYTES];
static uint8_t g_mask_scratch[SCRATCH_BYTES];

static void setup(void) {
    memset(&g_ctx, 0, sizeof(g_ctx));
    g_sent_count = 0;
    g_ctx.event_endpoint = EVENT_EP;
    g_ctx.font_endpoint = FONT_EP;
    g_ctx.font_handle = FONT_HANDLE;
    wasmos_sys_event_loop_init(&g_ctx.loop, EVENT_EP, 0x100);
    g_ctx.font_text_buffer_id = 1;
    g_ctx.font_text_borrow_id = 11;
    g_ctx.font_text_ptr = g_text_scratch;
    g_ctx.font_text_cap = SCRATCH_BYTES;
    g_ctx.font_mask_buffer_id = 2;
    g_ctx.font_mask_borrow_id = 12;
    g_ctx.font_mask_ptr = g_mask_scratch;
    g_ctx.font_mask_cap = SCRATCH_BYTES;
}

static void teardown(void) {
    ui_text_cache_clear(&g_ctx);
}

/* Answer the most recent request with a FONT_IPC_RESP carrying the args. */
static void reply_last(int32_t type, int32_t a0, int32_t a1, int32_t a2, int32_t a3) {
    wasmos_ipc_message_t r;
    memset(&r, 0, sizeof(r));
    r.type = type;
    r.source = FONT_EP;
    r.request_id = g_sent[g_sent_count - 1].request_id;
    r.arg0 = a0;
    r.arg1 = a1;
    r.arg2 = a2;
    r.arg3 = a3;
    wasmos_sys_event_loop_dispatch(&g_ctx.loop, &r);
}

static int32_t pack_u16(int32_t lo, int32_t hi) {
    return (int32_t)(((uint32_t)hi << 16) | ((uint32_t)lo & 0xFFFFu));
}

/* Complete the fetch in flight: MEASURE answered with a w x h run of `advance`,
 * then (for a run with ink) RASTER answered with the mask filled by `fill`. */
static void complete_fetch(int32_t w, int32_t h, int32_t advance, uint8_t fill) {
    reply_last(FONT_IPC_RESP, WASMOS_ERR_NONE, pack_u16(w, h), 0, advance);
    if (w > 0 && h > 0) {
        memset(g_mask_scratch, fill, (size_t)w * (size_t)h);
        reply_last(FONT_IPC_RESP, WASMOS_ERR_NONE, pack_u16(w, h), 0, advance);
    }
}

/* ---- cases ------------------------------------------------------------------- */

static void test_a_missing_run_is_fetched_without_waiting(void) {
    setup();
    const int32_t width = ui_measure_text_width(&g_ctx, "abc");
    expect(width == 0, "a run the cache does not hold measures 0");
    expect(g_ctx.text_misses == 1, "and counts as a miss for the frame");
    expect(g_sent_count == 1, "one request is sent");
    expect(g_sent[0].type == FONT_IPC_MEASURE_GLYPH_REQ, "it is the MEASURE");
    expect(g_sent[0].destination == FONT_EP, "to the font service");
    expect(g_sent[0].source == EVENT_EP, "from the window's endpoint");
    const font_raster_request_t* desc = (const font_raster_request_t*)g_text_scratch;
    expect(desc->handle_id == FONT_HANDLE && desc->text_len == 3, "naming the handle and run");
    expect(memcmp(g_text_scratch + sizeof(*desc), "abc", 3) == 0,
           "with the text after the descriptor");

    reply_last(FONT_IPC_RESP, WASMOS_ERR_NONE, pack_u16(6, 4), 0, 7);
    expect(g_sent_count == 2 && g_sent[1].type == FONT_IPC_RASTER_GLYPH_INTO_REQ,
           "a run with ink is rasterised next");
    memset(g_mask_scratch, 0x80, 24);
    g_ctx.dirty = 0;
    reply_last(FONT_IPC_RESP, WASMOS_ERR_NONE, pack_u16(6, 4), 0, 7);
    expect(g_ctx.dirty == 1, "a finished run marks the window dirty");

    g_ctx.text_misses = 0;
    expect(ui_measure_text_width(&g_ctx, "abc") == 7, "the next frame has its advance");
    expect(g_ctx.text_misses == 0, "and no miss");
    expect(g_sent_count == 2, "and sends nothing more");
    expect(g_ctx.text.bytes == 24, "the cache holds its 6x4 mask");
    teardown();
}

static void test_only_one_request_is_in_flight(void) {
    setup();
    (void)ui_measure_text_width(&g_ctx, "first");
    (void)ui_measure_text_width(&g_ctx, "second");
    (void)ui_measure_text_width(&g_ctx, "third");
    expect(g_sent_count == 1, "three misses send one request");
    expect(g_ctx.text_misses == 3, "and count three misses");
    complete_fetch(4, 4, 5, 1);
    expect(g_sent_count == 3, "the second run is fetched once the first is done");
    expect(g_sent[2].type == FONT_IPC_MEASURE_GLYPH_REQ, "starting with its MEASURE");
    expect(memcmp(g_text_scratch + sizeof(font_raster_request_t), "second", 6) == 0,
           "in the order the runs were missed");
    teardown();
}

static void test_a_run_without_ink_needs_no_raster(void) {
    setup();
    (void)ui_measure_text_width(&g_ctx, " ");
    reply_last(FONT_IPC_RESP, WASMOS_ERR_NONE, pack_u16(0, 0), 0, 4);
    expect(g_sent_count == 1, "no RASTER for a run with no pixels");
    g_ctx.text_misses = 0;
    expect(ui_measure_text_width(&g_ctx, " ") == 4, "its advance still counts");
    expect(g_ctx.text_misses == 0, "and it is a hit");
    teardown();
}

static void test_a_refused_run_is_not_retried(void) {
    setup();
    (void)ui_measure_text_width(&g_ctx, "bad");
    reply_last(FONT_IPC_ERROR, WASMOS_ERR_FONT_INVALID, 0, 0, 0);
    g_ctx.text_misses = 0;
    expect(ui_measure_text_width(&g_ctx, "bad") == 0, "a refused run measures 0");
    expect(g_ctx.text_misses == 0, "without counting as a miss, so no frame waits for it");
    expect(g_sent_count == 1, "and is not requested again");
    teardown();
}

static void test_ready_runs_stay_within_the_byte_budget(void) {
    setup();
    /* Each run gets a 64 x 64 mask (4 KiB); more of them than the budget holds. */
    const int runs = UI_TEXT_CACHE_BYTES / 4096 + 8;
    char name[16];
    for (int i = 0; i < runs; ++i) {
        snprintf(name, sizeof(name), "run%d", i);
        (void)ui_measure_text_width(&g_ctx, name);
        complete_fetch(64, 64, 10, (uint8_t)i);
    }
    expect(g_ctx.text.bytes <= UI_TEXT_CACHE_BYTES, "masks stay within the budget");
    const int sent = g_sent_count;
    g_ctx.text_misses = 0;
    snprintf(name, sizeof(name), "run%d", runs - 1);
    expect(ui_measure_text_width(&g_ctx, name) == 10, "the most recent run is still cached");
    expect(g_sent_count == sent, "and needs no request");
    (void)ui_measure_text_width(&g_ctx, "run0");
    expect(g_ctx.text_misses == 1, "the oldest run was evicted");
    expect(g_sent_count == sent + 1, "and is fetched again when drawn");
    teardown();
}

static void test_a_set_budget_bounds_the_cache_instead_of_the_default(void) {
    setup();
    /* Room for four 4 KiB masks; the default budget would keep all twelve. */
    ui_set_text_cache_budget(&g_ctx, 4 * 4096);
    char name[16];
    for (int i = 0; i < 12; ++i) {
        snprintf(name, sizeof(name), "small%d", i);
        (void)ui_measure_text_width(&g_ctx, name);
        complete_fetch(64, 64, 10, (uint8_t)i);
    }
    expect(g_ctx.text.bytes <= 4 * 4096, "masks stay within the set budget");
    const int sent = g_sent_count;
    g_ctx.text_misses = 0;
    (void)ui_measure_text_width(&g_ctx, "small11");
    expect(g_ctx.text_misses == 0 && g_sent_count == sent, "the most recent run is kept");
    (void)ui_measure_text_width(&g_ctx, "small0");
    expect(g_ctx.text_misses == 1, "an early run, within the default budget, was evicted");
    teardown();
}

static void test_clearing_with_a_fetch_in_flight_drops_its_answer(void) {
    setup();
    (void)ui_measure_text_width(&g_ctx, "late");
    ui_text_cache_clear(&g_ctx);
    expect(g_ctx.text.fetching == NULL, "the fetch in flight is abandoned");
    /* Its answer still matches the intent; it must find no run and do nothing. */
    reply_last(FONT_IPC_RESP, WASMOS_ERR_NONE, pack_u16(4, 4), 0, 5);
    expect(g_sent_count == 1, "and starts nothing");
    expect(g_ctx.text.bytes == 0, "the cache stays empty");
    teardown();
}

/* Regression: 2026-12-05-text-cache-clear-in-flight. A run requested after a
 * clear, while the abandoned fetch was still unanswered, was sent at once: its
 * MEASURE overwrote the scratch text buffer the font service was still reading
 * for the old request, and the old answer was then applied to the new run,
 * which drew with the abandoned run's metrics and pixels. */
static void test_a_run_requested_after_a_clear_waits_for_the_abandoned_answer(void) {
    setup();
    (void)ui_measure_text_width(&g_ctx, "old");
    ui_text_cache_clear(&g_ctx);
    (void)ui_measure_text_width(&g_ctx, "new");
    expect(g_sent_count == 1, "nothing is sent while the abandoned request is unanswered");
    expect(memcmp(g_text_scratch + sizeof(font_raster_request_t), "old", 3) == 0,
           "and the scratch buffer still holds the abandoned request");
    /* The abandoned MEASURE is answered with the old run's metrics. */
    reply_last(FONT_IPC_RESP, WASMOS_ERR_NONE, pack_u16(9, 9), 0, 99);
    expect(g_sent_count == 2 && g_sent[1].type == FONT_IPC_MEASURE_GLYPH_REQ,
           "its answer releases the new run's MEASURE");
    expect(memcmp(g_text_scratch + sizeof(font_raster_request_t), "new", 3) == 0,
           "which names the new run");
    g_ctx.text_misses = 0;
    expect(ui_measure_text_width(&g_ctx, "new") == 0, "the old metrics are not applied to it");
    expect(g_ctx.text_misses == 1, "so it is still a miss");
    complete_fetch(0, 0, 6, 0);
    expect(ui_measure_text_width(&g_ctx, "new") == 6, "its own answer gives its advance");
    teardown();
}

/* ---- icons ------------------------------------------------------------------- */

#define ICON_HANDLE 9
#define FB_W 32
#define FB_H 32
static uint32_t g_fb[FB_W * FB_H];

static void setup_fb(void) {
    memset(g_fb, 0, sizeof(g_fb));
    g_ctx.mapped_base = (uint8_t*)g_fb;
    g_ctx.width = FB_W;
    g_ctx.height = FB_H;
}

static ui_rect_t fb_clip(void) {
    ui_rect_t r = {0, 0, FB_W, FB_H};
    return r;
}

static void icon_teardown(void) {
    ui_text_cache_clear(&g_ctx);
    ui_font_faces_free(&g_ctx);
}

static void test_an_icon_opens_its_face_and_then_draws_centred(void) {
    setup();
    setup_fb();
    int32_t rc = ui_draw_icon(&g_ctx, UI_ICON_FOLDER, 4, 4, 16, 0xFFFFFFFFu, fb_clip());
    expect(rc == WASMOS_ERR_NONE, "an icon whose face is not open yet is pending, not an error");
    expect(g_ctx.text_misses == 1, "and counts as a miss for the frame");
    expect(g_sent_count == 1 && g_sent[0].type == FONT_IPC_OPEN_FONT_REQ,
           "the first icon of a size opens the icon face");
    expect(g_sent[0].arg0 == FONT_ID_ICONS && g_sent[0].arg1 == 16,
           "naming the icon font at the size asked for");

    rc = ui_draw_icon(&g_ctx, UI_ICON_FILE, 4, 4, 16, 0xFFFFFFFFu, fb_clip());
    expect(rc == WASMOS_ERR_NONE && g_sent_count == 1,
           "a second icon of that size waits for the same open");

    g_ctx.dirty = 0;
    reply_last(FONT_IPC_RESP, WASMOS_ERR_NONE, ICON_HANDLE, 0, 0);
    expect(g_ctx.dirty == 1, "an opened face marks the window dirty");

    g_ctx.text_misses = 0;
    rc = ui_draw_icon(&g_ctx, UI_ICON_FOLDER, 4, 4, 16, 0xFFFFFFFFu, fb_clip());
    expect(rc == WASMOS_ERR_NONE && g_ctx.text_misses == 1, "the glyph itself is fetched next");
    expect(g_sent_count == 2 && g_sent[1].type == FONT_IPC_MEASURE_GLYPH_REQ,
           "as a run of the icon face");
    const font_raster_request_t* desc = (const font_raster_request_t*)g_text_scratch;
    uint8_t utf8[4];
    const int32_t n = ui_utf8_encode(UI_ICON_FOLDER, utf8);
    expect(desc->handle_id == ICON_HANDLE && desc->text_len == n &&
               memcmp(g_text_scratch + sizeof(*desc), utf8, (size_t)n) == 0,
           "whose text is the icon's codepoint in UTF-8");

    complete_fetch(4, 2, 16, 0xFF);
    g_ctx.text_misses = 0;
    rc = ui_draw_icon(&g_ctx, UI_ICON_FOLDER, 4, 4, 16, 0xFFFFFFFFu, fb_clip());
    expect(rc == WASMOS_ERR_NONE && g_ctx.text_misses == 0, "a fetched icon draws");
    /* The 4x2 ink box is centred in the 16 px square at (4, 4): x 10..13, y 11..12. */
    expect(g_fb[11 * FB_W + 10] != 0 && g_fb[12 * FB_W + 13] != 0, "its ink box is centred");
    expect(g_fb[11 * FB_W + 9] == 0 && g_fb[10 * FB_W + 10] == 0 && g_fb[13 * FB_W + 13] == 0 &&
               g_fb[11 * FB_W + 14] == 0,
           "and nothing outside the box is touched");
    icon_teardown();
}

static void test_each_icon_size_is_its_own_face(void) {
    setup();
    (void)ui_draw_icon(&g_ctx, UI_ICON_FOLDER, 0, 0, 16, 0xFFFFFFFFu, fb_clip());
    (void)ui_draw_icon(&g_ctx, UI_ICON_FOLDER, 0, 0, 20, 0xFFFFFFFFu, fb_clip());
    expect(g_sent_count == 2 && g_sent[0].arg1 == 16 && g_sent[1].arg1 == 20,
           "a second size opens a second face");
    icon_teardown();
}

static void test_a_face_waits_for_the_window_font(void) {
    setup();
    g_ctx.font_handle = 0;
    int32_t rc = ui_draw_icon(&g_ctx, UI_ICON_FOLDER, 0, 0, 16, 0xFFFFFFFFu, fb_clip());
    expect(rc == WASMOS_ERR_NONE && g_sent_count == 0,
           "no face is opened before the window's font is open");
    g_ctx.font_handle = FONT_HANDLE;
    ui_font_faces_open(&g_ctx);
    expect(g_sent_count == 1 && g_sent[0].type == FONT_IPC_OPEN_FONT_REQ,
           "the window's font opening opens the faces asked for");
    icon_teardown();
}

static void test_a_refused_face_is_not_retried(void) {
    setup();
    (void)ui_draw_icon(&g_ctx, UI_ICON_FOLDER, 0, 0, 16, 0xFFFFFFFFu, fb_clip());
    reply_last(FONT_IPC_RESP, WASMOS_ERR_FONT_INVALID, 0, 0, 0);
    const int32_t rc = ui_draw_icon(&g_ctx, UI_ICON_FOLDER, 0, 0, 16, 0xFFFFFFFFu, fb_clip());
    expect(rc == WASMOS_ERR_FONT_INVALID, "a refused face reports the service's code");
    expect(g_sent_count == 1, "and is not asked for again");
    icon_teardown();
}

static void test_vector_icon_values_are_reserved(void) {
    setup();
    expect(ui_draw_icon(&g_ctx, UI_ICON_SVG_BIT | 1u, 0, 0, 16, 0xFFFFFFFFu, fb_clip()) ==
               WASMOS_ERR_UI_ICON_UNKNOWN,
           "an SVG icon value names no icon in a window that registered none");
    expect(ui_draw_icon(&g_ctx, UI_ICON_NONE, 0, 0, 16, 0xFFFFFFFFu, fb_clip()) == WASMOS_INVAL,
           "UI_ICON_NONE draws nothing");
    expect(g_sent_count == 0, "neither reaches the font service");
    icon_teardown();
}

/* ---- placement ----------------------------------------------------------------- */

static int32_t pack_s16(int32_t lo, int32_t hi) {
    return (int32_t)(((uint32_t)(hi & 0xFFFF) << 16) | ((uint32_t)lo & 0xFFFFu));
}

/* Fetch `text` as a w x h run whose ink box starts (x0, y0) from the pen on the
 * baseline, the mask filled with 0xFF. */
static void fetch_run_at(const char* text, int32_t w, int32_t h, int32_t x0, int32_t y0) {
    (void)ui_measure_text_width(&g_ctx, text);
    reply_last(FONT_IPC_RESP, WASMOS_ERR_NONE, pack_u16(w, h), pack_s16(x0, y0), w);
    memset(g_mask_scratch, 0xFF, (size_t)w * (size_t)h);
    reply_last(FONT_IPC_RESP, WASMOS_ERR_NONE, pack_u16(w, h), pack_s16(x0, y0), w);
}

/* The last framebuffer row with ink in column `x`, or -1. */
static int32_t ink_bottom(int32_t x) {
    for (int32_t y = FB_H - 1; y >= 0; --y) {
        if (g_fb[y * FB_W + x] != 0)
            return y;
    }
    return -1;
}

static int32_t ink_left(int32_t y) {
    for (int32_t x = 0; x < FB_W; ++x) {
        if (g_fb[y * FB_W + x] != 0)
            return x;
    }
    return -1;
}

static void test_runs_drawn_at_one_position_share_a_baseline(void) {
    /* Regression: 2026-12-06-text-ignores-baseline -- ui_draw_text_clip drew a
     * run's mask with its top-left at the given point, ignoring where the ink
     * starts relative to the baseline. A run of lowercase letters without
     * ascenders (ink from the x-height down) was drawn as high as one with
     * capitals, so it sat visibly above its neighbours: "apps" floated over
     * "EFI" in every list. */
    setup();
    setup_fb();
    fetch_run_at("ace", 6, 7, 0, -7);
    fetch_run_at("Ace", 6, 10, 0, -10);
    ui_draw_text_clip(&g_ctx, 2, 12, "ace", 0xFFFFFFFFu, fb_clip());
    ui_draw_text_clip(&g_ctx, 12, 12, "Ace", 0xFFFFFFFFu, fb_clip());
    expect(ink_bottom(4) >= 0 && ink_bottom(4) == ink_bottom(14),
           "both runs end on the same baseline row");
    teardown();
}

static void test_a_run_starts_at_its_left_bearing(void) {
    setup();
    setup_fb();
    fetch_run_at("(", 3, 10, 2, -10);
    ui_draw_text_clip(&g_ctx, 4, 12, "(", 0xFFFFFFFFu, fb_clip());
    const int32_t row = ink_bottom(7);
    expect(row >= 0 && ink_left(row) == 6, "the ink starts x0 to the right of the pen");
    teardown();
}

/* ---- double buffering ------------------------------------------------------------ */

#define SURF_W 8
#define SURF_H 8
#define GFX_EP 9
static uint32_t g_surface_a[SURF_W * SURF_H];
static uint32_t g_surface_b[SURF_W * SURF_H];

/* An open window with a surface pair: buffer 21 (back, drawn next) and 22
 * (front, on screen). The root panel fills it with `bg`. */
static void setup_window(uint32_t bg) {
    setup();
    memset(g_surface_a, 0, sizeof(g_surface_a));
    memset(g_surface_b, 0, sizeof(g_surface_b));
    g_ctx.gfx_endpoint = GFX_EP;
    g_ctx.window_id = 4;
    g_ctx.open_step = UI_OPEN_READY;
    g_ctx.width = SURF_W;
    g_ctx.height = SURF_H;
    g_ctx.buffer_id = 21;
    g_ctx.mapped_base = (uint8_t*)g_surface_a;
    g_ctx.front_buffer_id = 22;
    g_ctx.front_mapped = (uint8_t*)g_surface_b;
    g_ctx.next_component_id = 1;
    ui_init_component_ops();
    expect(ui_components_reserve(&g_ctx, UI_COMPONENTS_INITIAL_CAP) == 0, "the pool is reserved");
    g_ctx.root_id = ui_component_create_panel(&g_ctx);
    ui_component_t* root = ui_component_by_id(&g_ctx, g_ctx.root_id);
    root->bounds = (ui_rect_t){0, 0, SURF_W, SURF_H};
    root->bg_color = bg;
    root->border_px = 0;
    g_ctx.dirty = 1;
}

static void teardown_window(void) {
    free(g_ctx.components);
    g_ctx.components = NULL;
    ui_text_cache_clear(&g_ctx);
}

static void reply_present(int32_t status) {
    wasmos_ipc_message_t r;
    memset(&r, 0, sizeof(r));
    r.type = GFX_IPC_RESP;
    r.source = GFX_EP;
    r.request_id = g_sent[g_sent_count - 1].request_id;
    r.arg0 = status;
    wasmos_sys_event_loop_dispatch(&g_ctx.loop, &r);
}

static void test_frames_are_drawn_into_the_surface_not_on_screen(void) {
    /* Regression: 2026-12-06-libui-draws-into-the-shown-surface -- libui drew
     * every frame into the one surface the compositor shows, and the compositor
     * reads it on every composite, not only at a present: a window showed its
     * frames half drawn, and the frames held back for missing text, so it
     * flickered on every directory change and selection. */
    setup_window(0xFF112233u);
    expect(ui_loop_drain(&g_ctx) == 0, "a frame is drawn and presented");
    expect(g_surface_a[0] == 0xFF112233u, "into the back surface");
    expect(g_surface_b[0] == 0, "leaving the surface on screen untouched");
    expect(g_sent_count == 1 && g_sent[0].type == GFX_IPC_PRESENT_WINDOW && g_sent[0].arg1 == 21,
           "and the back surface is presented");
    reply_present(WASMOS_ERR_NONE);
    expect(g_ctx.buffer_id == 22 && g_ctx.mapped_base == (uint8_t*)g_surface_b,
           "once it is on screen the other surface is drawn next");
    expect(g_ctx.front_buffer_id == 21, "and the presented one is the front");

    ui_component_by_id(&g_ctx, g_ctx.root_id)->bg_color = 0xFF445566u;
    g_ctx.dirty = 1;
    expect(ui_loop_drain(&g_ctx) == 0, "the next frame is drawn");
    expect(g_surface_b[0] == 0xFF445566u && g_surface_a[0] == 0xFF112233u,
           "into the other surface, the shown one keeping its frame");
    expect(g_sent[g_sent_count - 1].arg1 == 22, "and that one is presented");
    teardown_window();
}

static void test_a_refused_present_keeps_the_surfaces(void) {
    setup_window(0xFF112233u);
    (void)ui_loop_drain(&g_ctx);
    reply_present(WASMOS_ERR_GFX_BUSY);
    expect(g_ctx.buffer_id == 21 && g_ctx.front_buffer_id == 22, "a refused present swaps nothing");
    expect(g_ctx.dirty == 1, "and the frame is drawn again");
    teardown_window();
}

static void test_a_frame_held_for_text_never_reaches_the_screen(void) {
    setup_window(0xFF112233u);
    const int32_t label = ui_component_create_label(&g_ctx);
    ui_component_set_text(&g_ctx, label, "late");
    ui_component_append_child(&g_ctx, g_ctx.root_id, label);
    g_sent_count = 0;
    g_ticks = 1;
    expect(ui_loop_drain(&g_ctx) == 0, "a frame missing text is drawn");
    int32_t presents = 0;
    for (int32_t i = 0; i < g_sent_count; ++i)
        presents += g_sent[i].type == GFX_IPC_PRESENT_WINDOW;
    expect(presents == 0, "but held back");
    expect(g_surface_b[0] == 0, "and the surface on screen does not show it");
    teardown_window();
}

static int sent_detach_of(int32_t buffer_id) {
    for (int32_t i = 0; i < g_sent_count; ++i) {
        if (g_sent[i].type == GFX_IPC_DETACH_SURFACE && g_sent[i].arg1 == buffer_id)
            return 1;
    }
    return 0;
}

static void test_destroying_mid_exchange_detaches_the_prepared_pair(void) {
    /* Regression: 2026-12-06-prepared-surfaces-released-attached -- a window
     * destroyed while its surface exchange was in flight released the
     * prepared surfaces without DETACH, though the first was already attached
     * (and the second's ATTACH could be): the compositor kept their mapping
     * slots, which come from a pool every native service shares. */
    setup_window(0xFF112233u);
    g_ctx.new_buffer_id = 31;
    g_ctx.new_back_buffer_id = 32;
    g_sent_count = 0;
    ui_destroy(&g_ctx);
    expect(sent_detach_of(31), "the attached first surface of the pair is detached");
    expect(sent_detach_of(32), "and its partner, whose ATTACH may have landed");
    expect(sent_detach_of(21) && sent_detach_of(22), "as are the window's own surfaces");
}

int main(void) {
    static const wasmos_test_void_case_t cases[] = {
        {"a missing run is fetched without waiting", test_a_missing_run_is_fetched_without_waiting},
        {"only one request is in flight", test_only_one_request_is_in_flight},
        {"a run without ink needs no raster", test_a_run_without_ink_needs_no_raster},
        {"a refused run is not retried", test_a_refused_run_is_not_retried},
        {"ready runs stay within the byte budget", test_ready_runs_stay_within_the_byte_budget},
        {"a set budget bounds the cache instead of the default",
         test_a_set_budget_bounds_the_cache_instead_of_the_default},
        {"clearing with a fetch in flight drops its answer",
         test_clearing_with_a_fetch_in_flight_drops_its_answer},
        {"a run requested after a clear waits for the abandoned answer",
         test_a_run_requested_after_a_clear_waits_for_the_abandoned_answer},
        {"an icon opens its face and then draws centred",
         test_an_icon_opens_its_face_and_then_draws_centred},
        {"each icon size is its own face", test_each_icon_size_is_its_own_face},
        {"a face waits for the window font", test_a_face_waits_for_the_window_font},
        {"a refused face is not retried", test_a_refused_face_is_not_retried},
        {"vector icon values are reserved", test_vector_icon_values_are_reserved},
        {"runs drawn at one position share a baseline",
         test_runs_drawn_at_one_position_share_a_baseline},
        {"a run starts at its left bearing", test_a_run_starts_at_its_left_bearing},
        {"frames are drawn into the surface not on screen",
         test_frames_are_drawn_into_the_surface_not_on_screen},
        {"a refused present keeps the surfaces", test_a_refused_present_keeps_the_surfaces},
        {"a frame held for text never reaches the screen",
         test_a_frame_held_for_text_never_reaches_the_screen},
        {"destroying mid exchange detaches the prepared pair",
         test_destroying_mid_exchange_detaches_the_prepared_pair},
    };
    const uint64_t seed = wasmos_test_run_all_void(cases, (int)(sizeof(cases) / sizeof(cases[0])));
    printf("test_libui_text_cache: %d checks, %d failures\n", g_checks, g_failures);
    if (g_failures) {
        wasmos_test_report_seed(seed);
    }
    return g_failures == 0 ? 0 : 1;
}
