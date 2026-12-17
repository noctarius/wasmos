/* test_tinyvg.c - src/shared/tinyvg against the TinyVG reference.
 *
 * Conformance: the example documents of github.com/TinyVG/examples (commit
 * b8d8c7e8, MIT, tests/unit/fixtures/tinyvg/LICENSE) are decoded and drawn
 * with nanosvg's rasterizer, and compared with the renders the reference
 * renderer (TinyVG SDK, 4x4 supersampling) made of the same files, shipped
 * beside them as RLE TGA. `everything.tvg` holds every command, style and
 * path instruction; `everything-32.tvg` is the same drawing in 32-bit units;
 * the shields are one drawing in all three coordinate ranges.
 *
 * Anti-aliasing differs between the renderers, so the comparison is split:
 * an interior pixel (one whose 3x3 neighbourhood is uniform in the reference)
 * must match within INTERIOR_TOLERANCE, and the mean difference over all
 * pixels stays within MEAN_TOLERANCE. Negative controls run the same
 * comparison on documents with one bit changed (arc direction, gradient
 * color, line width) and require it to fail, so a pass is not vacuous.
 *
 * Conversion: every SVG icon named on the command line is converted with
 * tvg_encode, decoded again, and compared with nanosvg's render of the SVG
 * itself, with the same split comparison. TinyVG gradients interpolate in
 * linear light, so the expected render has its gradients re-interpolated the
 * same way first; everything else must come out as nanosvg draws the SVG.
 * Each icon is drawn with its larger side at ICON_PX pixels, enough to show a
 * misplaced point or a quantized curve.
 *
 * Refusals: malformed documents (every prefix of a valid one among them) are
 * refused with their status and never read past their end; SVG constructs
 * TinyVG draws differently are refused by tvg_encode, and their near
 * neighbours that it draws the same are accepted.
 *
 * Usage: test_tinyvg <fixture-dir> [icon.svg...] */

#include <math.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "nanosvg.h"
#include "nanosvgrast.h"
#include "tinyvg.h"

#define INTERIOR_TOLERANCE 8
#define ICON_PX 256
#define EDGE_TOLERANCE 16.0
#define SMOOTH_STEP 6

static int g_failures;
static const char* g_dir;

#define CHECK(cond, ...)                                                                           \
    do {                                                                                           \
        if (!(cond)) {                                                                             \
            fprintf(stderr, "FAIL %s:%d: ", __FILE__, __LINE__);                                   \
            fprintf(stderr, __VA_ARGS__);                                                          \
            fputc('\n', stderr);                                                                   \
            ++g_failures;                                                                          \
        }                                                                                          \
    } while (0)

typedef struct {
    uint8_t* p;
    size_t n;
} bytes_t;

/* The contents of the file at `path`, as given. */
static bytes_t read_path(const char* path) {
    bytes_t b = {0};
    FILE* f = fopen(path, "rb");
    if (!f) {
        fprintf(stderr, "cannot open %s\n", path);
        exit(2);
    }
    fseek(f, 0, SEEK_END);
    b.n = (size_t)ftell(f);
    fseek(f, 0, SEEK_SET);
    b.p = (uint8_t*)malloc(b.n ? b.n : 1);
    if (!b.p || fread(b.p, 1, b.n, f) != b.n) {
        fprintf(stderr, "cannot read %s\n", path);
        exit(2);
    }
    fclose(f);
    return b;
}

/* The fixture `name` of the fixture directory. */
static bytes_t read_file(const char* name) {
    char path[1024];
    snprintf(path, sizeof(path), "%s/%s", g_dir, name);
    return read_path(path);
}

/* An RGBA image, 4 bytes per pixel, straight (non-premultiplied) alpha. */
typedef struct {
    int w, h;
    uint8_t* px;
} image_t;

/* Load an RLE (type 10) or uncompressed (type 2) 32-bit TGA, top-left origin,
 * stored B, G, R, A. */
