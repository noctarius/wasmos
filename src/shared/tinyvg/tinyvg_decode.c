/* tinyvg_decode.c - TinyVG document -> nanosvg image (tinyvg.h).
 *
 * Section references are to the TinyVG specification, revision 1.0; behavior
 * the specification leaves open follows the TinyVG SDK reference renderer
 * (src/lib/rendering.zig), as tinyvg.h lists. */

#include <math.h>
#include <stdlib.h>
#include <string.h>

#include "tinyvg.h"

/* The reference draws a line at least 0.35 units in half width. */
#define TVG_MIN_LINE_WIDTH 0.7f
/* Stops that approximate one linear-light gradient in nanosvg, which
 * interpolates between stops in sRGB. */
#define TVG_GRADIENT_STOPS 17
/* Pieces a tapering path instruction is split into, each stroked at the width
 * the reference reaches at its middle. */
#define TVG_TAPER_PIECES 8
/* The reference's "same point" tolerance for arc end points. */
#define TVG_ARC_EPSILON 1e-5f
#define TVG_PI 3.14159265358979323846f

typedef struct {
    float x, y;
} tvg_pt_t;

typedef struct {
    float r, g, b, a; /* sRGB, 0..1 */
} tvg_color_t;

typedef struct {
    uint32_t kind; /* 0 flat, 1 linear, 2 radial (§ Style) */
    uint32_t c0, c1;
    tvg_pt_t p0, p1;
} tvg_style_t;

/* A growing array of floats: a nanosvg path's points, x0,y0 then three points
 * per cubic segment. */
typedef struct {
    float* v;
    size_t n;
    size_t cap;
} tvg_floats_t;

typedef struct {
    const uint8_t* p;
    size_t len;
    size_t at;
    uint32_t scale; /* fraction bits of a unit */
    uint32_t range; /* 0 default (16 bit), 1 reduced (8 bit), 2 enhanced (32 bit) */
    uint32_t color_count;
    tvg_color_t* colors;
    NSVGimage* image;
    NSVGshape* tail;
    /* The path path_attach appended last, and the shape it belongs to: the
     * next path of that shape links after it. Shapes live until the image is
     * deleted, so the pointer stays valid. */
    NSVGshape* attach_shape;
    NSVGpath* attach_path;
    tvg_status_t err;
} tvg_dec_t;

/* ---- reading ------------------------------------------------------------- */

static int fail(tvg_dec_t* d, tvg_status_t err) {
    if (d->err == TVG_OK)
        d->err = err;
    return -1;
}

static int rd_u8(tvg_dec_t* d, uint8_t* out) {
    if (d->at >= d->len)
        return fail(d, TVG_ERR_TRUNCATED);
    *out = d->p[d->at++];
    return 0;
}

static int rd_bytes(tvg_dec_t* d, size_t n, const uint8_t** out) {
    if (d->len - d->at < n)
        return fail(d, TVG_ERR_TRUNCATED);
    *out = d->p + d->at;
    d->at += n;
    return 0;
}

/* VarUInt (§ 3.1): 7 bits per byte, least significant first, at most 5 bytes
 * and 32 bits. */
static int rd_varuint(tvg_dec_t* d, uint32_t* out) {
    uint32_t v = 0;
    for (uint32_t i = 0;; ++i) {
        uint8_t b;
        if (rd_u8(d, &b) != 0)
            return -1;
        if (i == 4 && (b & 0xF0u) != 0)
            return fail(d, TVG_ERR_VARUINT);
        v |= (uint32_t)(b & 0x7Fu) << (7u * i);
        if (!(b & 0x80u))
            break;
    }
    *out = v;
    return 0;
}

/* A count encoded as VarUInt (count - 1). Every element takes at least one
 * byte, so a count beyond the bytes left is truncated data, refused before it
 * sizes an allocation. */
static int rd_count(tvg_dec_t* d, uint32_t* out) {
    uint32_t v;
    if (rd_varuint(d, &v) != 0)
        return -1;
    if ((uint64_t)v + 1u > (uint64_t)(d->len - d->at))
        return fail(d, TVG_ERR_TRUNCATED);
    *out = v + 1u;
    return 0;
}

/* A Unit (§ 3.2): a signed fixed-point number of the coordinate range's width
 * with `scale` fraction bits. */
static int rd_unit(tvg_dec_t* d, float* out) {
    const uint8_t* b;
    int64_t raw;
    if (d->range == 1) {
        if (rd_bytes(d, 1, &b) != 0)
            return -1;
        raw = b[0] < 0x80u ? (int64_t)b[0] : (int64_t)b[0] - 256;
    } else if (d->range == 0) {
        if (rd_bytes(d, 2, &b) != 0)
            return -1;
        const uint32_t u = (uint32_t)b[0] | ((uint32_t)b[1] << 8);
        raw = u < 0x8000u ? (int64_t)u : (int64_t)u - 65536;
    } else {
        if (rd_bytes(d, 4, &b) != 0)
            return -1;
        raw = (int32_t)((uint32_t)b[0] | ((uint32_t)b[1] << 8) | ((uint32_t)b[2] << 16) |
                        ((uint32_t)b[3] << 24));
    }
    *out = (float)((double)raw / (double)(1u << d->scale));
    return 0;
}

