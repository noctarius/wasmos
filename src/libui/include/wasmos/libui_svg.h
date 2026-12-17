#ifndef WASMOS_LIBUI_SVG_H
#define WASMOS_LIBUI_SVG_H

/* libui_svg.h - vector (SVG and TinyVG) icons for libui windows, drawn with
 * nanosvg (libs/nanosvg, vendored unmodified).
 *
 * Opt-in: libui.h never includes this header, and an app that does links
 * -lnanosvg (the SDK's libnanosvg.a, built from src/shared/nanosvg); one that
 * registers TinyVG icons also links -ltinyvg (libtinyvg.a, src/shared/tinyvg),
 * which decodes a TinyVG document into the same nanosvg image an SVG parses
 * into, so both formats share one icon table, cache and rasterizer. The first
 * registration installs the backend in the window's
 * ui_context_t.svg / svg_draw / svg_free hooks; from then on every place libui
 * takes a UI_ICON_* value (buttons, list and tree rows, breadcrumbs,
 * ui_draw_icon) also takes the value it returned.
 *
 * An icon is parsed once, at registration, and rasterized once per pixel size
 * it is drawn at. Rasters are cached per window within UI_SVG_CACHE_BYTES:
 * making one that would exceed it first drops every other raster, which are
 * made again when next drawn. Drawing never sends a request, so a vector icon
 * is on screen in the frame that first draws it.
 *
 * nanosvg draws paths, basic shapes, solid fills and strokes, and linear and
 * radial gradients. It does not resolve CSS, <use>, <text>, clip paths, masks
 * or filters, which do not draw, nor `currentColor`, which draws grey (use
 * UI_SVG_TINT for such icons). The
 * packer refuses an icon asset that uses an element nanosvg does not draw
 * (scripts/make_wasmos_app_manifest.c); an icon loaded at runtime is the app's
 * to vet. TinyVG icons draw everything the format holds, as tinyvg.h
 * describes. */

#include "wasmos/libui.h"

#include "nanosvg.h"
#include "nanosvgrast.h"
#include "tinyvg.h"
#include "wasmos_wap_format.h"

/* Registration flags.
 *
 * UI_SVG_TINT   draw the icon's coverage in the color the caller passes, as
 *               font icons are drawn, ignoring the SVG's own colors. For
 *               monochrome symbol icons (Lucide and the like, whose strokes are
 *               `currentColor`, which nanosvg does not resolve).
 * 0             draw the SVG's own colors and opacity; the color passed to
 *               ui_draw_icon is ignored. For full-color app icons. */
#define UI_SVG_TINT 0x1u

/* The largest icon edge drawn, in pixels: a 4096 x 4096 raster is 64 MiB in
 * color, and a larger edge's raster size would overflow a 32-bit size_t long
 * before that matters. */
#define UI_SVG_MAX_PX 4096

/* Raster bytes a window keeps cached across all its vector icons. */
#ifndef UI_SVG_CACHE_BYTES
#define UI_SVG_CACHE_BYTES (4u * 1024u * 1024u)
#endif

/* One pixel size an icon has been rasterized at: `px` x `px` pixels, one
 * coverage byte each for a tinted icon, else four (R, G, B, A, nanosvg's
 * non-premultiplied order). */
typedef struct ui_svg_raster {
    struct ui_svg_raster* next;
    int32_t px;
    uint8_t* pixels;
} ui_svg_raster_t;

typedef struct ui_svg_icon {
    NSVGimage* image;
    uint32_t flags;
    ui_svg_raster_t* rasters;
} ui_svg_icon_t;

/* A window's vector icons: index i of `icons` is the icon value
 * (UI_ICON_SVG_BIT | i). Grows by doubling; icons are never unregistered. */
typedef struct ui_svg_icons {
    ui_svg_icon_t* icons;
    uint32_t count;
    uint32_t capacity;
    NSVGrasterizer* rast; /* created on the first raster, reused for every one */
    size_t bytes;         /* pixel bytes held by every icon's rasters */
} ui_svg_icons_t;

/* Bytes of a `px` raster as kept: coverage only when tinted. */
static inline size_t ui_svg_raster_bytes(const ui_svg_icon_t* icon, int32_t px) {
    const size_t n = (size_t)px * (size_t)px;
    return (icon->flags & UI_SVG_TINT) ? n : n * 4u;
}

/* Drop every raster of every icon; each is made again when next drawn. */
static inline void ui_svg_rasters_drop(ui_svg_icons_t* s) {
    for (uint32_t i = 0; i < s->count; ++i) {
        ui_svg_raster_t* r = s->icons[i].rasters;
        while (r) {
            ui_svg_raster_t* next = r->next;
            free(r->pixels);
            free(r);
            r = next;
        }
        s->icons[i].rasters = NULL;
    }
    s->bytes = 0;
}

/* The raster of `icon` at `px` (1..UI_SVG_MAX_PX), made on first use. NULL
 * when memory or the rasterizer could not be had. */
