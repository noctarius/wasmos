/* Host unit test for libvg (src/libvg/include/wasmos/libvg.h), the SVG and
 * TinyVG images libvg.wlp exports to every language.
 *
 * These cases pin the header's contract: the size an SVG document reports,
 * the pixels a raster holds (cleared to transparent, then the image fitted and
 * centred, RGBA not premultiplied), that a TinyVG document of the same drawing rasterizes
 * the same, and the packed code each refusal answers.
 *
 * libvg.c is compiled into this binary with nanosvg (src/shared/nanosvg) and
 * the TinyVG decoder; the encoder (test_tinyvg's subject) makes the TinyVG
 * document from the parsed SVG. */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "nanosvg.h"
#include "test_shuffle.h"
#include "tinyvg.h"
#include "wasmos/api.h"
#include "wasmos/libvg.h"

static int g_failures;
static int g_checks;

static void expect(int cond, const char* what) {
    g_checks++;
    if (!cond) {
        g_failures++;
        printf("[fail] %s\n", what);
    }
}

/* An 8 x 4 opaque red rectangle. */
static const char k_rect[] = "<svg xmlns='http://www.w3.org/2000/svg' width='8' height='4'>"
                             "<rect width='8' height='4' fill='#ff0000'/></svg>";

static const uint8_t* pixel(const uint8_t* rgba, uint32_t stride, uint32_t x, uint32_t y) {
    return rgba + (size_t)y * stride + (size_t)x * 4u;
}

static int is_red(const uint8_t* px) {
    return px[0] == 255 && px[1] == 0 && px[2] == 0 && px[3] == 255;
}

/* Transparent: the color of a transparent pixel is unspecified (libvg.h). */
static int is_clear(const uint8_t* px) {
    return px[3] == 0;
}

static void test_an_svg_reports_its_size(void) {
    wasmos_vg_t* image = NULL;
    float w = 0.0f, h = 0.0f;
    expect(wasmos_vg_parse_svg(k_rect, sizeof(k_rect) - 1u, &image) == WASMOS_ERR_NONE, "parse");
    expect(wasmos_vg_size(image, &w, &h) == WASMOS_ERR_NONE && w == 8.0f && h == 4.0f,
           "8 x 4 at 96 DPI");
    wasmos_vg_free(image);
}

static void test_a_raster_is_cleared_fitted_and_centred(void) {
    wasmos_vg_t* image = NULL;
    wasmos_vg_parse_svg(k_rect, sizeof(k_rect) - 1u, &image);
    /* An 8 x 8 raster with 4 bytes of padding per row, all of it dirty. */
    enum { W = 8, H = 8, STRIDE = W * 4 + 4 };
    uint8_t rgba[STRIDE * H];
    memset(rgba, 0x5a, sizeof(rgba));
    expect(wasmos_vg_rasterize(image, W, H, rgba, STRIDE) == WASMOS_ERR_NONE, "rasterize");
    int rows_ok = 1;
    for (uint32_t y = 0; y < H; ++y) {
        for (uint32_t x = 0; x < W; ++x) {
            const uint8_t* px = pixel(rgba, STRIDE, x, y);
            /* Scale min(8/8, 8/4) = 1: the 4 rows fill y 2..5. */
            int want_red = y >= 2u && y < 6u;
            if (want_red ? !is_red(px) : !is_clear(px)) {
                rows_ok = 0;
            }
        }
        if (rgba[y * STRIDE + W * 4] != 0x5a) {
            rows_ok = 0;
        }
    }
    expect(rows_ok, "rows 2-5 red, the others clear, the row padding untouched");

    /* 16 x 8: scaled by 2 to fill the raster. */
    static uint8_t big[16 * 8 * 4];
    expect(wasmos_vg_rasterize(image, 16u, 8u, big, 16u * 4u) == WASMOS_ERR_NONE, "rasterize 16x8");
    expect(is_red(pixel(big, 64u, 0u, 0u)) && is_red(pixel(big, 64u, 15u, 7u)),
           "an image scaled up fills its raster");
    wasmos_vg_free(image);
}

