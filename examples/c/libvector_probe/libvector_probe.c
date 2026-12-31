/* libvector_probe - checks of libvector.wlp (wasmos/libvector.h; Vello's CPU
 * renderer built from Rust, docs/architecture/41-dynamic-libraries.md): a
 * position-independent main module that takes the library from the sysroot
 * (-lvector).
 *
 * Prints "libvector_probe: <name> ok" for each API check that matched its
 * expected answer, "libvector_probe: <name> FAIL rc <code> <value>" with what
 * it got for one that did not, then "libvector_probe: <passed> passed
 * <failed> failed", then:
 *   "libvector_probe: fnv1a <8 hex digits> px <4 sampled pixels>": FNV-1a
 *     (32-bit) over the 256 * 256 * 4 premultiplied RGBA bytes of the scene
 *     scene() draws, and the pixels at (128,128), (20,20), (200,60), (60,200)
 *     as RRGGBBAA;
 *   "libvector_probe: frames <n> ticks <t> (<hz> Hz)": n frames (scene built
 *     and rendered from scratch) took t scheduler ticks of 1/hz s each.
 *
 * The text checks read Roboto from /wasmos/system/fonts/roboto.ttf, the face the
 * font service loads.
 *
 * The same source builds on the host (LIBVECTOR_HOST) against a native build
 * of the crate at the scalar level, the oracle the WASMOS build must match
 * (tests/test_libvector.py):
 *   cargo build --release --features fallback \
 *       --manifest-path src/libvector/Cargo.toml --target-dir /tmp/lv
 *   cc -O2 -DLIBVECTOR_HOST -Isrc/libvector/include -Iabi/generated/c \
 *       examples/c/libvector_probe/libvector_probe.c \
 *       /tmp/lv/release/libvector.a -o /tmp/libvector_probe
 *   /tmp/libvector_probe <roboto.ttf>
 * which prints "us <microseconds>" in place of the tick count. */
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>

#include "wasmos/libvector.h"

#ifdef LIBVECTOR_HOST
#include <time.h>

#include "wasmos_status.h"
#else
#include "wasmos/api.h"
#include "wasmos/ipc.h" /* WASMOS_SCHED_TICK_HZ */
#endif

#define SIZE 256
#define FRAMES 100
#define FONT_PATH "/wasmos/system/fonts/roboto.ttf"

static int g_passed;
static int g_failed;

/* Records check `name`: passed when `rc` is `want_rc` and `ok` holds; `value`
 * is printed with a failure. */
static void check(const char* name, int32_t rc, int32_t want_rc, int ok, uint32_t value) {
    if (rc == want_rc && ok) {
        ++g_passed;
        printf("libvector_probe: %s ok\n", name);
        return;
    }
    ++g_failed;
    printf("libvector_probe: %s FAIL rc %d %u\n", name, (int)rc, (unsigned)value);
}

static uint32_t pixel_at(const uint8_t* px, int stride_px, int x, int y) {
    const uint8_t* p = px + ((unsigned long)y * (unsigned long)stride_px + (unsigned long)x) * 4u;
    return ((uint32_t)p[0] << 24) | ((uint32_t)p[1] << 16) | ((uint32_t)p[2] << 8) | p[3];
}

/* The whole of the file at `path` in a malloc'd buffer, its size in *len;
 * NULL when it cannot be read. */
static uint8_t* read_file(const char* path, uint32_t* len) {
    FILE* f = fopen(path, "rb");
    if (!f) {
        return NULL;
    }
    uint32_t cap = 128u * 1024u;
    uint32_t n = 0;
    uint8_t* buf = (uint8_t*)malloc(cap);
    while (buf) {
        n += (uint32_t)fread(buf + n, 1, cap - n, f);
        if (n < cap) {
            break;
        }
        uint8_t* grown = (uint8_t*)realloc(buf, (size_t)cap * 2u);
        if (!grown) {
            free(buf);
            buf = NULL;
            break;
        }
        buf = grown;
        cap *= 2u;
    }
    fclose(f);
    *len = n;
    return buf;
}

/* A 32 x 32 canvas with two concentric circles filled by `rule`: the centre
 * pixel, inside both. */
static int32_t two_circles(uint32_t rule, uint32_t* centre) {
    wasmos_vector_canvas_t* c = NULL;
    int32_t rc = wasmos_vector_canvas_new(32, 32, &c);
    if (rc == WASMOS_ERR_NONE) {
        rc = wasmos_vector_set_fill_rule(c, rule);
    }
    if (rc == WASMOS_ERR_NONE) {
        (void)wasmos_vector_circle(c, 16, 16, 14);
        (void)wasmos_vector_circle(c, 16, 16, 7);
        (void)wasmos_vector_fill(c);
        rc = wasmos_vector_render(c);
        *centre = pixel_at(wasmos_vector_pixels(c), 32, 16, 16);
    }
    wasmos_vector_canvas_free(c);
    return rc;
}