static int rd_point(tvg_dec_t* d, tvg_pt_t* out) {
    return (rd_unit(d, &out->x) != 0 || rd_unit(d, &out->y) != 0) ? -1 : 0;
}

static int rd_color_index(tvg_dec_t* d, uint32_t* out) {
    if (rd_varuint(d, out) != 0)
        return -1;
    return *out < d->color_count ? 0 : fail(d, TVG_ERR_COLOR_INDEX);
}

/* Style (§ 3.4) of `kind`: a flat color index, or two points and two color
 * indices for a gradient. */
static int rd_style(tvg_dec_t* d, uint32_t kind, tvg_style_t* s) {
    memset(s, 0, sizeof(*s));
    s->kind = kind;
    if (kind == 0)
        return rd_color_index(d, &s->c0);
    if (kind > 2)
        return fail(d, TVG_ERR_STYLE);
    if (rd_point(d, &s->p0) != 0 || rd_point(d, &s->p1) != 0 || rd_color_index(d, &s->c0) != 0 ||
        rd_color_index(d, &s->c1) != 0)
        return -1;
    return 0;
}

static float min_f(float a, float b) {
    return a < b ? a : b;
}

static float max_f(float a, float b) {
    return a > b ? a : b;
}

static float clamp01(float v) {
    return v > 0.0f ? (v < 1.0f ? v : 1.0f) : 0.0f; /* NaN -> 0 */
}

static float u32_to_f32(const uint8_t* b) {
    uint32_t u =
        (uint32_t)b[0] | ((uint32_t)b[1] << 8) | ((uint32_t)b[2] << 16) | ((uint32_t)b[3] << 24);
    float f;
    memcpy(&f, &u, sizeof(f));
    return f;
}

/* Header and color table (§ 3.3). */
static int rd_header(tvg_dec_t* d) {
    const uint8_t* b;
    if (rd_bytes(d, 4, &b) != 0)
        return -1;
    if (b[0] != 0x72 || b[1] != 0x56)
        return fail(d, TVG_ERR_MAGIC);
    if (b[2] != 1)
        return fail(d, TVG_ERR_VERSION);
    d->scale = b[3] & 0x0Fu;
    const uint32_t encoding = (b[3] >> 4) & 0x3u;
    d->range = (b[3] >> 6) & 0x3u;
    if (encoding == 3 || d->range == 3)
        return fail(d, TVG_ERR_ENCODING);

    /* Width and height take the coordinate range's width, unsigned; 0 is the
     * largest value plus one, as the reference reads it. */
    const size_t size_bytes = d->range == 1 ? 1u : d->range == 0 ? 2u : 4u;
    double wh[2];
    for (int i = 0; i < 2; ++i) {
        if (rd_bytes(d, size_bytes, &b) != 0)
            return -1;
        uint64_t v = 0;
        for (size_t k = 0; k < size_bytes; ++k)
            v |= (uint64_t)b[k] << (8u * k);
        wh[i] = v ? (double)v : (double)((uint64_t)1 << (8u * size_bytes));
    }

    uint32_t count;
    if (rd_varuint(d, &count) != 0)
        return -1;
    const size_t color_bytes = encoding == 0 ? 4u : encoding == 1 ? 2u : 16u;
    if ((uint64_t)count * color_bytes > (uint64_t)(d->len - d->at))
        return fail(d, TVG_ERR_TRUNCATED);
    d->colors = (tvg_color_t*)malloc((count ? count : 1u) * sizeof(tvg_color_t));
    if (!d->colors)
        return fail(d, TVG_ERR_NOMEM);
    d->color_count = count;
    for (uint32_t i = 0; i < count; ++i) {
        tvg_color_t* c = &d->colors[i];
        if (rd_bytes(d, color_bytes, &b) != 0)
            return -1;
        if (encoding == 0) {
            c->r = b[0] / 255.0f;
            c->g = b[1] / 255.0f;
            c->b = b[2] / 255.0f;
            c->a = b[3] / 255.0f;
        } else if (encoding == 1) {
            const uint32_t v = (uint32_t)b[0] | ((uint32_t)b[1] << 8);
            c->r = (float)(v & 0x1Fu) / 31.0f;
            c->g = (float)((v >> 5) & 0x3Fu) / 63.0f;
            c->b = (float)((v >> 11) & 0x1Fu) / 31.0f;
            c->a = 1.0f;
        } else {
            c->r = clamp01(u32_to_f32(b));
            c->g = clamp01(u32_to_f32(b + 4));
            c->b = clamp01(u32_to_f32(b + 8));
            c->a = clamp01(u32_to_f32(b + 12));
        }
    }

    d->image = (NSVGimage*)calloc(1, sizeof(NSVGimage));
    if (!d->image)
        return fail(d, TVG_ERR_NOMEM);
    d->image->width = (float)wh[0];
    d->image->height = (float)wh[1];
    return 0;
}

/* ---- nanosvg construction ------------------------------------------------ */

static uint8_t to_u8(float v) {
    return (uint8_t)(clamp01(v) * 255.0f + 0.5f);
}

/* nanosvg's color word: R in bits 0-7, then G, B, A. */
static unsigned int nsvg_color(tvg_color_t c) {
    return (unsigned int)to_u8(c.r) | ((unsigned int)to_u8(c.g) << 8) |
           ((unsigned int)to_u8(c.b) << 16) | ((unsigned int)to_u8(c.a) << 24);
}

