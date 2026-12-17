/* Host unit test for libui's vector icons (src/libui/include/wasmos/libui_svg.h).
 *
 * A window registers SVG and TinyVG documents as icons and draws them through
 * ui_draw_icon() like font icons. These cases pin the values registration hands
 * out, what an unparseable or unknown icon answers, and the pixels a drawn icon
 * leaves: its own colors or the caller's (UI_SVG_TINT), fitted to the size
 * asked for, clipped, and cached per size.
 *
 * libui is header-only and compiled into this binary together with nanosvg
 * (src/shared/nanosvg/nanosvg_impl.c) and the TinyVG decoder
 * (src/shared/tinyvg; its own conformance suite is test_tinyvg). Nothing here talks to a service:
 * the window is a zeroed context with a host framebuffer. */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "test_shuffle.h"

/* A small raster budget, so eviction is reachable with icons a few px wide. */
#define UI_SVG_CACHE_BYTES 1024u

#include "wasmos/libui.h"
#include "wasmos/libui_svg.h"

static int g_failures;
static int g_checks;

static void expect(int cond, const char* what) {
    g_checks++;
    if (!cond) {
        g_failures++;
        printf("[fail] %s\n", what);
    }
}

/* ---- what ui_destroy reaches ---------------------------------------------------
 * A window that was never opened sends nothing and holds no buffer; these answer
 * the failure value so a stray call cannot pass as a success. */

int32_t wasmos_ipc_send(int32_t dest, int32_t src, int32_t type, int32_t request_id, int32_t a0,
                        int32_t a1, int32_t a2, int32_t a3) {
    (void)dest, (void)src, (void)type, (void)request_id, (void)a0, (void)a1, (void)a2, (void)a3;
    expect(0, "drawing vector icons sends no message");
    return -1;
}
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
    (void)s, (void)e;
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
    (void)e, (void)b, (void)f;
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
void wasmos_sys_svc_watch_stop(wasmos_sys_svc_watch_t* watch) {
    (void)watch;
}
int32_t wasmos_sched_ticks(void) {
    return 1;
}

/* ---- the window ------------------------------------------------------------------- */

#define FB_W 32
#define FB_H 24
#define BG 0xFF000000u

static ui_context_t g_ctx;
static uint32_t g_fb[FB_W * FB_H];

static void setup(void) {
    memset(&g_ctx, 0, sizeof(g_ctx));
    for (int i = 0; i < FB_W * FB_H; ++i)
        g_fb[i] = BG;
    g_ctx.mapped_base = (uint8_t*)g_fb;
    g_ctx.width = FB_W;
    g_ctx.height = FB_H;
}

static void teardown(void) {
    g_ctx.mapped_base = NULL;
    ui_destroy(&g_ctx);
}

static ui_rect_t all(void) {
    return (ui_rect_t){0, 0, FB_W, FB_H};
}

static uint32_t at(int32_t x, int32_t y) {
    return g_fb[y * FB_W + x];
}

static int32_t reg(const char* svg, uint32_t flags, uint32_t* icon) {
    return ui_icon_register_svg(&g_ctx, svg, strlen(svg), flags, icon);
}

/* A 10 x 10 document filled red, and one 20 wide by 10 high filled blue. */
static const char* const RED_SQUARE =
    "<svg xmlns='http://www.w3.org/2000/svg' width='10' height='10'>"
    "<rect width='10' height='10' fill='#ff0000'/></svg>";
static const char* const BLUE_WIDE =
    "<svg xmlns='http://www.w3.org/2000/svg' width='20' height='10'>"
    "<rect width='20' height='10' fill='#0000ff'/></svg>";

/* The TinyVG form of RED_SQUARE: 1/1 units, RGBA8888, 16-bit range, 10 x 10,
 * one color (red); fill rectangles, flat color 0, (0,0) 10 x 10; end. */
static const uint8_t RED_SQUARE_TVG[] = {
    0x72, 0x56, 1,    0x00, 10, 0, 10, 0,  1, 0xFF, 0x00, 0x00, 0xFF, /* header, colors */
    0x02, 0x00, 0x00, 0,    0,  0, 0,  10, 0, 10,   0,    0x00,       /* rect, end */
};

/* ---- cases ------------------------------------------------------------------------- */