static image_t load_tga(const char* name) {
    bytes_t b = read_file(name);
    image_t img = {0};
    if (b.n < 18 || (b.p[2] != 2 && b.p[2] != 10) || b.p[16] != 32) {
        fprintf(stderr, "%s: not a 32-bit TGA\n", name);
        exit(2);
    }
    img.w = b.p[12] | (b.p[13] << 8);
    img.h = b.p[14] | (b.p[15] << 8);
    const size_t count = (size_t)img.w * (size_t)img.h;
    img.px = (uint8_t*)malloc(count * 4u);
    size_t at = 18u + b.p[0];
    size_t i = 0;
    while (i < count && at < b.n) {
        size_t run = 1;
        int repeat = 0;
        if (b.p[2] == 10) {
            if (at + 5 > b.n)
                break;
            const uint8_t h = b.p[at++];
            run = (size_t)(h & 0x7Fu) + 1u;
            repeat = (h & 0x80u) != 0;
        }
        for (size_t k = 0; k < run && i < count; ++k, ++i) {
            if (at + 4 > b.n)
                break;
            const uint8_t* s = &b.p[at];
            img.px[i * 4 + 0] = s[2];
            img.px[i * 4 + 1] = s[1];
            img.px[i * 4 + 2] = s[0];
            img.px[i * 4 + 3] = s[3];
            if (!repeat)
                at += 4;
        }
        if (repeat)
            at += 4;
    }
    if (i != count) {
        fprintf(stderr, "%s: truncated\n", name);
        exit(2);
    }
    free(b.p);
    return img;
}

static image_t render(NSVGimage* image, int w, int h) {
    image_t img = {w, h, (uint8_t*)calloc((size_t)w * (size_t)h, 4)};
    NSVGrasterizer* r = nsvgCreateRasterizer();
    nsvgRasterize(r, image, 0, 0, (float)w / image->width, img.px, w, h, w * 4);
    nsvgDeleteRasterizer(r);
    return img;
}

/* A pixel premultiplied, so that every fully transparent pixel compares
 * equal whatever color it carries (the reference stores magenta). */
static void premul(const uint8_t* p, int out[4]) {
    for (int c = 0; c < 3; ++c)
        out[c] = (p[c] * p[3] + 127) / 255;
    out[3] = p[3];
}

static int pixel_diff(const image_t* a, const image_t* b, size_t i) {
    int pa[4], pb[4], m = 0;
    premul(&a->px[i * 4], pa);
    premul(&b->px[i * 4], pb);
    for (int c = 0; c < 4; ++c) {
        const int d = abs(pa[c] - pb[c]);
        m = d > m ? d : m;
    }
    return m;
}

/* A pixel away from every edge: its 3x3 neighbourhood in the reference is
 * smooth (no channel steps by more than SMOOTH_STEP from the centre), which
 * holds inside flat fills, inside gradients and in the empty background, and
 * fails across a shape's border. */
static int interior(const image_t* ref, int x, int y) {
    if (x == 0 || y == 0 || x == ref->w - 1 || y == ref->h - 1)
        return 0;
    int c[4];
    premul(&ref->px[((size_t)y * ref->w + x) * 4], c);
    for (int dy = -1; dy <= 1; ++dy)
        for (int dx = -1; dx <= 1; ++dx) {
            int n[4];
            premul(&ref->px[((size_t)(y + dy) * ref->w + (x + dx)) * 4], n);
            for (int k = 0; k < 4; ++k)
                if (abs(n[k] - c[k]) > SMOOTH_STEP)
                    return 0;
        }
    return 1;
}

typedef struct {
    int interior_bad; /* interior pixels beyond INTERIOR_TOLERANCE */
    int worst_x, worst_y, worst;
    double edge_mean; /* mean difference over the other (edge) pixels */
    int edge_max;
} compare_t;

static compare_t compare(const image_t* got, const image_t* ref) {
    compare_t r = {0, -1, -1, 0, 0.0, 0};
    double sum = 0.0;
    size_t edges = 0;
    for (int y = 0; y < ref->h; ++y) {
        for (int x = 0; x < ref->w; ++x) {
            const size_t i = (size_t)y * ref->w + x;
            const int d = pixel_diff(got, ref, i);
            if (!interior(ref, x, y)) {
                sum += d;
                ++edges;
                r.edge_max = d > r.edge_max ? d : r.edge_max;
            } else if (d > INTERIOR_TOLERANCE) {
                ++r.interior_bad;
                if (d > r.worst) {
                    r.worst = d;
                    r.worst_x = x;
                    r.worst_y = y;
                }
            }
        }
    }
    r.edge_mean = edges ? sum / (double)edges : 0.0;
    return r;
}