static float gamma_lerp(float a, float b, float t) {
    const float la = powf(a, 2.2f);
    const float lb = powf(b, 2.2f);
    return powf(la + (lb - la) * t, 1.0f / 2.2f);
}

/* nanosvg keeps a gradient's transform inverted: image space -> gradient
 * space. */
static void xform_inverse(float* inv, const float* t) {
    const double det = (double)t[0] * t[3] - (double)t[2] * t[1];
    const double id = 1.0 / det;
    inv[0] = (float)(t[3] * id);
    inv[2] = (float)(-t[2] * id);
    inv[4] = (float)(((double)t[2] * t[5] - (double)t[3] * t[4]) * id);
    inv[1] = (float)(-t[1] * id);
    inv[3] = (float)(t[0] * id);
    inv[5] = (float)(((double)t[1] * t[4] - (double)t[0] * t[5]) * id);
}

/* Fill `paint` from `s`. A gradient whose two points coincide draws the color
 * the reference draws there: the first for a linear gradient (every point is
 * at or before its start), the second for a radial one (every point is at or
 * past its radius). */
static int make_paint(tvg_dec_t* d, const tvg_style_t* s, NSVGpaint* paint) {
    const float dx = s->p1.x - s->p0.x;
    const float dy = s->p1.y - s->p0.y;
    const float len2 = dx * dx + dy * dy;
    if (s->kind == 0 || !(len2 > 0.0f)) {
        paint->type = NSVG_PAINT_COLOR;
        paint->color = nsvg_color(d->colors[s->kind == 2 ? s->c1 : s->c0]);
        return 0;
    }
    const tvg_color_t c0 = d->colors[s->c0];
    const tvg_color_t c1 = d->colors[s->c1];
    const int same_rgb = c0.r == c1.r && c0.g == c1.g && c0.b == c1.b;
    const int n = same_rgb ? 2 : TVG_GRADIENT_STOPS;
    NSVGgradient* g =
        (NSVGgradient*)malloc(sizeof(NSVGgradient) + (size_t)(n - 1) * sizeof(NSVGgradientStop));
    if (!g)
        return fail(d, TVG_ERR_NOMEM);
    memset(g, 0, sizeof(*g));
    g->spread = NSVG_SPREAD_PAD;
    g->nstops = n;
    for (int i = 0; i < n; ++i) {
        const float t = (float)i / (float)(n - 1);
        tvg_color_t c;
        c.r = gamma_lerp(c0.r, c1.r, t);
        c.g = gamma_lerp(c0.g, c1.g, t);
        c.b = gamma_lerp(c0.b, c1.b, t);
        c.a = c0.a + (c1.a - c0.a) * t;
        g->stops[i].color = nsvg_color(c);
        g->stops[i].offset = t;
    }
    /* Gradient space -> image space. Linear: v runs 0..1 from p0 to p1 and u
     * along the iso-lines, the axes nanosvg's parser builds. Radial: the unit
     * circle onto the circle of radius |p1 - p0| around p0. */
    float fwd[6];
    if (s->kind == 1) {
        paint->type = NSVG_PAINT_LINEAR_GRADIENT;
        fwd[0] = dy;
        fwd[1] = -dx;
        fwd[2] = dx;
        fwd[3] = dy;
    } else {
        paint->type = NSVG_PAINT_RADIAL_GRADIENT;
        const float r = sqrtf(len2);
        fwd[0] = r;
        fwd[1] = 0.0f;
        fwd[2] = 0.0f;
        fwd[3] = r;
    }
    fwd[4] = s->p0.x;
    fwd[5] = s->p0.y;
    xform_inverse(g->xform, fwd);
    paint->gradient = g;
    return 0;
}

static NSVGshape* shape_add(tvg_dec_t* d) {
    NSVGshape* s = (NSVGshape*)calloc(1, sizeof(NSVGshape));
    if (!s) {
        fail(d, TVG_ERR_NOMEM);
        return NULL;
    }
    s->fill.type = NSVG_PAINT_NONE;
    s->stroke.type = NSVG_PAINT_NONE;
    s->opacity = 1.0f;
    s->strokeLineJoin = NSVG_JOIN_ROUND;
    s->strokeLineCap = NSVG_CAP_ROUND;
    s->miterLimit = 4.0f;
    s->fillRule = NSVG_FILLRULE_EVENODD;
    s->paintOrder = NSVG_PAINT_FILL | (NSVG_PAINT_STROKE << 2) | (NSVG_PAINT_MARKERS << 4);
    s->flags = NSVG_FLAGS_VISIBLE;
    s->xform[0] = 1.0f;
    s->xform[3] = 1.0f;
    if (d->tail)
        d->tail->next = s;
    else
        d->image->shapes = s;
    d->tail = s;
    return s;
}

static int floats_push(tvg_dec_t* d, tvg_floats_t* f, float v) {
    if (f->n == f->cap) {
        const size_t cap = f->cap ? f->cap * 2u : 32u;
        float* grown = (float*)realloc(f->v, cap * sizeof(float));
        if (!grown)
            return fail(d, TVG_ERR_NOMEM);
        f->v = grown;
        f->cap = cap;
    }
    f->v[f->n++] = v;
    return 0;
}

static int floats_pt(tvg_dec_t* d, tvg_floats_t* f, tvg_pt_t p) {
    return (floats_push(d, f, p.x) != 0 || floats_push(d, f, p.y) != 0) ? -1 : 0;
}