static void test_registration_hands_out_svg_values_in_order(void) {
    setup();
    uint32_t a = 0, b = 0;
    expect(reg(RED_SQUARE, 0, &a) == WASMOS_ERR_NONE, "a valid document registers");
    expect(reg(BLUE_WIDE, 0, &b) == WASMOS_ERR_NONE, "and a second one");
    expect(a == (UI_ICON_SVG_BIT | 0u), "the first is index 0 with the SVG bit");
    expect(b == (UI_ICON_SVG_BIT | 1u), "the second index 1");
    expect(g_ctx.svg_draw && g_ctx.svg_free, "registering installs the backend in the window");
    teardown();
    expect(!g_ctx.svg && !g_ctx.svg_draw && !g_ctx.svg_free, "ui_destroy releases it");
}

static void test_bytes_nanosvg_cannot_use_are_refused(void) {
    setup();
    uint32_t icon = 0xDEADu;
    expect(reg("not an svg at all", 0, &icon) == WASMOS_ERR_UI_SVG_INVALID,
           "text that is no SVG is SVG_INVALID");
    expect(reg("<svg xmlns='http://www.w3.org/2000/svg' width='10' height='10'/>", 0, &icon) ==
               WASMOS_ERR_UI_SVG_INVALID,
           "an SVG with no shape is SVG_INVALID");
    expect(icon == 0xDEADu, "a refused document leaves the value untouched");
    expect(ui_icon_register_svg(&g_ctx, RED_SQUARE, 0, 0, &icon) == WASMOS_INVAL,
           "an empty document is INVAL");
    uint32_t first = 0;
    expect(reg(RED_SQUARE, 0, &first) == WASMOS_ERR_NONE && first == UI_ICON_SVG_BIT,
           "refused documents take no index");
    teardown();
}

static void test_a_tinyvg_icon_shares_the_table_and_draws(void) {
    setup();
    uint32_t a = 0, b = 0;
    expect(reg(BLUE_WIDE, 0, &a) == WASMOS_ERR_NONE, "an SVG registers");
    expect(ui_icon_register_tvg(&g_ctx, RED_SQUARE_TVG, sizeof(RED_SQUARE_TVG), 0, &b) ==
               WASMOS_ERR_NONE,
           "a TinyVG document registers");
    expect(a == UI_ICON_SVG_BIT && b == (UI_ICON_SVG_BIT | 1u),
           "both formats take indices from one table");
    expect(ui_draw_icon(&g_ctx, b, 4, 2, 10, 0xFF00FF00u, all()) == WASMOS_ERR_NONE, "it draws");
    expect(at(4, 2) == 0xFFFF0000u && at(13, 11) == 0xFFFF0000u && at(8, 6) == 0xFFFF0000u,
           "its square is red");
    expect(at(3, 2) == BG && at(14, 6) == BG && at(8, 1) == BG && at(8, 12) == BG,
           "and nothing outside it is touched");
    teardown();
}

static void test_bytes_the_tinyvg_decoder_refuses_are_refused(void) {
    setup();
    uint32_t icon = 0xDEADu;
    uint8_t bad[sizeof(RED_SQUARE_TVG)];
    memcpy(bad, RED_SQUARE_TVG, sizeof(bad));
    bad[2] = 2; /* version 2 */
    expect(ui_icon_register_tvg(&g_ctx, bad, sizeof(bad), 0, &icon) == WASMOS_ERR_UI_TVG_INVALID,
           "an unsupported version is TVG_INVALID");
    expect(ui_icon_register_tvg(&g_ctx, RED_SQUARE_TVG, sizeof(RED_SQUARE_TVG) - 1, 0, &icon) ==
               WASMOS_ERR_UI_TVG_INVALID,
           "a document without its end is TVG_INVALID");
    expect(ui_icon_register_tvg(&g_ctx, RED_SQUARE_TVG, 0, 0, &icon) == WASMOS_INVAL,
           "an empty document is INVAL");
    expect(icon == 0xDEADu, "a refused document leaves the value untouched");
    uint32_t first = 0;
    expect(ui_icon_register_tvg(&g_ctx, RED_SQUARE_TVG, sizeof(RED_SQUARE_TVG), 0, &first) ==
                   WASMOS_ERR_NONE &&
               first == UI_ICON_SVG_BIT,
           "refused documents take no index");
    teardown();
}