static void api_checks(const char* font_path) {
    wasmos_vector_canvas_t* c = NULL;
    int32_t rc = wasmos_vector_canvas_new(0, 16, &c);
    check("size-zero", rc, WASMOS_ERR_VECTOR_SIZE, c == NULL, 0);
    rc = wasmos_vector_canvas_new(WASMOS_VECTOR_MAX_PX + 1u, 1, &c);
    check("size-max", rc, WASMOS_ERR_VECTOR_SIZE, c == NULL, 0);
    /* Both edges legal, but 65535 * 65535 * 4 bytes of pixels: more than a
     * wasm32 allocation can describe. */
    rc = wasmos_vector_canvas_new(WASMOS_VECTOR_MAX_PX, WASMOS_VECTOR_MAX_PX, &c);
    check("size-bytes", rc, WASMOS_ERR_VECTOR_SIZE, c == NULL, 0);
    check("null-out", wasmos_vector_canvas_new(1, 1, NULL), WASMOS_INVAL, 1, 0);
    check("null-canvas",
          wasmos_vector_fill(NULL),
          WASMOS_INVAL,
          wasmos_vector_pixels(NULL) == NULL,
          0);

    rc = wasmos_vector_canvas_new(16, 16, &c);
    if (rc != WASMOS_ERR_NONE) {
        check("canvas", rc, WASMOS_ERR_NONE, 0, 0);
        return;
    }
    const uint8_t* px = wasmos_vector_pixels(c);
    check("pixels-aligned",
          WASMOS_ERR_NONE,
          WASMOS_ERR_NONE,
          ((uintptr_t)px & 15u) == 0,
          (uint32_t)(uintptr_t)px);
    check("no-point-line", wasmos_vector_line_to(c, 1, 1), WASMOS_ERR_VECTOR_NO_POINT, 1, 0);
    check("no-point-close", wasmos_vector_close(c), WASMOS_ERR_VECTOR_NO_POINT, 1, 0);
    check("non-finite", wasmos_vector_move_to(c, __builtin_nan(""), 0), WASMOS_INVAL, 1, 0);
    check("negative-radius", wasmos_vector_circle(c, 8, 8, -1), WASMOS_INVAL, 1, 0);
    /* Finite but beyond WASMOS_VECTOR_MAX_COORD: a circle that large would be
     * cut into more segments than memory holds. */
    check("radius-range", wasmos_vector_circle(c, 8, 8, 1e60), WASMOS_ERR_VECTOR_RANGE, 1, 0);
    check("corner-range",
          wasmos_vector_rounded_rect(c, 0, 0, 16, 16, 1e60),
          WASMOS_ERR_VECTOR_RANGE,
          1,
          0);
    check("coordinate-range", wasmos_vector_move_to(c, 1e30, 0), WASMOS_ERR_VECTOR_RANGE, 1, 0);
    check("width-range",
          wasmos_vector_set_stroke(c, 1e30, WASMOS_VECTOR_JOIN_MITER, WASMOS_VECTOR_CAP_BUTT),
          WASMOS_ERR_VECTOR_RANGE,
          1,
          0);
    /* Every point in range, but the transform scales the square past it. */
    (void)wasmos_vector_set_transform(c, 1e30, 0, 0, 1e30, 0, 0);
    (void)wasmos_vector_rounded_rect(c, 0, 0, 16, 16, 0);
    check("transform-range", wasmos_vector_fill(c), WASMOS_ERR_VECTOR_RANGE, 1, 0);
    (void)wasmos_vector_reset(c);
    check("join", wasmos_vector_set_stroke(c, 1, 3u, WASMOS_VECTOR_CAP_BUTT), WASMOS_INVAL, 1, 0);
    check("cap", wasmos_vector_set_stroke(c, 1, WASMOS_VECTOR_JOIN_MITER, 3u), WASMOS_INVAL, 1, 0);
    check("fill-rule", wasmos_vector_set_fill_rule(c, 2u), WASMOS_INVAL, 1, 0);

    static const float one[1] = {0.0f};
    static const float descending[2] = {0.5f, 0.25f};
    static const float beyond[2] = {0.0f, 1.5f};
    static const uint32_t colors[2] = {0x000000ffu, 0xffffffffu};
    check("gradient-one-stop",
          wasmos_vector_set_linear_gradient(c, 0, 0, 16, 0, one, colors, 1),
          WASMOS_ERR_VECTOR_GRADIENT,
          1,
          0);
    check("gradient-descending",
          wasmos_vector_set_linear_gradient(c, 0, 0, 16, 0, descending, colors, 2),
          WASMOS_ERR_VECTOR_GRADIENT,
          1,
          0);
    check("gradient-beyond",
          wasmos_vector_set_linear_gradient(c, 0, 0, 16, 0, beyond, colors, 2),
          WASMOS_ERR_VECTOR_GRADIENT,
          1,
          0);

    /* A failed call leaves the paint as it was: the square fills red, not with
     * the refused gradient. */
    (void)wasmos_vector_set_color(c, 0xff0000ffu);
    (void)wasmos_vector_set_linear_gradient(c, 0, 0, 16, 0, descending, colors, 2);
    (void)wasmos_vector_rounded_rect(c, 0, 0, 16, 16, 0);
    (void)wasmos_vector_fill(c);
    rc = wasmos_vector_render(c);
    px = wasmos_vector_pixels(c);
    check("failed-call-keeps-paint",
          rc,
          WASMOS_ERR_NONE,
          pixel_at(px, 16, 8, 8) == 0xff0000ffu,
          pixel_at(px, 16, 8, 8));
    wasmos_vector_canvas_free(c);

    uint32_t centre = 0;
    rc = two_circles(WASMOS_VECTOR_FILL_NONZERO, &centre);
    check("nonzero-fills-centre", rc, WASMOS_ERR_NONE, centre == 0x000000ffu, centre);
    rc = two_circles(WASMOS_VECTOR_FILL_EVEN_ODD, &centre);
    check("even-odd-leaves-hole", rc, WASMOS_ERR_NONE, centre == 0, centre);

    wasmos_vector_font_t* font = NULL;
    static const char not_a_font[] = "not a font";
    rc = wasmos_vector_font_new(not_a_font, sizeof(not_a_font), &font);
    check("font-invalid", rc, WASMOS_ERR_VECTOR_FONT_INVALID, font == NULL, 0);

    uint32_t len = 0;
    uint8_t* bytes = font_path ? read_file(font_path, &len) : NULL;
    rc = bytes ? wasmos_vector_font_new(bytes, len, &font) : WASMOS_NOENT;
    free(bytes);
    check("font", rc, WASMOS_ERR_NONE, font != NULL, len);
    if (!font) {
        return;
    }
    float advance = 0.0f;
    rc = wasmos_vector_measure_text(font, "Hello", 5, 20.0f, &advance);
    check("measure", rc, WASMOS_ERR_NONE, advance > 20.0f && advance < 80.0f, (uint32_t)advance);
    rc = wasmos_vector_measure_text(font, "\xff\xfe", 2, 20.0f, &advance);
    check("text-invalid", rc, WASMOS_ERR_VECTOR_TEXT_INVALID, 1, 0);

    /* Text drawn, then the font freed before the scene renders: the scene
     * keeps what it drew with, and some of the text's pixels are opaque. */
    rc = wasmos_vector_canvas_new(64, 32, &c);
    if (rc == WASMOS_ERR_NONE) {
        rc = wasmos_vector_fill_text(c, font, "Hi", 2, 24.0f, 4.0f, 24.0f, &advance);
    }
    wasmos_vector_font_free(font);
    if (rc == WASMOS_ERR_NONE) {
        rc = wasmos_vector_render(c);
    }
    uint32_t opaque = 0;
    if (rc == WASMOS_ERR_NONE) {
        px = wasmos_vector_pixels(c);
        for (uint32_t i = 0; i < 64u * 32u; i++) {
            opaque += px[i * 4u + 3u] == 0xffu;
        }
    }
    check("text-outlives-font", rc, WASMOS_ERR_NONE, opaque > 20u, opaque);
    wasmos_vector_canvas_free(c);
}