/* Move the points of `f` (a start point and at least one cubic) into a new
 * path of `shape`; `f` is left empty. Fewer points add nothing. */
static int path_attach(tvg_dec_t* d, NSVGshape* shape, tvg_floats_t* f, int closed) {
    if (f->n < 8) {
        f->n = 0;
        return 0;
    }
    NSVGpath* path = (NSVGpath*)calloc(1, sizeof(NSVGpath));
    if (!path)
        return fail(d, TVG_ERR_NOMEM);
    path->pts = f->v;
    path->npts = (int)(f->n / 2u);
    path->closed = (char)(closed != 0);
    path->bounds[0] = path->bounds[2] = f->v[0];
    path->bounds[1] = path->bounds[3] = f->v[1];
    for (size_t i = 2; i + 1 < f->n; i += 2) {
        path->bounds[0] = min_f(path->bounds[0], f->v[i]);
        path->bounds[1] = min_f(path->bounds[1], f->v[i + 1]);
        path->bounds[2] = max_f(path->bounds[2], f->v[i]);
        path->bounds[3] = max_f(path->bounds[3], f->v[i + 1]);
    }
    f->v = NULL;
    f->n = f->cap = 0;
    NSVGpath** link = &shape->paths;
    if (d->attach_shape == shape && d->attach_path)
        link = &d->attach_path->next;
    while (*link)
        link = &(*link)->next;
    *link = path;
    d->attach_shape = shape;
    d->attach_path = path;
    if (shape->paths == path) {
        memcpy(shape->bounds, path->bounds, sizeof(shape->bounds));
    } else {
        shape->bounds[0] = min_f(shape->bounds[0], path->bounds[0]);
        shape->bounds[1] = min_f(shape->bounds[1], path->bounds[1]);
        shape->bounds[2] = max_f(shape->bounds[2], path->bounds[2]);
        shape->bounds[3] = max_f(shape->bounds[3], path->bounds[3]);
    }
    return 0;
}

/* ---- geometry ------------------------------------------------------------ */

/* One cubic Bezier segment: start, two controls, end. */
typedef struct {
    tvg_pt_t p[4];
} tvg_cubic_t;

/* The cubics of one path instruction (an arc takes up to 5). */
typedef struct {
    tvg_cubic_t c[8];
    int n;
} tvg_cubics_t;

static tvg_pt_t lerp_pt(tvg_pt_t a, tvg_pt_t b, float t) {
    tvg_pt_t r = {a.x + (b.x - a.x) * t, a.y + (b.y - a.y) * t};
    return r;
}

static void cubics_line(tvg_cubics_t* out, tvg_pt_t a, tvg_pt_t b) {
    tvg_cubic_t* c = &out->c[out->n++];
    c->p[0] = a;
    c->p[1] = lerp_pt(a, b, 1.0f / 3.0f);
    c->p[2] = lerp_pt(a, b, 2.0f / 3.0f);
    c->p[3] = b;
}

/* The arc from p0 to p1 on a circle of `radius`, constructed as the
 * reference's renderCircle does: the centre lies left of p0 -> p1 for
 * (turn_left && large_arc) || (!turn_left && !large_arc); a radius shorter
 * than half the chord (beyond a 0.03 square-unit slack) or negative becomes
 * half the chord; the arc turns by -arc when turning left, else +arc, in the
 * y-down image plane. */
static void cubics_circle(tvg_cubics_t* out, tvg_pt_t p0, tvg_pt_t p1, float radius, int large_arc,
                          int turn_left) {
    float r = radius;
    const int left_side = (turn_left && large_arc) || (!turn_left && !large_arc);
    const tvg_pt_t delta = {(p1.x - p0.x) * 0.5f, (p1.y - p0.y) * 0.5f};
    const tvg_pt_t mid = {p0.x + delta.x, p0.y + delta.y};
    const tvg_pt_t rv = left_side ? (tvg_pt_t){-delta.y, delta.x} : (tvg_pt_t){delta.y, -delta.x};
    const float len2 = rv.x * rv.x + rv.y * rv.y;
    if (len2 - 0.03f > r * r || r < 0.0f)
        r = sqrtf(len2);
    float k = r * r / len2 - 1.0f;
    k = sqrtf(k > 0.0f ? k : 0.0f);
    const tvg_pt_t centre = {mid.x + rv.x * k, mid.y + rv.y * k};
    float q = sqrtf(len2) / r;
    q = q < -1.0f ? -1.0f : (q > 1.0f ? 1.0f : q);
    const float angle = asinf(q) * 2.0f;
    const float arc = large_arc ? (2.0f * TVG_PI - angle) : angle;
    const float sweep = turn_left ? -arc : arc;

    int pieces = (int)ceilf(fabsf(sweep) / (TVG_PI * 0.5f) - 1e-4f);
    if (pieces < 1)
        pieces = 1;
    if (pieces > 4)
        pieces = 4;
    const float step = sweep / (float)pieces;
    const float h = 4.0f / 3.0f * tanf(step * 0.25f);
    tvg_pt_t v = {p0.x - centre.x, p0.y - centre.y};
    for (int i = 0; i < pieces; ++i) {
        const float cs = cosf(step);
        const float sn = sinf(step);
        const tvg_pt_t w = {v.x * cs - v.y * sn, v.x * sn + v.y * cs};
        tvg_cubic_t* c = &out->c[out->n++];
        c->p[0] = (tvg_pt_t){centre.x + v.x, centre.y + v.y};
        c->p[1] = (tvg_pt_t){centre.x + v.x - h * v.y, centre.y + v.y + h * v.x};
        c->p[2] = (tvg_pt_t){centre.x + w.x + h * w.y, centre.y + w.y - h * w.x};
        c->p[3] = (tvg_pt_t){centre.x + w.x, centre.y + w.y};
        v = w;
    }
    out->c[0].p[0] = p0;
    out->c[out->n - 1].p[3] = p1;
}