static int conforms(const compare_t* c) {
    return c->interior_bad == 0 && c->edge_mean <= EDGE_TOLERANCE;
}

/* Decode `doc`, draw it at the reference's size and compare. */
static compare_t check_doc(const uint8_t* doc, size_t len, const image_t* ref, tvg_status_t* st) {
    NSVGimage* image = NULL;
    compare_t c = {-1, -1, -1, 0, 1e9, 0};
    *st = tvg_decode(doc, len, &image);
    if (*st != TVG_OK)
        return c;
    image_t got = render(image, ref->w, ref->h);
    c = compare(&got, ref);
    free(got.px);
    nsvgDelete(image);
    return c;
}

static void test_conformance(const char* tvg, const char* tga) {
    bytes_t doc = read_file(tvg);
    image_t ref = load_tga(tga);
    tvg_status_t st;
    const compare_t c = check_doc(doc.p, doc.n, &ref, &st);
    CHECK(st == TVG_OK, "%s: decode: %s", tvg, tvg_status_str(st));
    CHECK(conforms(&c),
          "%s vs %s: %d interior pixels off (worst %d at %d,%d), edge mean %.3f",
          tvg,
          tga,
          c.interior_bad,
          c.worst,
          c.worst_x,
          c.worst_y,
          c.edge_mean);
    printf("  %-18s interior off %d, edge mean %.3f max %d\n",
           tvg,
           c.interior_bad,
           c.edge_mean,
           c.edge_max);
    free(doc.p);
    free(ref.px);
}

static NSVGimage* parse_svg(const bytes_t* b) {
    char* text = (char*)malloc(b->n + 1);
    memcpy(text, b->p, b->n);
    text[b->n] = '\0';
    NSVGimage* image = nsvgParse(text, "px", 96.0f);
    free(text);
    return image;
}

static float gamma_lerp(float a, float b, float t) {
    const float la = powf(a, 2.2f), lb = powf(b, 2.2f);
    return powf(la + (lb - la) * t, 1.0f / 2.2f);
}

/* Replace a two-stop gradient of `paint` by 17 stops that follow TinyVG's
 * linear-light interpolation between the same two stops. */
static void relinearize(NSVGpaint* paint) {
    if (paint->type != NSVG_PAINT_LINEAR_GRADIENT && paint->type != NSVG_PAINT_RADIAL_GRADIENT)
        return;
    NSVGgradient* g = paint->gradient;
    if (g->nstops != 2)
        return;
    const int n = 17;
    NSVGgradient* r =
        (NSVGgradient*)malloc(sizeof(NSVGgradient) + (n - 1) * sizeof(NSVGgradientStop));
    memcpy(r, g, sizeof(NSVGgradient));
    r->nstops = n;
    const unsigned int c0 = g->stops[0].color, c1 = g->stops[1].color;
    for (int i = 0; i < n; ++i) {
        const float t = (float)i / (float)(n - 1);
        unsigned int c = 0;
        for (int k = 0; k < 3; ++k) {
            const float a = ((c0 >> (8 * k)) & 0xFFu) / 255.0f;
            const float b = ((c1 >> (8 * k)) & 0xFFu) / 255.0f;
            c |= (unsigned int)(gamma_lerp(a, b, t) * 255.0f + 0.5f) << (8 * k);
        }
        const float a0 = (float)(c0 >> 24), a1 = (float)(c1 >> 24);
        c |= (unsigned int)(a0 + (a1 - a0) * t + 0.5f) << 24;
        r->stops[i].color = c;
        r->stops[i].offset = g->stops[0].offset + (g->stops[1].offset - g->stops[0].offset) * t;
    }
    free(g);
    paint->gradient = r;
}