static void test_a_tinyvg_document_draws_the_same(void) {
    char* text = (char*)malloc(sizeof(k_rect));
    memcpy(text, k_rect, sizeof(k_rect));
    NSVGimage* svg = nsvgParse(text, "px", 96.0f);
    free(text);
    uint8_t* tvg = NULL;
    size_t tvg_len = 0;
    expect(svg && tvg_encode(svg, &tvg, &tvg_len, NULL) == TVG_OK, "encode the rectangle");
    nsvgDelete(svg);

    wasmos_vg_t* image = NULL;
    float w = 0.0f, h = 0.0f;
    expect(wasmos_vg_parse_tvg(tvg, (uint32_t)tvg_len, &image) == WASMOS_ERR_NONE, "parse tvg");
    expect(wasmos_vg_size(image, &w, &h) == WASMOS_ERR_NONE && w == 8.0f && h == 4.0f,
           "the tvg is 8 x 4");
    uint8_t rgba[8 * 4 * 4];
    expect(wasmos_vg_rasterize(image, 8u, 4u, rgba, 32u) == WASMOS_ERR_NONE, "rasterize tvg");
    expect(is_red(pixel(rgba, 32u, 0u, 0u)) && is_red(pixel(rgba, 32u, 7u, 3u)), "all red");
    wasmos_vg_free(image);

    expect(wasmos_vg_parse_tvg(tvg, 4u, &image) == WASMOS_ERR_VG_TVG_INVALID,
           "a truncated tvg is refused");
    expect(image == NULL, "and hands out no image");
    free(tvg);
}

static void test_documents_that_draw_nothing_are_refused(void) {
    static const char empty_svg[] =
        "<svg xmlns='http://www.w3.org/2000/svg' width='8' height='8'/>";
    static const char not_svg[] = "plain text";
    static const uint8_t not_tvg[] = {'n', 'o', 't', ' ', 't', 'v', 'g', '!'};
    wasmos_vg_t* image = NULL;
    expect(wasmos_vg_parse_svg(empty_svg, sizeof(empty_svg) - 1u, &image) ==
               WASMOS_ERR_VG_SVG_INVALID,
           "an svg without shapes");
    expect(wasmos_vg_parse_svg(not_svg, sizeof(not_svg) - 1u, &image) == WASMOS_ERR_VG_SVG_INVALID,
           "text that is no svg");
    expect(wasmos_vg_parse_tvg(not_tvg, sizeof(not_tvg), &image) == WASMOS_ERR_VG_TVG_INVALID,
           "bytes that are no tvg");
    expect(wasmos_vg_parse_svg(k_rect, 0u, &image) == WASMOS_INVAL, "an empty document");
    expect(wasmos_vg_parse_svg(NULL, 4u, &image) == WASMOS_INVAL, "a NULL document");
    expect(image == NULL, "no image is handed out");
    wasmos_vg_free(NULL);
}

static void test_a_raster_size_out_of_range_is_refused(void) {
    wasmos_vg_t* image = NULL;
    wasmos_vg_parse_svg(k_rect, sizeof(k_rect) - 1u, &image);
    uint8_t rgba[8 * 4 * 4];
    expect(wasmos_vg_rasterize(image, 0u, 4u, rgba, 32u) == WASMOS_ERR_VG_SIZE, "a width of 0");
    expect(wasmos_vg_rasterize(image, 8u, 0u, rgba, 32u) == WASMOS_ERR_VG_SIZE, "a height of 0");
    expect(wasmos_vg_rasterize(image, WASMOS_VG_MAX_PX + 1u, 1u, rgba, 32u) == WASMOS_ERR_VG_SIZE,
           "an edge past WASMOS_VG_MAX_PX");
    expect(wasmos_vg_rasterize(image, 8u, 4u, rgba, 31u) == WASMOS_ERR_VG_SIZE,
           "a stride below width * 4");
    expect(wasmos_vg_rasterize(image, 8u, 4u, NULL, 32u) == WASMOS_INVAL, "no pixels");
    wasmos_vg_free(image);
}

int main(void) {
    static const wasmos_test_void_case_t cases[] = {
        {"an svg reports its size", test_an_svg_reports_its_size},
        {"a raster is cleared, fitted and centred", test_a_raster_is_cleared_fitted_and_centred},
        {"a tinyvg document draws the same", test_a_tinyvg_document_draws_the_same},
        {"documents that draw nothing are refused", test_documents_that_draw_nothing_are_refused},
        {"a raster size out of range is refused", test_a_raster_size_out_of_range_is_refused},
    };
    const uint64_t seed = wasmos_test_run_all_void(cases, (int)(sizeof(cases) / sizeof(cases[0])));
    printf("test_libvg: %d checks, %d failures\n", g_checks, g_failures);
    if (g_failures) {
        wasmos_test_report_seed(seed);
    }
    return g_failures == 0 ? 0 : 1;
}
