#ifndef WORKBENCH_ICON_CACHE_H
#define WORKBENCH_ICON_CACHE_H

/* icon_cache.h - the vector icons of catalog entries, registered once per
 * window.
 *
 * A vector icon is registered with one window (ui_icon_register_asset) and is
 * valid only there, until the window is destroyed; a window never unregisters
 * one. So each window that draws entries keeps a cache of its own, keyed by the
 * package path and the icon's bytes, and a rescan finds the icons it already
 * registered instead of registering them anew. */

#include <stdint.h>

#include "app_catalog.h"
#include "wasmos/libui.h"

typedef struct {
    char* path;
    uint32_t size;
    uint32_t hash;
    uint32_t icon;
} icon_cache_entry_t;

typedef struct {
    icon_cache_entry_t* items;
    uint32_t count, capacity;
} icon_cache_t;

/* The icon value to draw for `e` in window `ctx`: its TinyVG or SVG icon,
 * registered with `ctx` the first time it is asked for and remembered in
 * `cache`; else `fallback` (no icon, another format, or bytes the decoder or
 * nanosvg refuses). */
uint32_t icon_cache_entry_icon(icon_cache_t* cache, ui_context_t* ctx, const app_entry_t* e,
                               uint32_t fallback);

/* Forget every icon; for when the window they were registered with goes. */
void icon_cache_clear(icon_cache_t* cache);

#endif /* WORKBENCH_ICON_CACHE_H */
