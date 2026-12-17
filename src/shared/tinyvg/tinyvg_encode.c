/* tinyvg_encode.c - nanosvg image -> TinyVG document (tinyvg.h).
 *
 * The image is what nsvgParse returns: every shape in image space, paths as
 * cubic Beziers, gradients as image -> gradient transforms. A shape becomes a
 * fill path, a draw line path, or one outline fill path when it has both
 * (TinyVG specification revision 1.0, § 3.6). Before anything is written,
 * every shape is checked against what TinyVG draws (tinyvg.h): a construct
 * TinyVG would draw differently refuses the whole image. */

#include <math.h>
#include <stdlib.h>
#include <string.h>

#include "tinyvg.h"

/* The coarsest unit kept is 1/TVG_STEPS of the image's larger side (a quarter
 * pixel when the icon is drawn 4096 pixels wide); the finest is 1/2048. */
#define TVG_STEPS 16384.0
#define TVG_MAX_SCALE 11
/* The thinnest line TinyVG draws (the reference's 0.35 minimum half width). */
#define TVG_MIN_LINE_WIDTH 0.7f
/* Line segments a cubic is flattened into for the fill-rule check. */
#define TVG_FLATTEN 16
/* Two tangents closer than this (sine of the angle) meet without a corner. */
#define TVG_SMOOTH_SINE 0.02f
/* A cubic whose controls lie within this distance of its chord is a line. */
#define TVG_LINE_EPSILON 1e-3f

typedef struct {
    uint8_t* p;
    size_t n;
    size_t cap;
    int oom;
} tvg_buf_t;

typedef struct {
    uint32_t kind; /* 0 flat, 1 linear, 2 radial */
    uint32_t c0, c1;
    float p0x, p0y, p1x, p1y;
} tvg_estyle_t;

typedef struct {
    tvg_buf_t out;
    uint32_t* colors; /* RGBA8888 as R | G << 8 | B << 16 | A << 24 */
    uint32_t color_count;
    uint32_t color_cap;
    uint32_t range; /* 0 default, 1 reduced, 2 enhanced */
    uint32_t scale;
    float style_extent; /* largest gradient coordinate a written style holds */
    const char* detail;
    tvg_status_t err;
} tvg_enc_t;

static void buf_put(tvg_buf_t* b, const void* data, size_t n) {
    if (b->oom)
        return;
    if (b->n + n > b->cap) {
        size_t cap = b->cap ? b->cap : 256u;
        while (cap < b->n + n)
            cap *= 2u;
        uint8_t* grown = (uint8_t*)realloc(b->p, cap);
        if (!grown) {
            b->oom = 1;
            return;
        }
        b->p = grown;
        b->cap = cap;
    }
    memcpy(b->p + b->n, data, n);
    b->n += n;
}

static void buf_u8(tvg_buf_t* b, uint8_t v) {
    buf_put(b, &v, 1);
}

static void buf_varuint(tvg_buf_t* b, uint32_t v) {
    do {
        uint8_t byte = (uint8_t)(v & 0x7Fu);
        v >>= 7;
        if (v)
            byte |= 0x80u;
        buf_u8(b, byte);
    } while (v);
}

static int unsupported(tvg_enc_t* e, const char* what) {
    if (e->err == TVG_OK) {
        e->err = TVG_ERR_UNSUPPORTED;
        e->detail = what;
    }
    return -1;
}

/* ---- units --------------------------------------------------------------- */

static void put_unit(tvg_enc_t* e, float v) {
    const double q = floor((double)v * (double)(1u << e->scale) + 0.5);
    if (e->range == 1) {
        buf_u8(&e->out, (uint8_t)(int8_t)q);
    } else if (e->range == 0) {
        const uint16_t u = (uint16_t)(int16_t)q;
        const uint8_t b[2] = {(uint8_t)u, (uint8_t)(u >> 8)};
        buf_put(&e->out, b, 2);
    } else {
        const uint32_t u = (uint32_t)(int32_t)q;
        const uint8_t b[4] = {
            (uint8_t)u, (uint8_t)(u >> 8), (uint8_t)(u >> 16), (uint8_t)(u >> 24)};
        buf_put(&e->out, b, 4);
    }
}