static void scene(wasmos_vector_canvas_t* c) {
    static const float offsets[3] = {0.0f, 0.55f, 1.0f};
    static const uint32_t colors[3] = {0xff1493ffu, 0xffa500ffu, 0xffff00ffu};

    (void)wasmos_vector_reset(c);
    /* Background: an opaque square. */
    (void)wasmos_vector_set_color(c, 0xf0f0f0ffu);
    (void)wasmos_vector_move_to(c, 0, 0);
    (void)wasmos_vector_line_to(c, SIZE, 0);
    (void)wasmos_vector_line_to(c, SIZE, SIZE);
    (void)wasmos_vector_line_to(c, 0, SIZE);
    (void)wasmos_vector_close(c);
    (void)wasmos_vector_fill(c);
    /* A circle with a three-stop linear gradient along its diagonal. */
    (void)wasmos_vector_set_linear_gradient(c, 40, 40, 216, 216, offsets, colors, 3);
    (void)wasmos_vector_circle(c, 128, 128, 90);
    (void)wasmos_vector_fill(c);
    /* A translucent closed shape of cubic segments. */
    (void)wasmos_vector_set_color(c, 0x2060c0b0u);
    (void)wasmos_vector_move_to(c, 30, 200);
    (void)wasmos_vector_cubic_to(c, 60, 120, 120, 250, 160, 170);
    (void)wasmos_vector_cubic_to(c, 190, 110, 250, 150, 230, 230);
    (void)wasmos_vector_cubic_to(c, 160, 250, 90, 245, 30, 200);
    (void)wasmos_vector_close(c);
    (void)wasmos_vector_fill(c);
    /* An open zigzag stroked with round joins and caps... */
    (void)wasmos_vector_set_color(c, 0x202020ffu);
    (void)wasmos_vector_set_stroke(c, 9, WASMOS_VECTOR_JOIN_ROUND, WASMOS_VECTOR_CAP_ROUND);
    (void)wasmos_vector_move_to(c, 20, 40);
    (void)wasmos_vector_line_to(c, 70, 90);
    (void)wasmos_vector_line_to(c, 120, 30);
    (void)wasmos_vector_line_to(c, 170, 95);
    (void)wasmos_vector_line_to(c, 236, 25);
    (void)wasmos_vector_stroke(c);
    /* ...and a closed triangle with miter joins, half transparent. */
    (void)wasmos_vector_set_color(c, 0x00a05080u);
    (void)wasmos_vector_set_stroke(c, 6.5, WASMOS_VECTOR_JOIN_MITER, WASMOS_VECTOR_CAP_BUTT);
    (void)wasmos_vector_move_to(c, 150, 120);
    (void)wasmos_vector_line_to(c, 240, 140);
    (void)wasmos_vector_line_to(c, 180, 200);
    (void)wasmos_vector_close(c);
    (void)wasmos_vector_stroke(c);
    (void)wasmos_vector_render(c);
}