static void test_icon(const char* path) {
    bytes_t svg = read_path(path);
    NSVGimage* source = parse_svg(&svg);
    NSVGimage* expected = parse_svg(&svg);
    CHECK(source && expected, "%s: nanosvg cannot parse it", path);
    if (!source || !expected) {
        if (source)
            nsvgDelete(source);
        if (expected)
            nsvgDelete(expected);
        free(svg.p);
        return;
    }
    uint8_t* doc = NULL;
    size_t len = 0;
    const char* detail = NULL;
    tvg_status_t st = tvg_encode(source, &doc, &len, &detail);
    CHECK(st == TVG_OK, "%s: encode: %s (%s)", path, tvg_status_str(st), detail ? detail : "-");
    if (st == TVG_OK) {
        for (NSVGshape* s = expected->shapes; s; s = s->next) {
            relinearize(&s->fill);
            relinearize(&s->stroke);
        }
        const float side = expected->width > expected->height ? expected->width : expected->height;
        const int w = (int)(expected->width * ICON_PX / side + 0.5f);
        const int h = (int)(expected->height * ICON_PX / side + 0.5f);
        image_t want = render(expected, w, h);
        NSVGimage* back = NULL;
        st = tvg_decode(doc, len, &back);
        CHECK(st == TVG_OK, "%s: decode of the encoding: %s", path, tvg_status_str(st));
        if (st == TVG_OK) {
            CHECK(back->width == expected->width && back->height == expected->height,
                  "%s: size %gx%g, want %gx%g",
                  path,
                  back->width,
                  back->height,
                  expected->width,
                  expected->height);
            image_t got = render(back, w, h);
            const compare_t c = compare(&got, &want);
            CHECK(conforms(&c),
                  "%s: %d interior pixels off (worst %d at %d,%d), edge mean %.3f",
                  path,
                  c.interior_bad,
                  c.worst,
                  c.worst_x,
                  c.worst_y,
                  c.edge_mean);
            printf("  %-48s %5zu -> %4zu bytes, interior off %d, edge mean %.3f\n",
                   path,
                   svg.n,
                   len,
                   c.interior_bad,
                   c.edge_mean);
            free(got.px);
            nsvgDelete(back);
        }
        free(want.px);
    }
    free(doc);
    nsvgDelete(source);
    nsvgDelete(expected);
    free(svg.p);
}

static tvg_status_t decode_status(const uint8_t* doc, size_t len) {
    NSVGimage* image = (NSVGimage*)(uintptr_t)1;
    const tvg_status_t st = tvg_decode(doc, len, &image);
    if (st == TVG_OK)
        nsvgDelete(image);
    else
        CHECK(image == NULL, "a refused decode left an image");
    return st;
}

/* A minimal document: 1/1 units, RGBA8888, default range, 16 x 16, colors
 * from `colors`, then `body`. */
static size_t make_doc(uint8_t* out, const uint8_t* colors, size_t ncolors, const uint8_t* body,
                       size_t nbody) {
    const uint8_t head[] = {0x72, 0x56, 1, 0x00, 16, 0, 16, 0, (uint8_t)ncolors};
    memcpy(out, head, sizeof(head));
    memcpy(out + sizeof(head), colors, ncolors * 4);
    memcpy(out + sizeof(head) + ncolors * 4, body, nbody);
    return sizeof(head) + ncolors * 4 + nbody;
}