static void put_point(tvg_enc_t* e, float x, float y) {
    put_unit(e, x);
    put_unit(e, y);
}

/* ---- colors and styles --------------------------------------------------- */

/* nanosvg's opacity application (nanosvgrast.h nsvg__applyOpacity), so the
 * written alpha is the alpha nanosvg draws. */
static uint32_t apply_opacity(uint32_t c, float opacity) {
    const float u = opacity < 0.0f ? 0.0f : (opacity > 1.0f ? 1.0f : opacity);
    const uint32_t iu = (uint32_t)(u * 256.0f);
    const uint32_t a = (((c >> 24) & 0xFFu) * iu) >> 8;
    return (c & 0x00FFFFFFu) | (a << 24);
}

static int color_index(tvg_enc_t* e, uint32_t c, uint32_t* out) {
    for (uint32_t i = 0; i < e->color_count; ++i)
        if (e->colors[i] == c) {
            *out = i;
            return 0;
        }
    if (e->color_count == e->color_cap) {
        const uint32_t cap = e->color_cap ? e->color_cap * 2u : 16u;
        uint32_t* grown = (uint32_t*)realloc(e->colors, cap * sizeof(uint32_t));
        if (!grown) {
            e->err = TVG_ERR_NOMEM;
            return -1;
        }
        e->colors = grown;
        e->color_cap = cap;
    }
    e->colors[e->color_count] = c;
    *out = e->color_count++;
    return 0;
}

/* The forward of a nanosvg gradient transform (gradient -> image). */
static void xform_inverse(double* inv, const float* t) {
    const double det = (double)t[0] * t[3] - (double)t[2] * t[1];
    inv[0] = t[3] / det;
    inv[2] = -t[2] / det;
    inv[4] = ((double)t[2] * t[5] - (double)t[3] * t[4]) / det;
    inv[1] = -t[1] / det;
    inv[3] = t[0] / det;
    inv[5] = ((double)t[1] * t[4] - (double)t[0] * t[5]) / det;
}

/* The TinyVG style that draws `paint` (with the shape's `opacity`) as
 * nanosvg does, or a refusal.
 *
 * nanosvg draws a gradient through a 256-entry table indexed by the gradient
 * parameter clamped to 0..1 (pad, whatever the spread), and ignores a radial
 * gradient's focal point; TinyVG pads too. Two stops at offsets o0 < o1 map
 * onto a linear gradient between the points at o0 and o1; a radial gradient
 * whose first stop is at 0 maps onto a circle of o1 times its radius. */
static int make_style(tvg_enc_t* e, const NSVGpaint* paint, float opacity, tvg_estyle_t* s) {
    memset(s, 0, sizeof(*s));
    if (paint->type == NSVG_PAINT_COLOR)
        return color_index(e, apply_opacity(paint->color, opacity), &s->c0);
    const NSVGgradient* g = paint->gradient;
    if (g->nstops < 1)
        return unsupported(e, "gradient without stops");
    if (g->nstops == 1)
        return color_index(e, apply_opacity(g->stops[0].color, opacity), &s->c0);
    if (g->nstops > 2)
        return unsupported(e, "gradient with more than two stops");
    float o0 = g->stops[0].offset;
    float o1 = g->stops[1].offset;
    o0 = o0 < 0.0f ? 0.0f : (o0 > 1.0f ? 1.0f : o0);
    o1 = o1 < o0 ? o0 : (o1 > 1.0f ? 1.0f : o1);
    if (!(o1 > o0))
        return unsupported(e, "gradient with coincident stops");
    if (color_index(e, apply_opacity(g->stops[0].color, opacity), &s->c0) != 0 ||
        color_index(e, apply_opacity(g->stops[1].color, opacity), &s->c1) != 0)
        return -1;
    const float* t = g->xform;
    if (paint->type == NSVG_PAINT_LINEAR_GRADIENT) {
        /* The parameter is v = t1 x + t3 y + t5: it grows along (t1, t3). */
        const double gx = t[1];
        const double gy = t[3];
        const double g2 = gx * gx + gy * gy;
        if (!(g2 > 0.0))
            return unsupported(e, "degenerate linear gradient");
        s->kind = 1;
        s->p0x = (float)((o0 - t[5]) * gx / g2);
        s->p0y = (float)((o0 - t[5]) * gy / g2);
        s->p1x = (float)((o1 - t[5]) * gx / g2);
        s->p1y = (float)((o1 - t[5]) * gy / g2);
        return 0;
    }
    /* Radial: the parameter is |t * (x, y)|, a circle only when t is a
     * rotation with a uniform scale. */
    const double k = sqrt((double)t[0] * t[0] + (double)t[1] * t[1]);
    if (!(k > 0.0) || fabs((double)t[0] - t[3]) > 1e-4 * k || fabs((double)t[1] + t[2]) > 1e-4 * k)
        return unsupported(e, "elliptical radial gradient");
    if (o0 != 0.0f)
        return unsupported(e, "radial gradient whose first stop is not at 0");
    double fwd[6];
    xform_inverse(fwd, t);
    s->kind = 2;
    s->p0x = (float)fwd[4];
    s->p0y = (float)fwd[5];
    s->p1x = (float)(fwd[4] + o1 / k);
    s->p1y = (float)fwd[5];
    return 0;
}