static void test_assets_register_by_their_format(void) {
    setup();
    uint32_t icon = 0;
    expect(ui_icon_register_asset(
               &g_ctx, WASMOS_APP_ASSET_FORMAT_SVG, RED_SQUARE, strlen(RED_SQUARE), 0, &icon) ==
               WASMOS_ERR_NONE,
           "an SVG asset registers as SVG");
    expect(ui_icon_register_asset(&g_ctx,
                                  WASMOS_APP_ASSET_FORMAT_TVG,
                                  RED_SQUARE_TVG,
                                  sizeof(RED_SQUARE_TVG),
                                  0,
                                  &icon) == WASMOS_ERR_NONE,
           "a TinyVG asset registers as TinyVG");
    expect(ui_icon_register_asset(
               &g_ctx, WASMOS_APP_ASSET_FORMAT_TVG, RED_SQUARE, strlen(RED_SQUARE), 0, &icon) ==
               WASMOS_ERR_UI_TVG_INVALID,
           "SVG bytes recorded as TinyVG go to the TinyVG decoder, which refuses them");
    expect(ui_icon_register_asset(
               &g_ctx, WASMOS_APP_ASSET_FORMAT_CBOR, RED_SQUARE, strlen(RED_SQUARE), 0, &icon) ==
               WASMOS_INVAL,
           "a format that is no icon format is INVAL");
    teardown();
}

static void test_an_unregistered_value_is_unknown(void) {
    setup();
    uint32_t icon = 0;
    expect(reg(RED_SQUARE, 0, &icon) == WASMOS_ERR_NONE, "one icon registers");
    expect(ui_draw_icon(&g_ctx, UI_ICON_SVG_BIT | 1u, 0, 0, 10, 0, all()) ==
               WASMOS_ERR_UI_ICON_UNKNOWN,
           "an index past the registered ones is ICON_UNKNOWN");
    for (int i = 0; i < FB_W * FB_H; ++i)
        if (g_fb[i] != BG) {
            expect(0, "and draws nothing");
            break;
        }
    teardown();
}

static void test_an_icon_draws_its_own_colors(void) {
    setup();
    uint32_t icon = 0;
    expect(reg(RED_SQUARE, 0, &icon) == WASMOS_ERR_NONE, "the icon registers");
    expect(ui_draw_icon(&g_ctx, icon, 4, 2, 10, 0xFF00FF00u, all()) == WASMOS_ERR_NONE, "it draws");
    expect(at(4, 2) == 0xFFFF0000u && at(13, 11) == 0xFFFF0000u && at(8, 6) == 0xFFFF0000u,
           "its square is red, not the color passed");
    expect(at(3, 2) == BG && at(14, 6) == BG && at(8, 1) == BG && at(8, 12) == BG,
           "and nothing outside it is touched");
    teardown();
}

static void test_a_tinted_icon_draws_in_the_callers_color(void) {
    setup();
    uint32_t icon = 0;
    expect(reg(RED_SQUARE, UI_SVG_TINT, &icon) == WASMOS_ERR_NONE, "the icon registers tinted");
    expect(ui_draw_icon(&g_ctx, icon, 0, 0, 10, 0xFF00FF00u, all()) == WASMOS_ERR_NONE, "it draws");
    expect(at(0, 0) == 0xFF00FF00u && at(9, 9) == 0xFF00FF00u, "in the color passed");
    expect(at(10, 0) == BG, "and only inside its square");
    teardown();
}

static void test_an_icon_is_fitted_and_centred(void) {
    setup();
    uint32_t icon = 0;
    expect(reg(BLUE_WIDE, 0, &icon) == WASMOS_ERR_NONE, "the wide icon registers");
    /* 20 x 10 into a 16 square: scaled to 16 x 8, centred 4 rows down. */
    expect(ui_draw_icon(&g_ctx, icon, 0, 0, 16, 0, all()) == WASMOS_ERR_NONE, "it draws at 16");
    expect(at(0, 4) == 0xFF0000FFu && at(15, 11) == 0xFF0000FFu, "its full width is blue");
    expect(at(8, 3) == BG && at(8, 12) == BG, "the rows above and below stay untouched");
    teardown();
}