static tvg_pt_t apply2(const float m[4], tvg_pt_t p) {
    tvg_pt_t r = {p.x * m[0] + p.y * m[1], p.x * m[2] + p.y * m[3]};
    return r;
}

/* The reference's renderEllipse: map the ellipse onto a circle (rotate by
 * -rotation degrees, scale y by radius_x / radius_y, both shrunk by the factor
 * that lets sqrt(rx^2 + ry^2) span half the chord), take the circle arc of
 * radius radius_x times that factor, map back. A zero radius draws the chord,
 * as SVG does. */
static void cubics_ellipse(tvg_cubics_t* out, tvg_pt_t p0, tvg_pt_t p1, float rx, float ry,
                           float rotation, int large_arc, int turn_left) {
    if (rx == 0.0f || ry == 0.0f) {
        cubics_line(out, p0, p1);
        return;
    }
    const float dx = p1.x - p0.x;
    const float dy = p1.y - p0.y;
    const float radius_min = sqrtf(dx * dx + dy * dy) * 0.5f;
    const float radius_lim = sqrtf(rx * rx + ry * ry);
    const float up = radius_lim < radius_min ? radius_min / radius_lim : 1.0f;
    const float ratio = rx / ry;
    const float a = -rotation * TVG_PI / 180.0f;
    const float c = cosf(a);
    const float s = sinf(a);
    const float to[4] = {c / up, -s / up, s / up * ratio, c / up * ratio};
    const float det = to[0] * to[3] - to[1] * to[2];
    const float back[4] = {to[3] / det, -to[1] / det, -to[2] / det, to[0] / det};
    const int first = out->n;
    cubics_circle(out, apply2(to, p0), apply2(to, p1), rx * up, large_arc, turn_left);
    for (int i = first; i < out->n; ++i)
        for (int k = 0; k < 4; ++k)
            out->c[i].p[k] = apply2(back, out->c[i].p[k]);
    out->c[first].p[0] = p0;
    out->c[out->n - 1].p[3] = p1;
}

/* The part of cubic `c` between parameters t0 and t1 (de Casteljau). */
static tvg_cubic_t cubic_part(const tvg_cubic_t* c, float t0, float t1) {
    tvg_cubic_t r;
    /* Split at t1, keep the head; then split the head at t0 / t1. */
    tvg_pt_t a = lerp_pt(c->p[0], c->p[1], t1);
    tvg_pt_t b = lerp_pt(c->p[1], c->p[2], t1);
    tvg_pt_t e = lerp_pt(c->p[2], c->p[3], t1);
    tvg_pt_t ab = lerp_pt(a, b, t1);
    tvg_pt_t be = lerp_pt(b, e, t1);
    tvg_cubic_t head = {{c->p[0], a, ab, lerp_pt(ab, be, t1)}};
    const float u = t1 > 0.0f ? t0 / t1 : 0.0f;
    a = lerp_pt(head.p[0], head.p[1], u);
    b = lerp_pt(head.p[1], head.p[2], u);
    e = lerp_pt(head.p[2], head.p[3], u);
    ab = lerp_pt(a, b, u);
    be = lerp_pt(b, e, u);
    r.p[0] = lerp_pt(ab, be, u);
    r.p[1] = be;
    r.p[2] = e;
    r.p[3] = head.p[3];
    return r;
}

/* ---- strokes ------------------------------------------------------------- */

/* Strokes in one style: runs of constant width share a shape; each width
 * change starts a new one. */
typedef struct {
    tvg_dec_t* d;
    const tvg_style_t* style;
    NSVGshape* shape;
    float shape_width;
    tvg_floats_t path;
    float width;
} tvg_stroker_t;

static int stroker_shape(tvg_stroker_t* st, float width) {
    if (st->shape && st->shape_width == width)
        return 0;
    NSVGshape* s = shape_add(st->d);
    if (!s || make_paint(st->d, st->style, &s->stroke) != 0)
        return -1;
    s->strokeWidth = width > TVG_MIN_LINE_WIDTH ? width : TVG_MIN_LINE_WIDTH;
    st->shape = s;
    st->shape_width = width;
    return 0;
}

static int stroker_flush(tvg_stroker_t* st, int closed) {
    if (st->path.n < 8) {
        st->path.n = 0;
        return 0;
    }
    if (stroker_shape(st, st->width) != 0)
        return -1;
    return path_attach(st->d, st->shape, &st->path, closed);
}

static int stroker_move(tvg_stroker_t* st, tvg_pt_t p) {
    st->path.n = 0;
    return floats_pt(st->d, &st->path, p);
}