static inline const ui_svg_raster_t* ui_svg_raster(ui_svg_icons_t* s, ui_svg_icon_t* icon,
                                                   int32_t px) {
    for (ui_svg_raster_t* r = icon->rasters; r; r = r->next)
        if (r->px == px)
            return r;
    if (!s->rast) {
        s->rast = nsvgCreateRasterizer();
        if (!s->rast)
            return NULL;
    }
    const size_t kept = ui_svg_raster_bytes(icon, px);
    if (s->bytes + kept > UI_SVG_CACHE_BYTES)
        ui_svg_rasters_drop(s);
    const size_t rgba_bytes = (size_t)px * (size_t)px * 4u;
    uint8_t* rgba = (uint8_t*)malloc(rgba_bytes);
    ui_svg_raster_t* r = (ui_svg_raster_t*)malloc(sizeof(*r));
    if (!rgba || !r) {
        free(rgba);
        free(r);
        return NULL;
    }
    memset(rgba, 0, rgba_bytes);
    /* Fit the image's larger side to px and centre the other. */
    const float w = icon->image->width;
    const float h = icon->image->height;
    const float scale = (float)px / (w > h ? w : h);
    nsvgRasterize(s->rast,
                  icon->image,
                  ((float)px - w * scale) * 0.5f,
                  ((float)px - h * scale) * 0.5f,
                  scale,
                  rgba,
                  px,
                  px,
                  px * 4);
    if (icon->flags & UI_SVG_TINT) {
        /* Keep coverage only, in place: byte i <- alpha of pixel i. */
        const size_t n = (size_t)px * (size_t)px;
        for (size_t i = 0; i < n; ++i)
            rgba[i] = rgba[i * 4u + 3u];
        uint8_t* shrunk = (uint8_t*)realloc(rgba, n);
        if (shrunk)
            rgba = shrunk;
    }
    s->bytes += kept;
    r->px = px;
    r->pixels = rgba;
    r->next = icon->rasters;
    icon->rasters = r;
    return r;
}

/* ui_context_t.svg_draw: draw vector icon `icon` scaled to fit the `size_px`
 * square at (x, y), clipped to `clip` and the window. A tinted icon is drawn
 * in `color`, any other in its own colors.
 *
 * Returns WASMOS_ERR_NONE when drawn, WASMOS_ERR_UI_ICON_UNKNOWN for a value
 * this window did not register, WASMOS_INVAL for a size below 1 or above
 * UI_SVG_MAX_PX, and WASMOS_NOMEM when the raster could not be made. */
static inline int32_t ui_svg_draw(ui_context_t* ctx, uint32_t icon, int32_t x, int32_t y,
                                  int32_t size_px, uint32_t color, ui_rect_t clip) {
    if (!ctx || size_px <= 0 || size_px > UI_SVG_MAX_PX)
        return WASMOS_INVAL;
    ui_svg_icons_t* s = ctx->svg;
    const uint32_t index = icon & ~UI_ICON_SVG_BIT;
    if (!(icon & UI_ICON_SVG_BIT) || !s || index >= s->count)
        return WASMOS_ERR_UI_ICON_UNKNOWN;
    ui_svg_icon_t* entry = &s->icons[index];
    const ui_svg_raster_t* r = ui_svg_raster(s, entry, size_px);
    if (!r)
        return WASMOS_NOMEM;
    if (!ctx->mapped_base)
        return WASMOS_ERR_NONE;
    const int tint = (entry->flags & UI_SVG_TINT) != 0;
    for (int32_t gy = 0; gy < size_px; ++gy) {
        const int32_t py = y + gy;
        if (py < clip.y || py >= clip.y + clip.h || py < 0 || py >= ctx->height)
            continue;
        uint32_t* row =
            (uint32_t*)(void*)(ctx->mapped_base + ((size_t)py * (size_t)ctx->width * 4u));
        for (int32_t gx = 0; gx < size_px; ++gx) {
            const int32_t px = x + gx;
            if (px < clip.x || px >= clip.x + clip.w || px < 0 || px >= ctx->width)
                continue;
            const size_t i = (size_t)gy * (size_t)size_px + (size_t)gx;
            if (tint) {
                const uint8_t a = r->pixels[i];
                if (a)
                    row[px] = ui_blend_u8(row[px], color, a);
            } else {
                const uint8_t* p = &r->pixels[i * 4u];
                if (p[3])
                    row[px] = ui_blend_u8(
                        row[px], ((uint32_t)p[0] << 16) | ((uint32_t)p[1] << 8) | p[2], p[3]);
            }
        }
    }
    return WASMOS_ERR_NONE;
}

/* ui_context_t.svg_free: release every icon, raster and the rasterizer. */
static inline void ui_svg_free(ui_context_t* ctx) {
    ui_svg_icons_t* s = ctx->svg;
    if (!s)
        return;
    ui_svg_rasters_drop(s);
    for (uint32_t i = 0; i < s->count; ++i)
        nsvgDelete(s->icons[i].image);
    free(s->icons);
    if (s->rast)
        nsvgDeleteRasterizer(s->rast);
    free(s);
    ctx->svg = NULL;
    ctx->svg_draw = NULL;
    ctx->svg_free = NULL;
}