static void put_style(tvg_enc_t* e, const tvg_estyle_t* s) {
    if (s->kind == 0) {
        buf_varuint(&e->out, s->c0);
        return;
    }
    put_point(e, s->p0x, s->p0y);
    put_point(e, s->p1x, s->p1y);
    buf_varuint(&e->out, s->c0);
    buf_varuint(&e->out, s->c1);
}

/* ---- geometry checks ----------------------------------------------------- */

typedef struct {
    float x, y;
} tvg_ept_t;

static int path_cubics(const NSVGpath* p) {
    return p->npts >= 4 ? (p->npts - 1) / 3 : 0;
}

static int tangent(const NSVGpath* p, int i, int end, tvg_ept_t* out);

/* Whether cubic `a` ends in a different direction than cubic `b` starts. */
static int cubics_corner(const NSVGpath* p, int a, int b) {
    tvg_ept_t ta, tb;
    if (!tangent(p, a, 1, &ta) || !tangent(p, b, 0, &tb))
        return 1;
    const float cross = ta.x * tb.y - ta.y * tb.x;
    const float dot = ta.x * tb.x + ta.y * tb.y;
    return dot <= 0.0f || fabsf(cross) > TVG_SMOOTH_SINE;
}

/* Tangent of cubic `i` of `p` at its end (`end` != 0) or start: the first
 * non-zero difference towards the other end. */
static int tangent(const NSVGpath* p, int i, int end, tvg_ept_t* out) {
    const float* c = &p->pts[(size_t)i * 6u];
    for (int k = 1; k <= 3; ++k) {
        float dx, dy;
        if (end) {
            dx = c[6] - c[6 - 2 * k];
            dy = c[7] - c[7 - 2 * k];
        } else {
            dx = c[2 * k] - c[0];
            dy = c[2 * k + 1] - c[1];
        }
        const float len = sqrtf(dx * dx + dy * dy);
        if (len > 1e-6f) {
            out->x = dx / len;
            out->y = dy / len;
            return 1;
        }
    }
    return 0;
}

/* Whether cubic `i` of `p` is a single point (nanosvg closes a path whose
 * last point is its first with such a segment). It draws nothing and joins
 * nothing. */
static int cubic_is_point(const NSVGpath* p, int i) {
    const float* c = &p->pts[(size_t)i * 6u];
    for (int k = 1; k <= 3; ++k)
        if (c[2 * k] != c[0] || c[2 * k + 1] != c[1])
            return 0;
    return 1;
}

/* Whether the path has a corner: two consecutive cubics (or, closed, the last
 * and the first) meeting at an angle, single-point cubics skipped. A join
 * style only differs there. */
static int path_has_corner(const NSVGpath* p) {
    const int n = path_cubics(p);
    int first = -1, prev = -1;
    for (int i = 0; i < n; ++i) {
        if (cubic_is_point(p, i))
            continue;
        if (prev >= 0 && cubics_corner(p, prev, i))
            return 1;
        if (first < 0)
            first = i;
        prev = i;
    }
    return p->closed && first >= 0 && prev != first && cubics_corner(p, prev, first);
}