static int floats_cubic(tvg_dec_t* d, tvg_floats_t* f, const tvg_cubic_t* c) {
    return (floats_pt(d, f, c->p[1]) != 0 || floats_pt(d, f, c->p[2]) != 0 ||
            floats_pt(d, f, c->p[3]) != 0)
               ? -1
               : 0;
}

/* Stroke the cubics of one instruction, whose width runs from st->width to
 * `width`. Constant width extends the current path; a change is drawn as
 * TVG_TAPER_PIECES pieces per cubic, each at the width the reference
 * interpolates at its middle, and the path resumes at the end. */
static int stroker_cubics(tvg_stroker_t* st, const tvg_cubics_t* cs, float width) {
    if (width == st->width) {
        for (int i = 0; i < cs->n; ++i)
            if (floats_cubic(st->d, &st->path, &cs->c[i]) != 0)
                return -1;
        return 0;
    }
    if (stroker_flush(st, 0) != 0)
        return -1;
    const float w0 = st->width;
    for (int i = 0; i < cs->n; ++i) {
        for (int k = 0; k < TVG_TAPER_PIECES; ++k) {
            const float t0 = (float)k / TVG_TAPER_PIECES;
            const float t1 = (float)(k + 1) / TVG_TAPER_PIECES;
            const tvg_cubic_t part = cubic_part(&cs->c[i], t0, t1);
            const float f = ((float)i + (t0 + t1) * 0.5f) / (float)cs->n;
            st->width = w0 + (width - w0) * f;
            if (stroker_move(st, part.p[0]) != 0 || floats_cubic(st->d, &st->path, &part) != 0 ||
                stroker_flush(st, 0) != 0)
                return -1;
        }
    }
    st->width = width;
    return stroker_move(st, cs->c[cs->n - 1].p[3]);
}

static void stroker_free(tvg_stroker_t* st) {
    free(st->path.v);
    st->path.v = NULL;
}

/* ---- paths (§ 3.5) ------------------------------------------------------- */

/* Decode a path of `segments` segments. Each segment's outline goes to
 * `fill` as a closed subpath (when not NULL), and is stroked through `st`
 * (when not NULL) starting at `line_width`. */
static int rd_path(tvg_dec_t* d, uint32_t segments, NSVGshape* fill, tvg_stroker_t* st,
                   float line_width) {
    uint32_t* lengths = (uint32_t*)malloc(segments * sizeof(uint32_t));
    if (!lengths)
        return fail(d, TVG_ERR_NOMEM);
    int rc = 0;
    for (uint32_t i = 0; i < segments && rc == 0; ++i)
        rc = rd_count(d, &lengths[i]);
    tvg_floats_t outline = {0};
    for (uint32_t i = 0; i < segments && rc == 0; ++i) {
        tvg_pt_t start, cur;
        if (rd_point(d, &start) != 0) {
            rc = -1;
            break;
        }
        cur = start;
        outline.n = 0;
        rc = fill ? floats_pt(d, &outline, start) : 0;
        if (st && rc == 0) {
            st->width = line_width;
            rc = stroker_move(st, start);
        }
        for (uint32_t k = 0; k < lengths[i] && rc == 0; ++k) {
            uint8_t tag;
            float width = st ? st->width : 0.0f;
            if (rd_u8(d, &tag) != 0 || ((tag & 0x10u) && rd_unit(d, &width) != 0)) {
                rc = -1;
                break;
            }
            tvg_cubics_t cs = {.n = 0};
            tvg_pt_t p, c0, c1;
            uint8_t flags;
            float radius, rx, ry, rot;
            switch (tag & 0x7u) {
            case 0: /* line */
                if (rd_point(d, &p) != 0)
                    rc = -1;
                else
                    cubics_line(&cs, cur, p);
                break;
            case 1: /* horizontal line */
                p = cur;
                if (rd_unit(d, &p.x) != 0)
                    rc = -1;
                else
                    cubics_line(&cs, cur, p);
                break;
            case 2: /* vertical line */
                p = cur;
                if (rd_unit(d, &p.y) != 0)
                    rc = -1;
                else
                    cubics_line(&cs, cur, p);
                break;
            case 3: /* cubic Bezier */
                if (rd_point(d, &c0) != 0 || rd_point(d, &c1) != 0 || rd_point(d, &p) != 0) {
                    rc = -1;
                } else {
                    cs.c[0] = (tvg_cubic_t){{cur, c0, c1, p}};
                    cs.n = 1;
                }
                break;
            case 4: /* arc on a circle */
                if (rd_u8(d, &flags) != 0 || rd_unit(d, &radius) != 0 || rd_point(d, &p) != 0)
                    rc = -1;
                else if (!(fabsf(cur.x - p.x) < TVG_ARC_EPSILON &&
                           fabsf(cur.y - p.y) < TVG_ARC_EPSILON))
                    cubics_circle(&cs, cur, p, radius, flags & 1u, (flags >> 1) & 1u);
                break;
            case 5: /* arc on an ellipse */
                if (rd_u8(d, &flags) != 0 || rd_unit(d, &rx) != 0 || rd_unit(d, &ry) != 0 ||
                    rd_unit(d, &rot) != 0 || rd_point(d, &p) != 0)
                    rc = -1;
                else if (!(fabsf(cur.x - p.x) < TVG_ARC_EPSILON &&
                           fabsf(cur.y - p.y) < TVG_ARC_EPSILON))
                    cubics_ellipse(&cs, cur, p, rx, ry, rot, flags & 1u, (flags >> 1) & 1u);
                break;
            case 6: /* close: a line back to the segment's start */
                p = start;
                cubics_line(&cs, cur, p);
                break;
            default: /* 7: quadratic Bezier, raised to a cubic */
                if (rd_point(d, &c0) != 0 || rd_point(d, &p) != 0) {
                    rc = -1;
                } else {
                    cs.c[0] = (tvg_cubic_t){
                        {cur, lerp_pt(cur, c0, 2.0f / 3.0f), lerp_pt(p, c0, 2.0f / 3.0f), p}};
                    cs.n = 1;
                }
                break;
            }
            if (rc != 0 || cs.n == 0)
                continue;
            for (int j = 0; j < cs.n && rc == 0 && fill; ++j)
                rc = floats_cubic(d, &outline, &cs.c[j]);
            if (st && rc == 0)
                rc = stroker_cubics(st, &cs, width);
            cur = cs.c[cs.n - 1].p[3];
        }
        if (rc == 0 && fill)
            rc = path_attach(d, fill, &outline, 1);
        if (rc == 0 && st)
            rc = stroker_flush(st, 0);
    }
    free(outline.v);
    free(lengths);
    return rc;
}