static void test_drawing_respects_the_clip(void) {
    setup();
    uint32_t icon = 0;
    expect(reg(RED_SQUARE, 0, &icon) == WASMOS_ERR_NONE, "the icon registers");
    expect(ui_draw_icon(&g_ctx, icon, 0, 0, 10, 0, (ui_rect_t){2, 3, 4, 4}) == WASMOS_ERR_NONE,
           "it draws");
    expect(at(2, 3) == 0xFFFF0000u && at(5, 6) == 0xFFFF0000u, "inside the clip it is red");
    expect(at(1, 3) == BG && at(6, 3) == BG && at(2, 2) == BG && at(2, 7) == BG,
           "outside the clip nothing changes");
    expect(ui_draw_icon(&g_ctx, icon, FB_W - 5, FB_H - 5, 10, 0, all()) == WASMOS_ERR_NONE,
           "an icon past the window's edge draws its visible part");
    expect(at(FB_W - 1, FB_H - 1) == 0xFFFF0000u, "up to the last pixel");
    teardown();
}

static void test_each_size_is_rasterized_once(void) {
    setup();
    uint32_t icon = 0;
    expect(reg(RED_SQUARE, 0, &icon) == WASMOS_ERR_NONE, "the icon registers");
    (void)ui_draw_icon(&g_ctx, icon, 0, 0, 10, 0, all());
    (void)ui_draw_icon(&g_ctx, icon, 12, 0, 10, 0, all());
    (void)ui_draw_icon(&g_ctx, icon, 0, 12, 6, 0, all());
    int rasters = 0;
    for (const ui_svg_raster_t* r = g_ctx.svg->icons[0].rasters; r; r = r->next)
        rasters++;
    expect(rasters == 2, "two sizes drawn three times keep two rasters");
    expect(at(12, 0) == 0xFFFF0000u && at(5, 17) == 0xFFFF0000u, "each draw uses its own size");
    expect(at(6, 12) == BG, "and the 6 px one stops at 6");
    teardown();
}

static int raster_count(uint32_t index) {
    int n = 0;
    for (const ui_svg_raster_t* r = g_ctx.svg->icons[index].rasters; r; r = r->next)
        n++;
    return n;
}

static void test_rasters_stay_within_the_byte_budget(void) {
    setup();
    uint32_t icon = 0;
    expect(reg(RED_SQUARE, UI_SVG_TINT, &icon) == WASMOS_ERR_NONE, "the icon registers tinted");
    (void)ui_draw_icon(&g_ctx, icon, 0, 0, 20, 0xFFFFFFFFu, all());
    (void)ui_draw_icon(&g_ctx, icon, 0, 0, 16, 0xFFFFFFFFu, all());
    (void)ui_draw_icon(&g_ctx, icon, 0, 0, 18, 0xFFFFFFFFu, all());
    expect(raster_count(0) == 3 && g_ctx.svg->bytes == 400u + 256u + 324u,
           "tinted rasters keep one byte per pixel, within the budget");
    (void)ui_draw_icon(&g_ctx, icon, 0, 0, 12, 0xFFFFFFFFu, all());
    expect(raster_count(0) == 1 && g_ctx.svg->bytes == 144u,
           "a raster that would exceed the budget replaces the cached ones");
    for (int i = 0; i < FB_W * FB_H; ++i)
        g_fb[i] = BG;
    expect(ui_draw_icon(&g_ctx, icon, 0, 0, 20, 0xFF00FF00u, all()) == WASMOS_ERR_NONE &&
               at(19, 19) == 0xFF00FF00u,
           "a dropped size draws again when next asked for");
    teardown();
}

static void test_an_oversized_icon_is_refused(void) {
    setup();
    uint32_t icon = 0;
    expect(reg(RED_SQUARE, 0, &icon) == WASMOS_ERR_NONE, "the icon registers");
    expect(ui_draw_icon(&g_ctx, icon, 0, 0, UI_SVG_MAX_PX + 1, 0, all()) == WASMOS_INVAL,
           "an edge past UI_SVG_MAX_PX is INVAL");
    expect(ui_draw_icon(&g_ctx, icon, 0, 0, 32768, 0, all()) == WASMOS_INVAL,
           "including one whose raster size wraps a 32-bit size_t");
    expect(raster_count(0) == 0, "and makes no raster");
    teardown();
}