/* A shape's subpaths flattened into polygons. */
typedef struct {
    tvg_ept_t* pts;
    int n;
} tvg_poly_t;

static tvg_ept_t bezier_at(const float* c, float t) {
    const float u = 1.0f - t;
    const float a = u * u * u, b = 3.0f * u * u * t, d = 3.0f * u * t * t, f = t * t * t;
    tvg_ept_t r = {a * c[0] + b * c[2] + d * c[4] + f * c[6],
                   a * c[1] + b * c[3] + d * c[5] + f * c[7]};
    return r;
}

/* Flatten subpath `p` into a polygon without repeated points: no point equals
 * the one before it, and the last does not equal the first, so every edge has
 * length and only consecutive edges share an end. */
static int flatten(const NSVGpath* p, tvg_poly_t* out) {
    const int n = path_cubics(p);
    out->pts = (tvg_ept_t*)malloc(((size_t)n * TVG_FLATTEN + 1u) * sizeof(tvg_ept_t));
    if (!out->pts)
        return -1;
    out->n = 0;
    out->pts[out->n++] = (tvg_ept_t){p->pts[0], p->pts[1]};
    for (int i = 0; i < n; ++i)
        for (int k = 1; k <= TVG_FLATTEN; ++k) {
            const tvg_ept_t q = bezier_at(&p->pts[(size_t)i * 6u], (float)k / TVG_FLATTEN);
            const tvg_ept_t last = out->pts[out->n - 1];
            if (q.x != last.x || q.y != last.y)
                out->pts[out->n++] = q;
        }
    while (out->n > 1 && out->pts[out->n - 1].x == out->pts[0].x &&
           out->pts[out->n - 1].y == out->pts[0].y)
        --out->n;
    return 0;
}

/* Whether every point of the subpath lies on one line: it encloses nothing,
 * and its edges, traversed there and back, add nothing to a winding number or
 * a crossing count, under either fill rule. */
static int path_is_flat(const NSVGpath* p) {
    const int n = p->npts;
    int far = 0;
    float best = 0.0f;
    for (int i = 1; i < n; ++i) {
        const float dx = p->pts[(size_t)i * 2u] - p->pts[0],
                    dy = p->pts[(size_t)i * 2u + 1u] - p->pts[1];
        if (dx * dx + dy * dy > best) {
            best = dx * dx + dy * dy;
            far = i;
        }
    }
    if (best <= 0.0f)
        return 1;
    const float lx = p->pts[(size_t)far * 2u] - p->pts[0],
                ly = p->pts[(size_t)far * 2u + 1u] - p->pts[1];
    const float len = sqrtf(best);
    for (int i = 1; i < n; ++i) {
        const float dx = p->pts[(size_t)i * 2u] - p->pts[0],
                    dy = p->pts[(size_t)i * 2u + 1u] - p->pts[1];
        if (fabsf(dx * ly - dy * lx) / len > TVG_LINE_EPSILON)
            return 0;
    }
    return 1;
}

static double orient(tvg_ept_t a, tvg_ept_t b, tvg_ept_t c) {
    return ((double)b.x - a.x) * ((double)c.y - a.y) - ((double)b.y - a.y) * ((double)c.x - a.x);
}

/* Whether point p, collinear with segment ab, lies on it (ends included). */
static int on_segment(tvg_ept_t a, tvg_ept_t b, tvg_ept_t p) {
    return p.x >= (a.x < b.x ? a.x : b.x) && p.x <= (a.x > b.x ? a.x : b.x) &&
           p.y >= (a.y < b.y ? a.y : b.y) && p.y <= (a.y > b.y ? a.y : b.y);
}

/* Whether segments ab and cd share a point: they cross, an end of one lies on
 * the other, or they overlap along a line. */