/* ---- commands (§ 3.6) ---------------------------------------------------- */

/* Attach a copy of the points in `f` to `shape` as a subpath. */
static int path_attach_copy(tvg_dec_t* d, NSVGshape* shape, const tvg_floats_t* f, int closed) {
    tvg_floats_t copy = {0};
    for (size_t i = 0; i < f->n; ++i)
        if (floats_push(d, &copy, f->v[i]) != 0) {
            free(copy.v);
            return -1;
        }
    const int rc = path_attach(d, shape, &copy, closed);
    free(copy.v);
    return rc;
}

/* `n` points as a polygon (closed) or polyline, added as a subpath to `fill`
 * (always closed) and to `line`, each when not NULL. A single point is a
 * zero-length segment, which a stroke caps round. */
static int rd_polyline(tvg_dec_t* d, uint32_t n, NSVGshape* fill, NSVGshape* line, int closed) {
    tvg_floats_t f = {0};
    tvg_pt_t first = {0.0f, 0.0f}, prev = {0.0f, 0.0f};
    int rc = 0;
    for (uint32_t i = 0; i < n && rc == 0; ++i) {
        tvg_pt_t p;
        rc = rd_point(d, &p);
        if (rc != 0)
            break;
        if (i == 0) {
            first = p;
            rc = floats_pt(d, &f, p);
        } else {
            tvg_cubics_t cs = {.n = 0};
            cubics_line(&cs, prev, p);
            rc = floats_cubic(d, &f, &cs.c[0]);
        }
        prev = p;
    }
    if (rc == 0 && (n == 1 || (closed && (prev.x != first.x || prev.y != first.y)))) {
        tvg_cubics_t cs = {.n = 0};
        cubics_line(&cs, prev, first);
        rc = floats_cubic(d, &f, &cs.c[0]);
    }
    if (rc == 0 && fill)
        rc = line ? path_attach_copy(d, fill, &f, 1) : path_attach(d, fill, &f, 1);
    if (rc == 0 && line)
        rc = path_attach(d, line, &f, closed);
    free(f.v);
    return rc;
}

static int rd_rects(tvg_dec_t* d, uint32_t n, NSVGshape* fill, NSVGshape* outline) {
    for (uint32_t i = 0; i < n; ++i) {
        float x, y, w, h;
        if (rd_unit(d, &x) != 0 || rd_unit(d, &y) != 0 || rd_unit(d, &w) != 0 ||
            rd_unit(d, &h) != 0)
            return -1;
        if (!(w > 0.0f) || !(h > 0.0f))
            return fail(d, TVG_ERR_RECTANGLE);
        const tvg_pt_t c[5] = {{x, y}, {x + w, y}, {x + w, y + h}, {x, y + h}, {x, y}};
        NSVGshape* targets[2] = {fill, outline};
        for (int t = 0; t < 2; ++t) {
            if (!targets[t])
                continue;
            tvg_floats_t f = {0};
            int rc = floats_pt(d, &f, c[0]);
            for (int k = 0; k < 4 && rc == 0; ++k) {
                tvg_cubics_t cs = {.n = 0};
                cubics_line(&cs, c[k], c[k + 1]);
                rc = floats_cubic(d, &f, &cs.c[0]);
            }
            if (rc == 0)
                rc = path_attach(d, targets[t], &f, 1);
            free(f.v);
            if (rc != 0)
                return -1;
        }
    }
    return 0;
}

static NSVGshape* fill_shape(tvg_dec_t* d, const tvg_style_t* s) {
    NSVGshape* shape = shape_add(d);
    if (shape && make_paint(d, s, &shape->fill) != 0)
        return NULL;
    return shape;
}

static NSVGshape* line_shape(tvg_dec_t* d, const tvg_style_t* s, float width) {
    NSVGshape* shape = shape_add(d);
    if (!shape || make_paint(d, s, &shape->stroke) != 0)
        return NULL;
    shape->strokeWidth = width > TVG_MIN_LINE_WIDTH ? width : TVG_MIN_LINE_WIDTH;
    return shape;
}