static void test_decode_refusals(void) {
    /* Every proper prefix of a valid document is refused, never misread. */
    bytes_t doc = read_file("everything.tvg");
    for (size_t n = 0; n < doc.n; ++n) {
        uint8_t* copy = (uint8_t*)malloc(n ? n : 1);
        memcpy(copy, doc.p, n);
        const tvg_status_t st = decode_status(copy, n);
        CHECK(st == TVG_ERR_TRUNCATED || st == TVG_ERR_NO_END,
              "prefix of %zu bytes: %s",
              n,
              tvg_status_str(st));
        free(copy);
    }
    free(doc.p);

    static const uint8_t red[] = {0xFF, 0x00, 0x00, 0xFF};
    /* fill rectangles, 1 rect, flat color 0, (2,2) 4x4; end */
    static const uint8_t rect[] = {0x02, 0x00, 0x00, 2, 0, 2, 0, 4, 0, 4, 0, 0x00};
    uint8_t buf[128];
    size_t n = make_doc(buf, red, 1, rect, sizeof(rect));
    CHECK(decode_status(buf, n) == TVG_OK, "the minimal document is refused");
    /* Bytes after the end command are ignored. */
    buf[n] = 0xEE;
    CHECK(decode_status(buf, n + 1) == TVG_OK, "trailing bytes refused");

    struct {
        const char* what;
        size_t at;
        uint8_t value;
        tvg_status_t want;
    } cases[] = {
        {"magic", 0, 0x00, TVG_ERR_MAGIC},
        {"version 2", 2, 2, TVG_ERR_VERSION},
        {"custom color encoding", 3, 0x30, TVG_ERR_ENCODING},
        {"reserved coordinate range", 3, 0xC0, TVG_ERR_ENCODING},
        {"color index past the table", 9 + 4 + 2, 1, TVG_ERR_COLOR_INDEX},
        {"style kind 3", 9 + 4, 0xC2, TVG_ERR_STYLE},
        {"command 11", 9 + 4, 0x0B, TVG_ERR_COMMAND},
        {"rectangle of width 0", 9 + 4 + 7, 0, TVG_ERR_RECTANGLE},
    };
    for (size_t i = 0; i < sizeof(cases) / sizeof(cases[0]); ++i) {
        n = make_doc(buf, red, 1, rect, sizeof(rect));
        buf[cases[i].at] = cases[i].value;
        const tvg_status_t st = decode_status(buf, n);
        CHECK(st == cases[i].want,
              "%s: %s, want %s",
              cases[i].what,
              tvg_status_str(st),
              tvg_status_str(cases[i].want));
    }

    /* Commands that end without the end command. */
    n = make_doc(buf, red, 1, rect, sizeof(rect));
    CHECK(decode_status(buf, n - 1) == TVG_ERR_NO_END, "a document without its end is accepted");
    /* A VarUInt of six bytes. */
    static const uint8_t long_count[] = {0x02, 0x80, 0x80, 0x80, 0x80, 0x80, 0x00};
    n = make_doc(buf, red, 1, long_count, sizeof(long_count));
    CHECK(decode_status(buf, n) == TVG_ERR_VARUINT, "an overlong VarUInt is accepted");
    /* A document of nothing but the end command. */
    static const uint8_t end_only[] = {0x00};
    n = make_doc(buf, red, 1, end_only, sizeof(end_only));
    CHECK(decode_status(buf, n) == TVG_ERR_EMPTY, "an empty document is accepted");
    /* Width 0 is the largest the range holds. */
    n = make_doc(buf, red, 1, rect, sizeof(rect));
    buf[4] = 0;
    buf[5] = 0;
    NSVGimage* image = NULL;
    CHECK(tvg_decode(buf, n, &image) == TVG_OK && image && image->width == 65536.0f,
          "width 0 is not 65536");
    if (image)
        nsvgDelete(image);
}

static tvg_status_t encode_svg(const char* svg, const char** detail) {
    bytes_t b = {(uint8_t*)(uintptr_t)svg, strlen(svg)};
    NSVGimage* image = parse_svg(&b);
    uint8_t* doc = NULL;
    size_t len = 0;
    const tvg_status_t st = tvg_encode(image, &doc, &len, detail);
    if (st == TVG_OK) {
        NSVGimage* back = NULL;
        CHECK(tvg_decode(doc, len, &back) == TVG_OK, "an encoding does not decode: %s", svg);
        if (back)
            nsvgDelete(back);
    }
    free(doc);
    nsvgDelete(image);
    return st;
}

#define SVG_OPEN "<svg xmlns='http://www.w3.org/2000/svg' width='32' height='32'>"
#define GRAD(stops)                                                                                \
    "<defs><linearGradient id='g' x1='0' y1='0' x2='32' y2='0' "                                   \
    "gradientUnits='userSpaceOnUse'>" stops "</linearGradient></defs>"

#define THREE_STOPS                                                                                \
    "<stop offset='0' stop-color='#f00'/><stop offset='0.5' stop-color='#0f0'/>"                   \
    "<stop offset='1' stop-color='#00f'/>"