static int segments_meet(tvg_ept_t a, tvg_ept_t b, tvg_ept_t c, tvg_ept_t d) {
    const double d1 = orient(c, d, a), d2 = orient(c, d, b);
    const double d3 = orient(a, b, c), d4 = orient(a, b, d);
    if (((d1 > 0 && d2 < 0) || (d1 < 0 && d2 > 0)) && ((d3 > 0 && d4 < 0) || (d3 < 0 && d4 > 0)))
        return 1;
    return (d1 == 0 && on_segment(c, d, a)) || (d2 == 0 && on_segment(c, d, b)) ||
           (d3 == 0 && on_segment(a, b, c)) || (d4 == 0 && on_segment(a, b, d));
}

/* Edge i of polygon `p` runs from point i to point i + 1, the last back to
 * the first. */
static tvg_ept_t poly_pt(const tvg_poly_t* p, int i) {
    return p->pts[i % p->n];
}

static int polys_cross(const tvg_poly_t* a, const tvg_poly_t* b, int same) {
    for (int i = 0; i < a->n; ++i)
        for (int j = same ? i + 2 : 0; j < b->n; ++j) {
            if (same && i == 0 && j == a->n - 1)
                continue; /* adjacent through the closing edge */
            if (segments_meet(poly_pt(a, i), poly_pt(a, i + 1), poly_pt(b, j), poly_pt(b, j + 1)))
                return 1;
        }
    return 0;
}

static int point_in_poly(tvg_ept_t pt, const tvg_poly_t* p) {
    int in = 0;
    for (int i = 0, j = p->n - 1; i < p->n; j = i++) {
        const tvg_ept_t a = p->pts[i], b = p->pts[j];
        if ((a.y > pt.y) != (b.y > pt.y) && pt.x < (b.x - a.x) * (pt.y - a.y) / (b.y - a.y) + a.x)
            in = !in;
    }
    return in;
}

static int poly_orientation(const tvg_poly_t* p) {
    double area = 0.0;
    for (int i = 0, j = p->n - 1; i < p->n; j = i++)
        area += ((double)p->pts[j].x * p->pts[i].y) - ((double)p->pts[i].x * p->pts[j].y);
    return area > 0.0 ? 1 : (area < 0.0 ? -1 : 0);
}

/* Whether a non-zero fill of `shape` covers exactly what an even-odd fill
 * does. Checked on the subpaths flattened: no edge meets another (crossing,
 * touching or running along it) except where consecutive edges join, and
 * inside every subpath the winding number is non-zero exactly when the
 * subpath sits at an even nesting depth (an odd number of subpaths around the
 * point, itself included). */
static int nonzero_is_evenodd(tvg_enc_t* e, const NSVGshape* shape) {
    int n = 0;
    for (const NSVGpath* p = shape->paths; p; p = p->next)
        n += path_cubics(p) > 0 && !path_is_flat(p);
    tvg_poly_t* polys = (tvg_poly_t*)calloc((size_t)(n ? n : 1), sizeof(tvg_poly_t));
    if (!polys) {
        e->err = TVG_ERR_NOMEM;
        return -1;
    }
    int k = 0, ok = 1;
    for (const NSVGpath* p = shape->paths; p && ok; p = p->next)
        if (path_cubics(p) > 0 && !path_is_flat(p)) {
            if (flatten(p, &polys[k]) != 0) {
                e->err = TVG_ERR_NOMEM;
                ok = -1;
                break;
            }
            ++k;
        }
    for (int i = 0; i < k && ok == 1; ++i)
        for (int j = i; j < k && ok == 1; ++j)
            if (polys_cross(&polys[i], &polys[j], i == j))
                ok = 0;
    for (int i = 0; i < k && ok == 1; ++i) {
        int depth = 1;
        int winding = poly_orientation(&polys[i]);
        for (int j = 0; j < k; ++j)
            if (j != i && point_in_poly(polys[i].pts[0], &polys[j])) {
                ++depth;
                winding += poly_orientation(&polys[j]);
            }
        if ((winding != 0) != ((depth % 2) == 1))
            ok = 0;
    }
    for (int i = 0; i < k; ++i)
        free(polys[i].pts);
    free(polys);
    return ok;
}