static void test_a_window_without_pixels_still_answers(void) {
    setup();
    g_ctx.mapped_base = NULL;
    uint32_t icon = 0;
    expect(reg(RED_SQUARE, 0, &icon) == WASMOS_ERR_NONE, "the icon registers");
    expect(ui_draw_icon(&g_ctx, icon, 0, 0, 10, 0, all()) == WASMOS_ERR_NONE,
           "drawing with no surface mapped is not an error");
    expect(ui_draw_icon(&g_ctx, icon, 0, 0, 0, 0, all()) == WASMOS_INVAL, "a size of 0 is INVAL");
    teardown();
}

/* A popup's rows draw their icons in an icon column, and every label of a
 * popup with any icon starts past it. The labels themselves need the font
 * service, which this window has none of, so only the icon pixels are
 * checked; the column is checked through a row without an icon. */
static void test_menu_rows_draw_their_icons(void) {
    setup();
    uint32_t icon = 0;
    expect(reg(RED_SQUARE, 0, &icon) == WASMOS_ERR_NONE, "the icon registers");
    g_ctx.next_component_id = 1; /* as ui_open() leaves it: id 0 names no component */
    const int32_t menu = ui_component_create_menu_item(&g_ctx);
    const int32_t with = ui_menu_item_add_item(&g_ctx, menu, "Red");
    const int32_t without = ui_menu_item_add_item(&g_ctx, menu, "Plain");
    expect(menu > 0 && with > 0 && without > 0, "a menu with two rows is built");
    if (menu <= 0 || with <= 0 || without <= 0) {
        teardown();
        return;
    }
    ui_menu_item_set_icon(&g_ctx, with, icon);

    enum { PW = 160, PH = 44 };
    static uint32_t popup[PW * PH];
    ui_component_t* mi = ui_component_by_id(&g_ctx, menu);
    ui_menu_item_data_t* d = (ui_menu_item_data_t*)mi->component_data;
    d->popup_base = (uint8_t*)popup;
    d->popup_w = PW;
    d->popup_h = PH;
    ui_menu_item_popup_render(&g_ctx, mi, -1);
    const uint32_t row_bg = popup[11 * PW + 4];
    const int32_t top = (22 - UI_MENU_ICON_PX) / 2;
    expect(popup[top * PW + 8] == 0xFFFF0000u &&
               popup[(top + UI_MENU_ICON_PX - 1) * PW + 8 + UI_MENU_ICON_PX - 1] == 0xFFFF0000u,
           "the first row's icon fills the icon square at the row's left");
    expect(popup[(22 + top + 4) * PW + 12] == row_bg,
           "a row without an icon leaves the icon column empty");
    expect(g_ctx.mapped_base == (uint8_t*)g_fb && g_ctx.width == FB_W,
           "the window's own surface is restored after the popup is drawn");
    d->popup_base = NULL;
    teardown();
}

int main(void) {
    static const wasmos_test_void_case_t cases[] = {
        {"registration hands out svg values in order",
         test_registration_hands_out_svg_values_in_order},
        {"bytes nanosvg cannot use are refused", test_bytes_nanosvg_cannot_use_are_refused},
        {"a tinyvg icon shares the table and draws", test_a_tinyvg_icon_shares_the_table_and_draws},
        {"bytes the tinyvg decoder refuses are refused",
         test_bytes_the_tinyvg_decoder_refuses_are_refused},
        {"assets register by their format", test_assets_register_by_their_format},
        {"an unregistered value is unknown", test_an_unregistered_value_is_unknown},
        {"an icon draws its own colors", test_an_icon_draws_its_own_colors},
        {"a tinted icon draws in the caller's color",
         test_a_tinted_icon_draws_in_the_callers_color},
        {"an icon is fitted and centred", test_an_icon_is_fitted_and_centred},
        {"drawing respects the clip", test_drawing_respects_the_clip},
        {"each size is rasterized once", test_each_size_is_rasterized_once},
        {"a window without pixels still answers", test_a_window_without_pixels_still_answers},
        {"rasters stay within the byte budget", test_rasters_stay_within_the_byte_budget},
        {"an oversized icon is refused", test_an_oversized_icon_is_refused},
        {"menu rows draw their icons", test_menu_rows_draw_their_icons},
    };
    const uint64_t seed = wasmos_test_run_all_void(cases, (int)(sizeof(cases) / sizeof(cases[0])));
    printf("test_libui_svg: %d checks, %d failures\n", g_checks, g_failures);
    if (g_failures) {
        wasmos_test_report_seed(seed);
    }
    return g_failures == 0 ? 0 : 1;
}