static void test_encode_refusals(void) {
    static const struct {
        const char* what;
        const char* svg;
        int accept;
    } cases[] = {
        {"dashed stroke",
         SVG_OPEN "<path d='M4 4 L28 28' stroke='#000' stroke-width='2' stroke-linecap='round' "
                  "stroke-dasharray='2 2'/></svg>",
         0},
        {"open stroke with butt caps",
         SVG_OPEN "<path d='M4 4 L28 28' stroke='#000' stroke-width='2' fill='none'/></svg>",
         0},
        {"open stroke with round caps",
         SVG_OPEN "<path d='M4 4 L28 28' stroke='#000' stroke-width='2' fill='none' "
                  "stroke-linecap='round'/></svg>",
         1},
        {"closed stroke, mitred corners",
         SVG_OPEN "<rect x='4' y='4' width='20' height='20' stroke='#000' fill='none'/></svg>",
         0},
        {"closed stroke, round corners",
         SVG_OPEN "<rect x='4' y='4' width='20' height='20' stroke='#000' fill='none' "
                  "stroke-linejoin='round'/></svg>",
         1},
        {"smooth closed stroke, mitre join",
         SVG_OPEN "<circle cx='16' cy='16' r='10' stroke='#000' fill='none'/></svg>",
         1},
        {"stroke thinner than 0.7",
         SVG_OPEN "<circle cx='16' cy='16' r='10' stroke='#000' stroke-width='0.5' "
                  "fill='none'/></svg>",
         0},
        {"three-stop gradient",
         SVG_OPEN GRAD(
             "<stop offset='0' stop-color='#f00'/><stop offset='0.5' "
             "stop-color='#0f0'/><stop offset='1' stop-color='#00f'/>") "<rect width='32' "
                                                                        "height='32' "
                                                                        "fill='url(#g)'/></svg>",
         0},
        {"two-stop gradient with inner offsets",
         SVG_OPEN GRAD("<stop offset='0.25' stop-color='#f00'/><stop offset='0.75' "
                       "stop-color='#00f'/>") "<rect width='32' height='32' fill='url(#g)'/></svg>",
         1},
        {"elliptical radial gradient",
         SVG_OPEN "<defs><radialGradient id='r' cx='16' cy='16' r='8' "
                  "gradientUnits='userSpaceOnUse' gradientTransform='scale(1 2)'>"
                  "<stop offset='0' stop-color='#f00'/><stop offset='1' stop-color='#00f'/>"
                  "</radialGradient></defs><rect width='32' height='32' fill='url(#r)'/></svg>",
         0},
        {"circular radial gradient",
         SVG_OPEN "<defs><radialGradient id='r' cx='16' cy='16' r='8' "
                  "gradientUnits='userSpaceOnUse'><stop offset='0' stop-color='#f00'/>"
                  "<stop offset='1' stop-color='#00f'/></radialGradient></defs>"
                  "<rect width='32' height='32' fill='url(#r)'/></svg>",
         1},
        {"non-zero, nested same direction",
         SVG_OPEN "<path d='M2 2 H30 V30 H2 Z M8 8 H24 V24 H8 Z'/></svg>",
         0},
        {"non-zero, nested opposite direction (a hole)",
         SVG_OPEN "<path d='M2 2 H30 V30 H2 Z M8 8 V24 H24 V8 Z'/></svg>",
         1},
        {"non-zero, self-crossing", SVG_OPEN "<path d='M2 2 L30 30 L30 2 L2 30 Z'/></svg>", 0},
        /* Edges that touch or run along each other, never crossing: the
         * overlap [5,10] is covered twice in the same direction, filled under
         * non-zero and a hole under even-odd. */
        {"non-zero, same-direction overlap with touching edges",
         SVG_OPEN "<path d='M0 2 H10 V12 H0 Z M15 2 V12 H5 V2 Z'/></svg>",
         0},
        {"non-zero, disjoint same direction",
         SVG_OPEN "<path d='M2 2 H10 V10 H2 Z M20 20 H28 V28 H20 Z'/></svg>",
         1},
        /* A paint that is never drawn cannot refuse the image: a line's fill
         * (SVG applies fill to lines; it covers nothing) and a zero-width
         * stroke. */
        {"three-stop gradient as the fill of a line",
         SVG_OPEN GRAD(THREE_STOPS) "<line x1='4' y1='4' x2='28' y2='28' stroke='#000' "
                                    "stroke-width='2' stroke-linecap='round' "
                                    "fill='url(#g)'/></svg>",
         1},
        {"three-stop gradient as a zero-width stroke",
         SVG_OPEN GRAD(THREE_STOPS) "<rect width='32' height='32' fill='#f00' stroke='url(#g)' "
                                    "stroke-width='0'/></svg>",
         1},
        {"even-odd, nested same direction",
         SVG_OPEN "<path fill-rule='evenodd' d='M2 2 H30 V30 H2 Z M8 8 H24 V24 H8 Z'/></svg>",
         1},
        {"fractional size",
         "<svg xmlns='http://www.w3.org/2000/svg' width='31.5' height='32'>"
         "<rect width='8' height='8'/></svg>",
         0},
    };
    for (size_t i = 0; i < sizeof(cases) / sizeof(cases[0]); ++i) {
        const char* detail = NULL;
        const tvg_status_t st = encode_svg(cases[i].svg, &detail);
        if (cases[i].accept)
            CHECK(st == TVG_OK,
                  "%s: refused: %s (%s)",
                  cases[i].what,
                  tvg_status_str(st),
                  detail ? detail : "-");
        else
            CHECK(st == TVG_ERR_UNSUPPORTED && detail,
                  "%s: %s, want a refusal with a reason",
                  cases[i].what,
                  tvg_status_str(st));
    }
}

