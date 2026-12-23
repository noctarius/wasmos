/* libvg.c - wasmos/libvg.h over nanosvg (libs/nanosvg, vendored unmodified)
 * and the TinyVG decoder (src/shared/tinyvg). nanosvg's implementation is
 * compiled once, in src/shared/nanosvg/nanosvg_impl.c. */

#include "wasmos/libvg.h"

#include <stdlib.h>
#include <string.h>

#include "nanosvg.h"
#include "nanosvgrast.h"
#include "tinyvg.h"
#include "wasmos/api.h"

struct wasmos_vg {
    NSVGimage* image;
};

/* The rasterizer, made on the first raster and kept for the library's
 * lifetime: nanosvg's rasterizer keeps its edge and span buffers between
 * images. */
static NSVGrasterizer* g_rasterizer;

/* Wraps `image` (ownership passes in, also on failure) in a handle. */
static int32_t vg_wrap(NSVGimage* image, wasmos_vg_t** out) {
    wasmos_vg_t* vg = (wasmos_vg_t*)malloc(sizeof(*vg));
    if (!vg) {
        nsvgDelete(image);
        return WASMOS_NOMEM;
    }
    vg->image = image;
    *out = vg;
    return WASMOS_ERR_NONE;
}

int32_t wasmos_vg_parse_svg(const void* svg, uint32_t len, wasmos_vg_t** out) {
    if (!svg || !out || len == 0u) {
        return WASMOS_INVAL;
    }
    *out = NULL;
    /* nsvgParse parses in place and needs a terminated, writable copy. */
    char* text = (char*)malloc((size_t)len + 1u);
    if (!text) {
        return WASMOS_NOMEM;
    }
    memcpy(text, svg, len);
    text[len] = '\0';
    NSVGimage* image = nsvgParse(text, "px", 96.0f);
    free(text);
    if (!image || !image->shapes || !(image->width > 0.0f) || !(image->height > 0.0f)) {
        if (image) {
            nsvgDelete(image);
        }
        return WASMOS_ERR_VG_SVG_INVALID;
    }
    return vg_wrap(image, out);
}

int32_t wasmos_vg_parse_tvg(const void* tvg, uint32_t len, wasmos_vg_t** out) {
    if (!tvg || !out || len == 0u) {
        return WASMOS_INVAL;
    }
    *out = NULL;
    NSVGimage* image = NULL;
    const tvg_status_t st = tvg_decode(tvg, len, &image);
    if (st == TVG_ERR_NOMEM) {
        return WASMOS_NOMEM;
    }
    if (st != TVG_OK) {
        return WASMOS_ERR_VG_TVG_INVALID;
    }
    return vg_wrap(image, out);
}

void wasmos_vg_free(wasmos_vg_t* image) {
    if (image) {
        nsvgDelete(image->image);
        free(image);
    }
}

int32_t wasmos_vg_size(const wasmos_vg_t* image, float* width, float* height) {
    if (!image || !width || !height) {
        return WASMOS_INVAL;
    }
    *width = image->image->width;
    *height = image->image->height;
    return WASMOS_ERR_NONE;
}

int32_t wasmos_vg_rasterize(const wasmos_vg_t* image, uint32_t width, uint32_t height,
                            uint8_t* rgba, uint32_t stride) {
    if (!image || !rgba) {
        return WASMOS_INVAL;
    }
    if (width == 0u || height == 0u || width > WASMOS_VG_MAX_PX || height > WASMOS_VG_MAX_PX ||
        stride / 4u < width) {
        return WASMOS_ERR_VG_SIZE;
    }
    if (!g_rasterizer) {
        g_rasterizer = nsvgCreateRasterizer();
        if (!g_rasterizer) {
            return WASMOS_NOMEM;
        }
    }
    for (uint32_t y = 0; y < height; ++y) {
        memset(rgba + (size_t)y * stride, 0, (size_t)width * 4u);
    }
    /* Fit the image's larger side and centre the other. */
    const float w = image->image->width;
    const float h = image->image->height;
    const float sx = (float)width / w;
    const float sy = (float)height / h;
    const float scale = sx < sy ? sx : sy;
    nsvgRasterize(g_rasterizer,
                  image->image,
                  ((float)width - w * scale) * 0.5f,
                  ((float)height - h * scale) * 0.5f,
                  scale,
                  rgba,
                  (int)width,
                  (int)height,
                  (int)stride);
    return WASMOS_ERR_NONE;
}