/* Refuse what TinyVG would draw differently from nanosvg in `shape`. */
static int shape_check(tvg_enc_t* e, const NSVGshape* s, int fill, int stroke) {
    if (fill && s->fillRule == NSVG_FILLRULE_NONZERO) {
        const int same = nonzero_is_evenodd(e, s);
        if (same < 0)
            return -1;
        if (!same)
            return unsupported(e, "non-zero fill that differs from even-odd");
    }
    if (!stroke)
        return 0;
    if (s->strokeDashCount > 0)
        return unsupported(e, "dashed stroke");
    if (s->strokeWidth < TVG_MIN_LINE_WIDTH)
        return unsupported(e, "stroke thinner than 0.7 units");
    for (const NSVGpath* p = s->paths; p; p = p->next) {
        if (path_cubics(p) == 0)
            continue;
        if (!p->closed && s->strokeLineCap != NSVG_CAP_ROUND)
            return unsupported(e, "open stroke without round caps");
        if (s->strokeLineJoin != NSVG_JOIN_ROUND && path_has_corner(p))
            return unsupported(e, "stroke corner without a round join");
    }
    return 0;
}

/* ---- path encoding (§ 3.5) ----------------------------------------------- */

/* Nodes of path `p` as written: one per cubic, plus a close for a closed
 * stroke. */
static uint32_t path_nodes(const NSVGpath* p, int close) {
    return (uint32_t)path_cubics(p) + (close && p->closed ? 1u : 0u);
}

/* Whether cubic `c` (8 floats) draws its chord: both controls on the chord
 * between its ends. */
static int cubic_is_line(const float* c) {
    const float dx = c[6] - c[0], dy = c[7] - c[1];
    const float len2 = dx * dx + dy * dy;
    for (int k = 1; k <= 2; ++k) {
        const float px = c[2 * k] - c[0], py = c[2 * k + 1] - c[1];
        if (len2 <= 0.0f) {
            if (px * px + py * py > TVG_LINE_EPSILON * TVG_LINE_EPSILON)
                return 0;
            continue;
        }
        const float t = (px * dx + py * dy) / len2;
        const float dist = fabsf(px * dy - py * dx) / sqrtf(len2);
        if (t < 0.0f || t > 1.0f || dist > TVG_LINE_EPSILON)
            return 0;
    }
    return 1;
}

static void put_path(tvg_enc_t* e, const NSVGshape* s, int close) {
    for (const NSVGpath* p = s->paths; p; p = p->next)
        if (path_cubics(p) > 0)
            buf_varuint(&e->out, path_nodes(p, close) - 1u);
    for (const NSVGpath* p = s->paths; p; p = p->next) {
        const int n = path_cubics(p);
        if (n == 0)
            continue;
        put_point(e, p->pts[0], p->pts[1]);
        for (int i = 0; i < n; ++i) {
            const float* c = &p->pts[(size_t)i * 6u];
            if (!cubic_is_line(c)) {
                buf_u8(&e->out, 3);
                put_point(e, c[2], c[3]);
                put_point(e, c[4], c[5]);
                put_point(e, c[6], c[7]);
            } else if (c[7] == c[1]) {
                buf_u8(&e->out, 1);
                put_unit(e, c[6]);
            } else if (c[6] == c[0]) {
                buf_u8(&e->out, 2);
                put_unit(e, c[7]);
            } else {
                buf_u8(&e->out, 0);
                put_point(e, c[6], c[7]);
            }
        }
        if (close && p->closed)
            buf_u8(&e->out, 6);
    }
}

static uint32_t shape_segments(const NSVGshape* s) {
    uint32_t n = 0;
    for (const NSVGpath* p = s->paths; p; p = p->next)
        n += path_cubics(p) > 0;
    return n;
}

/* ---- range selection ----------------------------------------------------- */

static float max_abs(float m, float v) {
    v = fabsf(v);
    return v > m ? v : m;
}

/* The largest magnitude written: every path point and stroke width, and
 * every gradient point of a style put_shape writes (pass 1 records those in
 * style_extent). */
static float image_extent(const tvg_enc_t* e, const NSVGimage* image) {
    float m = e->style_extent;
    for (const NSVGshape* s = image->shapes; s; s = s->next) {
        if (!(s->flags & NSVG_FLAGS_VISIBLE))
            continue;
        for (const NSVGpath* p = s->paths; p; p = p->next)
            for (int i = 0; i < p->npts * 2; ++i)
                m = max_abs(m, p->pts[i]);
        m = max_abs(m, s->strokeWidth);
    }
    return m;
}