static uint32_t fnv1a(const uint8_t* p, unsigned long n) {
    uint32_t h = 2166136261u;
    for (unsigned long i = 0; i < n; i++) {
        h ^= p[i];
        h *= 16777619u;
    }
    return h;
}

#ifdef LIBVECTOR_HOST
static uint64_t now_us(void) {
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (uint64_t)ts.tv_sec * 1000000u + (uint64_t)ts.tv_nsec / 1000u;
}
#endif

int main(int argc, char** argv) {
#ifdef LIBVECTOR_HOST
    api_checks(argc > 1 ? argv[1] : NULL);
#else
    (void)argc;
    (void)argv;
    api_checks(FONT_PATH);
#endif
    printf("libvector_probe: %d passed %d failed\n", g_passed, g_failed);

    wasmos_vector_canvas_t* c = NULL;
    if (wasmos_vector_canvas_new(SIZE, SIZE, &c) != WASMOS_ERR_NONE) {
        printf("libvector_probe: no canvas\n");
        return 1;
    }
    scene(c);
    const uint8_t* px = wasmos_vector_pixels(c);
    printf("libvector_probe: fnv1a %08x px %08x %08x %08x %08x\n",
           (unsigned)fnv1a(px, (unsigned long)SIZE * SIZE * 4),
           (unsigned)pixel_at(px, SIZE, 128, 128),
           (unsigned)pixel_at(px, SIZE, 20, 20),
           (unsigned)pixel_at(px, SIZE, 200, 60),
           (unsigned)pixel_at(px, SIZE, 60, 200));
#ifdef LIBVECTOR_HOST
    uint64_t start = now_us();
    for (int i = 0; i < FRAMES; i++) {
        scene(c);
    }
    printf("libvector_probe: frames %d us %llu\n", FRAMES, (unsigned long long)(now_us() - start));
#else
    int32_t start = wasmos_sched_ticks();
    for (int i = 0; i < FRAMES; i++) {
        scene(c);
    }
    printf("libvector_probe: frames %d ticks %d (%d Hz)\n",
           FRAMES,
           (int)(wasmos_sched_ticks() - start),
           (int)WASMOS_SCHED_TICK_HZ);
#endif
    wasmos_vector_canvas_free(c);
    return g_failed == 0 ? 0 : 1;
}
