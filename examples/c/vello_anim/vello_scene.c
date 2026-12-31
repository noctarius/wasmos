/* vello_scene.c - the Vello playground's welcome scene in C (vello_scene.h).
 *
 * The playground's Rhai script, drawn with the same shapes, paints and sizes:
 *
 *   background   Gradient::new_linear((0, 0), (0, height)), rgb(20, 20, 36) to
 *                rgb(48, 28, 70), over the whole canvas
 *   ring         12 circles of radius 0.16 r on a circle of radius
 *                r = 0.3 min(width, height) about the centre, circle i at
 *                angle i / 12 * TAU + 3 time, coloured hsl(30 i, 0.75, 0.62)
 *   card         RoundedRect(cx - 110, cy - 36, cx + 110, cy + 36, 18), filled
 *                white at alpha 0.08, stroked 1.5 px white at alpha 0.5
 *   label        "Hello, Vello!" in Roboto at 30 px, white, its advance centred
 *                on cx, baseline cy + 10
 *
 * Alphas are bytes here (0.08 -> 20, 0.5 -> 128), as the C API takes
 * 0xRRGGBBAA colours.
 *
 * The trigonometry is this file's own (scene_sin_cos), not libm's: the host
 * oracle and WASMOS must place the circles on the same bits, and two C
 * libraries' sin may differ in the last place. The host build compiles this
 * file with -ffp-contract=off, since wasm32 has no fused multiply-add and an
 * aarch64 compiler would otherwise fuse the polynomial's steps. */
#include "vello_scene.h"

#include <stddef.h>

#define SCENE_PI 3.14159265358979323846
#define SCENE_TAU (2.0 * SCENE_PI)
#define SCENE_COUNT 12

/* sin and cos of `a` radians: reduced to [-pi, pi], then Taylor series to the
 * x^17 term, accurate to about 1e-9 there. */
static void scene_sin_cos(double a, double* s, double* c) {
    double x = a - SCENE_TAU * (double)(long long)(a / SCENE_TAU);
    if (x > SCENE_PI) {
        x -= SCENE_TAU;
    } else if (x < -SCENE_PI) {
        x += SCENE_TAU;
    }
    const double x2 = x * x;
    double term = x;
    double sum_s = x;
    for (int n = 1; n <= 8; n++) {
        term = -term * x2 / (double)((2 * n) * (2 * n + 1));
        sum_s += term;
    }
    term = 1.0;
    double sum_c = 1.0;
    for (int n = 1; n <= 8; n++) {
        term = -term * x2 / (double)((2 * n - 1) * (2 * n));
        sum_c += term;
    }
    *s = sum_s;
    *c = sum_c;
}

static uint32_t scene_byte(double v) {
    double b = v * 255.0 + 0.5;
    if (b < 0.0) {
        return 0;
    }
    if (b > 255.0) {
        return 255;
    }
    return (uint32_t)b;
}

/* CSS hsl(): hue in degrees, saturation and lightness in 0..1, opaque. */
static uint32_t scene_hsl(double hue, double sat, double light) {
    double h = hue - 360.0 * (double)(long long)(hue / 360.0);
    double chroma = (1.0 - (2.0 * light - 1.0 < 0 ? 1.0 - 2.0 * light : 2.0 * light - 1.0)) * sat;
    double hp = h / 60.0;
    double mod2 = hp - 2.0 * (double)(long long)(hp / 2.0);
    double x = chroma * (1.0 - (mod2 - 1.0 < 0 ? 1.0 - mod2 : mod2 - 1.0));
    double r = 0;
    double g = 0;
    double b = 0;
    if (hp < 1) {
        r = chroma;
        g = x;
    } else if (hp < 2) {
        r = x;
        g = chroma;
    } else if (hp < 3) {
        g = chroma;
        b = x;
    } else if (hp < 4) {
        g = x;
        b = chroma;
    } else if (hp < 5) {
        r = x;
        b = chroma;
    } else {
        r = chroma;
        b = x;
    }
    double m = light - chroma / 2.0;
    return (scene_byte(r + m) << 24) | (scene_byte(g + m) << 16) | (scene_byte(b + m) << 8) | 0xFFu;
}

void vello_scene_draw(wasmos_vector_canvas_t* c, const wasmos_vector_font_t* font, double width,
                      double height, double time_s) {
    static const float stops[2] = {0.0f, 1.0f};
    static const uint32_t background[2] = {0x141424ffu, 0x301c46ffu};
    static const char label[] = "Hello, Vello!";
    const float size = 30.0f;

    (void)wasmos_vector_reset(c);
    (void)wasmos_vector_set_linear_gradient(c, 0, 0, 0, height, stops, background, 2);
    (void)wasmos_vector_move_to(c, 0, 0);
    (void)wasmos_vector_line_to(c, width, 0);
    (void)wasmos_vector_line_to(c, width, height);
    (void)wasmos_vector_line_to(c, 0, height);
    (void)wasmos_vector_close(c);
    (void)wasmos_vector_fill(c);

    const double cx = width / 2.0;
    const double cy = height / 2.0;
    const double radius = (width < height ? width : height) * 0.3;
    for (int i = 0; i < SCENE_COUNT; i++) {
        double s;
        double co;
        scene_sin_cos((double)i / SCENE_COUNT * SCENE_TAU + time_s * 3.0, &s, &co);
        (void)wasmos_vector_set_color(c, scene_hsl((double)i * 30.0, 0.75, 0.62));
        (void)wasmos_vector_circle(c, cx + co * radius, cy + s * radius, radius * 0.16);
        (void)wasmos_vector_fill(c);
    }

    (void)wasmos_vector_set_color(c, 0xffffff14u);
    (void)wasmos_vector_rounded_rect(c, cx - 110.0, cy - 36.0, cx + 110.0, cy + 36.0, 18.0);
    (void)wasmos_vector_fill(c);
    (void)wasmos_vector_set_color(c, 0xffffff80u);
    /* kurbo's Stroke::new, the playground's stroke: round joins and caps. */
    (void)wasmos_vector_set_stroke(c, 1.5, WASMOS_VECTOR_JOIN_ROUND, WASMOS_VECTOR_CAP_ROUND);
    (void)wasmos_vector_rounded_rect(c, cx - 110.0, cy - 36.0, cx + 110.0, cy + 36.0, 18.0);
    (void)wasmos_vector_stroke(c);

    if (font) {
        const uint32_t len = sizeof(label) - 1;
        float advance = 0.0f;
        (void)wasmos_vector_measure_text(font, label, len, size, &advance);
        (void)wasmos_vector_set_color(c, 0xffffffffu);
        (void)wasmos_vector_fill_text(
            c, font, label, len, size, (float)cx - advance / 2.0f, (float)cy + 10.0f, NULL);
    }
    (void)wasmos_vector_render(c);
}

uint32_t vello_scene_fnv1a(const uint8_t* p, unsigned long n) {
    uint32_t h = 2166136261u;
    for (unsigned long i = 0; i < n; i++) {
        h ^= p[i];
        h *= 16777619u;
    }
    return h;
}