/* Pick the narrowest coordinate range that holds `extent` with units of at
 * most `size` / TVG_STEPS, then the finest scale (up to 1/2048) that range
 * holds it at. */
static int choose_range(tvg_enc_t* e, float extent, float size) {
    static const struct {
        uint32_t range;
        double max;
    } ranges[] = {{1, 127.0}, {0, 32767.0}, {2, 2147483647.0}};
    uint32_t min_scale = 0;
    while (min_scale < TVG_MAX_SCALE && 1.0 / (double)(1u << min_scale) > (double)size / TVG_STEPS)
        ++min_scale;
    for (int i = 0; i < 3; ++i) {
        if ((double)extent * (double)(1u << min_scale) > ranges[i].max)
            continue;
        e->range = ranges[i].range;
        e->scale = min_scale;
        while (e->scale < TVG_MAX_SCALE &&
               (double)extent * (double)(1u << (e->scale + 1u)) <= ranges[i].max)
            ++e->scale;
        return 0;
    }
    e->err = TVG_ERR_RANGE;
    return -1;
}

/* ---- document ------------------------------------------------------------ */

/* Paint order of a shape: fill before stroke unless paint-order says
 * otherwise. */
static int stroke_first(const NSVGshape* s) {
    for (int k = 0; k < 3; ++k) {
        const int part = (s->paintOrder >> (2 * k)) & 0x3;
        if (part == NSVG_PAINT_FILL)
            return 0;
        if (part == NSVG_PAINT_STROKE)
            return 1;
    }
    return 0;
}

static void put_fill(tvg_enc_t* e, const NSVGshape* s, const tvg_estyle_t* fs) {
    buf_u8(&e->out, (uint8_t)(3u | (fs->kind << 6)));
    buf_varuint(&e->out, shape_segments(s) - 1u);
    put_style(e, fs);
    put_path(e, s, 0);
}

static void put_stroke(tvg_enc_t* e, const NSVGshape* s, const tvg_estyle_t* ls) {
    buf_u8(&e->out, (uint8_t)(7u | (ls->kind << 6)));
    buf_varuint(&e->out, shape_segments(s) - 1u);
    put_style(e, ls);
    put_unit(e, s->strokeWidth);
    put_path(e, s, 1);
}

/* Whether a fill of `s` covers anything: some subpath is not flat. */
static int shape_encloses(const NSVGshape* s) {
    for (const NSVGpath* p = s->paths; p; p = p->next)
        if (path_cubics(p) > 0 && !path_is_flat(p))
            return 1;
    return 0;
}

static int put_shape(tvg_enc_t* e, const NSVGshape* s) {
    if (!(s->flags & NSVG_FLAGS_VISIBLE) || shape_segments(s) == 0)
        return 0;
    /* SVG's default black fill also applies to lines; a fill of nothing but
     * flat subpaths draws nothing and is left out. */
    const int fill = s->fill.type != NSVG_PAINT_NONE && shape_encloses(s);
    const int stroke = s->stroke.type != NSVG_PAINT_NONE && s->strokeWidth > 0.0f;
    if (!fill && !stroke)
        return 0;
    if (shape_check(e, s, fill, stroke) != 0)
        return -1;
    tvg_estyle_t fs, ls;
    if ((fill && make_style(e, &s->fill, s->opacity, &fs) != 0) ||
        (stroke && make_style(e, &s->stroke, s->opacity, &ls) != 0))
        return -1;
    const tvg_estyle_t* styles[2] = {fill ? &fs : NULL, stroke ? &ls : NULL};
    for (int k = 0; k < 2; ++k)
        if (styles[k] && styles[k]->kind != 0) {
            e->style_extent = max_abs(e->style_extent, styles[k]->p0x);
            e->style_extent = max_abs(e->style_extent, styles[k]->p0y);
            e->style_extent = max_abs(e->style_extent, styles[k]->p1x);
            e->style_extent = max_abs(e->style_extent, styles[k]->p1y);
        }
    const uint32_t segments = shape_segments(s);
    if (fill && stroke && !stroke_first(s) && segments <= 64) {
        /* Outline fill path: the fill, then its outline (§ 3.6, command 10).
         * The outline is the path as written, closed segments closed. */
        buf_u8(&e->out, (uint8_t)(10u | (fs.kind << 6)));
        buf_u8(&e->out, (uint8_t)((segments - 1u) | (ls.kind << 6)));
        put_style(e, &fs);
        put_style(e, &ls);
        put_unit(e, s->strokeWidth);
        put_path(e, s, 1);
        return 0;
    }
    if (fill && stroke && stroke_first(s)) {
        put_stroke(e, s, &ls);
        put_fill(e, s, &fs);
        return 0;
    }
    if (fill)
        put_fill(e, s, &fs);
    if (stroke)
        put_stroke(e, s, &ls);
    return 0;
}