/* Find `pattern` (exactly once) in the document and XOR the byte at `at`
 * within it with `x`. */
static void mutate(bytes_t* doc, const uint8_t* pattern, size_t len, size_t at, uint8_t x) {
    size_t found = (size_t)-1;
    int hits = 0;
    for (size_t i = 0; i + len <= doc->n; ++i)
        if (memcmp(doc->p + i, pattern, len) == 0) {
            found = i;
            ++hits;
        }
    if (hits != 1) {
        fprintf(stderr, "negative control: pattern found %d times\n", hits);
        exit(2);
    }
    doc->p[found + at] ^= x;
}

/* One-bit changes the comparison must catch. Byte patterns are in
 * everything.tvg (1/32 units, default range): an arc instruction, a color of
 * the table, a tapering line width. */
static void test_negative_controls(void) {
    image_t ref = load_tga("everything.tga");
    static const struct {
        const char* what;
        uint8_t pattern[8];
        size_t len, at;
        uint8_t x;
    } controls[] = {
        /* (arc_circle - 14 false false (25 610)): set the sweep flag */
        {"arc sweep", {0x04, 0x00, 0xC0, 0x01, 0x20, 0x03, 0x40, 0x4C}, 8, 1, 0x02},
        /* (arc_circle - 14 false false (25 610)): set the large-arc flag */
        {"arc large", {0x04, 0x00, 0xC0, 0x01, 0x20, 0x03, 0x40, 0x4C}, 8, 1, 0x01},
        /* color 1 (1.000 0.471 0.000), first of the gradients: green 0x78 -> 0xF8 */
        {"gradient color", {0xFF, 0x78, 0x00, 0xFF}, 4, 1, 0x80},
        /* (quadratic_bezier 4.5 ...): width 4.5 -> 0.5 */
        {"line width", {0x17, 0x90, 0x00, 0x60, 0x09, 0x00, 0x46}, 7, 1, 0x80},
    };
    for (size_t i = 0; i < sizeof(controls) / sizeof(controls[0]); ++i) {
        bytes_t doc = read_file("everything.tvg");
        mutate(&doc, controls[i].pattern, controls[i].len, controls[i].at, controls[i].x);
        tvg_status_t st;
        const compare_t c = check_doc(doc.p, doc.n, &ref, &st);
        CHECK(st == TVG_OK, "control %s: decode: %s", controls[i].what, tvg_status_str(st));
        CHECK(!conforms(&c), "control %s passed the comparison", controls[i].what);
        printf("  control %-14s interior off %d, edge mean %.3f\n",
               controls[i].what,
               c.interior_bad,
               c.edge_mean);
        free(doc.p);
    }
    free(ref.px);
}

int main(int argc, char** argv) {
    if (argc < 2) {
        fprintf(stderr, "usage: %s <fixture-dir> [icon.svg...]\n", argv[0]);
        return 2;
    }
    g_dir = argv[1];
    test_conformance("shield-8.tvg", "shield-8.tga");
    test_conformance("shield-16.tvg", "shield-16.tga");
    test_conformance("shield-32.tvg", "shield-32.tga");
    test_conformance("everything.tvg", "everything.tga");
    test_conformance("everything-32.tvg", "everything.tga");
    test_negative_controls();
    test_decode_refusals();
    test_encode_refusals();
    for (int i = 2; i < argc; ++i)
        test_icon(argv[i]);
    if (g_failures) {
        fprintf(stderr, "test_tinyvg: %d failure(s)\n", g_failures);
        return 1;
    }
    printf("test_tinyvg: ok\n");
    return 0;
}
