/* icon_cache.c - see icon_cache.h. */
#include "icon_cache.h"

#include <stdlib.h>
#include <string.h>

#include "wasmos/libui_svg.h"
#include "wasmos_wap_format.h"

static uint32_t fnv1a(const uint8_t* p, uint32_t n) {
    uint32_t h = 2166136261u;
    for (uint32_t i = 0; i < n; ++i)
        h = (h ^ p[i]) * 16777619u;
    return h;
}

uint32_t icon_cache_entry_icon(icon_cache_t* cache, ui_context_t* ctx, const app_entry_t* e,
                               uint32_t fallback) {
    if (!e->icon || e->icon_format != WASMOS_APP_ASSET_FORMAT_SVG)
        return fallback;
    const uint32_t hash = fnv1a(e->icon, e->icon_size);
    for (uint32_t i = 0; i < cache->count; ++i)
        if (cache->items[i].size == e->icon_size && cache->items[i].hash == hash &&
            strcmp(cache->items[i].path, e->path) == 0)
            return cache->items[i].icon;
    uint32_t icon = 0;
    if (ui_icon_register_svg(ctx, e->icon, e->icon_size, 0, &icon) != WASMOS_ERR_NONE)
        return fallback;
    if (cache->count == cache->capacity) {
        const uint32_t cap = cache->capacity ? cache->capacity * 2u : 16u;
        icon_cache_entry_t* grown =
            (icon_cache_entry_t*)realloc(cache->items, cap * sizeof(*grown));
        if (!grown)
            return icon; /* drawn, just not remembered */
        cache->items = grown;
        cache->capacity = cap;
    }
    char* path = strdup(e->path);
    if (!path)
        return icon;
    cache->items[cache->count++] = (icon_cache_entry_t){path, e->icon_size, hash, icon};
    return icon;
}

void icon_cache_clear(icon_cache_t* cache) {
    for (uint32_t i = 0; i < cache->count; ++i)
        free(cache->items[i].path);
    free(cache->items);
    memset(cache, 0, sizeof(*cache));
}