/* Add the parsed `image` (ownership passes in, also on failure) as an icon
 * of this window, drawn as `flags` says. The registration functions below
 * share it. */
static inline int32_t ui_icon_register_image(ui_context_t* ctx, NSVGimage* image, uint32_t flags,
                                             uint32_t* icon_out) {
    ui_svg_icons_t* s = ctx->svg;
    if (!s) {
        s = (ui_svg_icons_t*)malloc(sizeof(*s));
        if (!s) {
            nsvgDelete(image);
            return WASMOS_NOMEM;
        }
        memset(s, 0, sizeof(*s));
        ctx->svg = s;
        ctx->svg_draw = ui_svg_draw;
        ctx->svg_free = ui_svg_free;
    }
    if (s->count >= (UI_ICON_SVG_BIT >> 1)) {
        nsvgDelete(image);
        return WASMOS_NOMEM;
    }
    if (s->count == s->capacity) {
        const uint32_t cap = s->capacity ? s->capacity * 2u : 8u;
        ui_svg_icon_t* grown = (ui_svg_icon_t*)realloc(s->icons, (size_t)cap * sizeof(*grown));
        if (!grown) {
            nsvgDelete(image);
            return WASMOS_NOMEM;
        }
        s->icons = grown;
        s->capacity = cap;
    }
    ui_svg_icon_t* icon = &s->icons[s->count];
    icon->image = image;
    icon->flags = flags & UI_SVG_TINT;
    icon->rasters = NULL;
    *icon_out = UI_ICON_SVG_BIT | s->count++;
    return WASMOS_ERR_NONE;
}

/* Register the SVG document `svg` (`len` bytes, not NUL-terminated; an
 * asset's bytes as wasmos_wap_asset_find() returns them) as an icon of this
 * window, drawn as `flags` says (UI_SVG_TINT or 0). On success *icon_out is
 * its icon value, (UI_ICON_SVG_BIT | index) with indices handed out from 0 in
 * registration order, valid until ui_destroy().
 *
 * Returns WASMOS_ERR_NONE, WASMOS_ERR_UI_SVG_INVALID when nanosvg cannot
 * parse the bytes or the image has no shape or no size, WASMOS_INVAL for a
 * NULL argument or an empty document, and WASMOS_NOMEM. No icon is registered
 * on failure, and the values handed out before stay valid. */
static inline int32_t ui_icon_register_svg(ui_context_t* ctx, const void* svg, size_t len,
                                           uint32_t flags, uint32_t* icon_out) {
    if (!ctx || !svg || len == 0 || !icon_out)
        return WASMOS_INVAL;
    /* nsvgParse parses in place and needs a terminated, writable copy. */
    char* text = (char*)malloc(len + 1u);
    if (!text)
        return WASMOS_NOMEM;
    memcpy(text, svg, len);
    text[len] = '\0';
    NSVGimage* image = nsvgParse(text, "px", 96.0f);
    free(text);
    if (!image || !image->shapes || !(image->width > 0.0f) || !(image->height > 0.0f)) {
        if (image)
            nsvgDelete(image);
        return WASMOS_ERR_UI_SVG_INVALID;
    }
    return ui_icon_register_image(ctx, image, flags, icon_out);
}

/* Register the TinyVG document `tvg` (`len` bytes) as an icon of this
 * window, as ui_icon_register_svg() does for SVG; the same icon values,
 * flags and lifetime.
 *
 * Returns WASMOS_ERR_NONE, WASMOS_ERR_UI_TVG_INVALID when the decoder refuses
 * the bytes or the document draws nothing, WASMOS_INVAL for a NULL argument
 * or an empty document, and WASMOS_NOMEM. */
static inline int32_t ui_icon_register_tvg(ui_context_t* ctx, const void* tvg, size_t len,
                                           uint32_t flags, uint32_t* icon_out) {
    if (!ctx || !tvg || len == 0 || !icon_out)
        return WASMOS_INVAL;
    NSVGimage* image = NULL;
    const tvg_status_t st = tvg_decode(tvg, len, &image);
    if (st == TVG_ERR_NOMEM)
        return WASMOS_NOMEM;
    if (st != TVG_OK)
        return WASMOS_ERR_UI_TVG_INVALID;
    return ui_icon_register_image(ctx, image, flags, icon_out);
}

/* Register a package icon asset of `format` (WASMOS_APP_ASSET_FORMAT_SVG or
 * _TVG, as the asset table records it) through the matching function above.
 * Returns what that function returns; WASMOS_INVAL for any other format. */
static inline int32_t ui_icon_register_asset(ui_context_t* ctx, uint16_t format, const void* bytes,
                                             size_t len, uint32_t flags, uint32_t* icon_out) {
    if (format == WASMOS_APP_ASSET_FORMAT_SVG)
        return ui_icon_register_svg(ctx, bytes, len, flags, icon_out);
    if (format == WASMOS_APP_ASSET_FORMAT_TVG)
        return ui_icon_register_tvg(ctx, bytes, len, flags, icon_out);
    return WASMOS_INVAL;
}

#endif /* WASMOS_LIBUI_SVG_H */