static int rd_command(tvg_dec_t* d, uint8_t op, int* done) {
    const uint32_t cmd = op & 0x3Fu;
    const uint32_t kind = op >> 6;
    if (kind == 3)
        return fail(d, TVG_ERR_STYLE);
    if (cmd == 0) {
        *done = 1;
        return 0;
    }
    if (cmd > 10)
        return fail(d, TVG_ERR_COMMAND);

    uint32_t count;
    tvg_style_t fs, ls;
    float width = 0.0f;
    if (cmd >= 8) {
        /* Outline fill: count - 1 in 6 bits and the line style's kind in 2. */
        uint8_t b;
        if (rd_u8(d, &b) != 0)
            return -1;
        count = (b & 0x3Fu) + 1u;
        if (rd_style(d, kind, &fs) != 0 || rd_style(d, b >> 6, &ls) != 0 || rd_unit(d, &width) != 0)
            return -1;
    } else {
        if (rd_count(d, &count) != 0 || rd_style(d, kind, cmd <= 3 ? &fs : &ls) != 0)
            return -1;
        if (cmd >= 4 && rd_unit(d, &width) != 0)
            return -1;
    }

    switch (cmd) {
    case 1: { /* fill polygon */
        NSVGshape* s = fill_shape(d, &fs);
        return s ? rd_polyline(d, count, s, NULL, 1) : -1;
    }
    case 2: { /* fill rectangles */
        NSVGshape* s = fill_shape(d, &fs);
        return s ? rd_rects(d, count, s, NULL) : -1;
    }
    case 3: { /* fill path */
        NSVGshape* s = fill_shape(d, &fs);
        return s ? rd_path(d, count, s, NULL, 0.0f) : -1;
    }
    case 4: { /* draw lines: every pair of points one line */
        NSVGshape* s = line_shape(d, &ls, width);
        if (!s)
            return -1;
        for (uint32_t i = 0; i < count; ++i)
            if (rd_polyline(d, 2, NULL, s, 0) != 0)
                return -1;
        return 0;
    }
    case 5:   /* draw line loop */
    case 6: { /* draw line strip */
        NSVGshape* s = line_shape(d, &ls, width);
        return s ? rd_polyline(d, count, NULL, s, cmd == 5) : -1;
    }
    case 8: /* outline fill polygon: fill, then the closed outline on top */
    case 9: /* outline fill rectangles */
    {
        NSVGshape* f = fill_shape(d, &fs);
        NSVGshape* l = f ? line_shape(d, &ls, width) : NULL;
        if (!l)
            return -1;
        return cmd == 8 ? rd_polyline(d, count, f, l, 1) : rd_rects(d, count, f, l);
    }
    default: { /* 7 draw line path, 10 outline fill path */
        NSVGshape* f = cmd == 10 ? fill_shape(d, &fs) : NULL;
        if (cmd == 10 && !f)
            return -1;
        tvg_stroker_t st = {.d = d, .style = &ls};
        const int rc = rd_path(d, count, f, &st, width);
        stroker_free(&st);
        return rc;
    }
    }
}

/* ---- entry points -------------------------------------------------------- */

static int shape_draws(const NSVGshape* s) {
    return s->paths != NULL;
}

tvg_status_t tvg_decode(const void* data, size_t len, NSVGimage** out) {
    if (out)
        *out = NULL;
    if (!data || !out)
        return TVG_ERR_TRUNCATED;
    tvg_dec_t d = {.p = (const uint8_t*)data, .len = len};
    int done = 0;
    if (rd_header(&d) == 0) {
        while (!done) {
            uint8_t op;
            if (d.at >= d.len) {
                fail(&d, TVG_ERR_NO_END);
                break;
            }
            if (rd_u8(&d, &op) != 0 || rd_command(&d, op, &done) != 0)
                break;
        }
    }
    free(d.colors);
    if (d.err == TVG_OK) {
        int draws = 0;
        for (const NSVGshape* s = d.image->shapes; s && !draws; s = s->next)
            draws = shape_draws(s);
        if (!draws)
            d.err = TVG_ERR_EMPTY;
    }
    if (d.err != TVG_OK) {
        if (d.image)
            nsvgDelete(d.image);
        return d.err;
    }
    *out = d.image;
    return TVG_OK;
}

const char* tvg_status_str(tvg_status_t status) {
    switch (status) {
    case TVG_OK:
        return "ok";
    case TVG_ERR_TRUNCATED:
        return "truncated";
    case TVG_ERR_MAGIC:
        return "not a TinyVG document";
    case TVG_ERR_VERSION:
        return "unsupported TinyVG version";
    case TVG_ERR_ENCODING:
        return "custom color encoding or reserved coordinate range";
    case TVG_ERR_VARUINT:
        return "VarUInt out of range";
    case TVG_ERR_COLOR_INDEX:
        return "color index past the color table";
    case TVG_ERR_STYLE:
        return "reserved style kind";
    case TVG_ERR_COMMAND:
        return "unknown command";
    case TVG_ERR_RECTANGLE:
        return "rectangle without positive size";
    case TVG_ERR_NO_END:
        return "no end of document";
    case TVG_ERR_EMPTY:
        return "draws nothing";
    case TVG_ERR_NOMEM:
        return "out of memory";
    case TVG_ERR_UNSUPPORTED:
        return "not representable in TinyVG";
    case TVG_ERR_RANGE:
        return "coordinates out of range";
    }
    return "unknown";
}