tvg_status_t tvg_encode(const NSVGimage* image, uint8_t** out, size_t* out_len,
                        const char** detail) {
    if (out)
        *out = NULL;
    if (detail)
        *detail = NULL;
    if (!image || !out || !out_len)
        return TVG_ERR_EMPTY;
    tvg_enc_t e = {0};
    if (!(image->width >= 1.0f) || !(image->height >= 1.0f) ||
        image->width != floorf(image->width) || image->height != floorf(image->height)) {
        if (detail)
            *detail = "image size that is not a whole number of units";
        return TVG_ERR_UNSUPPORTED;
    }

    /* Pass 1: checks, the color table and the extent. Nothing is written. */
    for (const NSVGshape* s = image->shapes; s && e.err == TVG_OK; s = s->next) {
        tvg_buf_t saved = e.out;
        e.out = (tvg_buf_t){0};
        put_shape(&e, s);
        free(e.out.p);
        e.out = saved;
    }
    float extent = e.err == TVG_OK ? image_extent(&e, image) : 0.0f;
    extent = max_abs(extent, image->width);
    extent = max_abs(extent, image->height);
    if (e.err == TVG_OK && e.color_count == 0)
        e.err = TVG_ERR_EMPTY;
    if (e.err == TVG_OK)
        choose_range(&e, extent, image->width > image->height ? image->width : image->height);
    if (e.err == TVG_OK && image->width > (e.range == 1 ? 256.0f : 65536.0f) && e.range != 2)
        e.err = TVG_ERR_RANGE;

    if (e.err == TVG_OK) {
        /* Header (§ 3.3): magic, version, scale | RGBA8888 | range, size. */
        const uint8_t head[4] = {0x72, 0x56, 1, (uint8_t)(e.scale | (e.range << 6))};
        buf_put(&e.out, head, 4);
        const uint32_t wh[2] = {(uint32_t)image->width, (uint32_t)image->height};
        const size_t size_bytes = e.range == 1 ? 1u : e.range == 0 ? 2u : 4u;
        for (int i = 0; i < 2; ++i) {
            /* The largest size of a range is written as 0. */
            const uint64_t v = (uint64_t)wh[i] == ((uint64_t)1 << (8u * size_bytes)) ? 0u : wh[i];
            for (size_t k = 0; k < size_bytes; ++k)
                buf_u8(&e.out, (uint8_t)(v >> (8u * k)));
        }
        buf_varuint(&e.out, e.color_count);
        for (uint32_t i = 0; i < e.color_count; ++i) {
            const uint32_t c = e.colors[i];
            const uint8_t rgba[4] = {
                (uint8_t)c, (uint8_t)(c >> 8), (uint8_t)(c >> 16), (uint8_t)(c >> 24)};
            buf_put(&e.out, rgba, 4);
        }
        /* Pass 2: the commands, against the table pass 1 completed. */
        for (const NSVGshape* s = image->shapes; s && e.err == TVG_OK; s = s->next)
            put_shape(&e, s);
        buf_u8(&e.out, 0); /* end of document */
        if (e.out.oom && e.err == TVG_OK)
            e.err = TVG_ERR_NOMEM;
    }
    free(e.colors);
    if (e.err != TVG_OK) {
        free(e.out.p);
        if (detail)
            *detail = e.detail;
        return e.err;
    }
    *out = e.out.p;
    *out_len = e.out.n;
    return TVG_OK;
}
