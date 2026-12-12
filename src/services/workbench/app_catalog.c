/* app_catalog.c - see app_catalog.h. */
#include "app_catalog.h"

#include <stdlib.h>
#include <string.h>

#include "wasmos/wap_meta.h"

static char* dup_n(const char* s, uint32_t len) {
    char* out = (char*)malloc((size_t)len + 1u);
    if (out) {
        memcpy(out, s, len);
        out[len] = '\0';
    }
    return out;
}

/* The text under `key` in `map`, or NULL (with *len 0) when absent or not text. */
static const char* text_of(const wasmos_cbor_item_t* map, const char* key, uint32_t* len) {
    wasmos_cbor_item_t item;
    const char* s = NULL;
    *len = 0;
    if (wasmos_cbor_map_get(map, key, &item) != WASMOS_ERR_NONE ||
        wasmos_cbor_text(&item, &s, len) != WASMOS_ERR_NONE)
        return NULL;
    return s;
}

static void entry_free(app_entry_t* e) {
    free(e->name);
    free(e->category);
    free(e->path);
    free(e->args);
    free(e->icon);
    memset(e, 0, sizeof(*e));
}

/* `args` (an array of text) as a spawn argument list, each argument followed
 * by a NUL, into a new buffer; *len gets its size. A launcher without
 * arguments gets an empty buffer and 0. */
static char* arg_list(const wasmos_cbor_item_t* launcher, uint32_t* len) {
    wasmos_cbor_item_t args, arg;
    uint32_t n = 0, total = 0;
    *len = 0;
    if (wasmos_cbor_map_get(launcher, "args", &args) != WASMOS_ERR_NONE ||
        wasmos_cbor_array_len(&args, &n) != WASMOS_ERR_NONE)
        n = 0;
    for (uint32_t i = 0; i < n; ++i) {
        const char* s;
        uint32_t l;
        if (wasmos_cbor_array_at(&args, i, &arg) != WASMOS_ERR_NONE ||
            wasmos_cbor_text(&arg, &s, &l) != WASMOS_ERR_NONE)
            return NULL;
        total += l + 1u;
    }
    char* out = (char*)malloc((size_t)total + 1u);
    if (!out)
        return NULL;
    uint32_t at = 0;
    for (uint32_t i = 0; i < n; ++i) {
        const char* s;
        uint32_t l;
        (void)wasmos_cbor_array_at(&args, i, &arg);
        (void)wasmos_cbor_text(&arg, &s, &l);
        memcpy(out + at, s, l);
        at += l;
        out[at++] = '\0';
    }
    out[at] = '\0';
    *len = at;
    return out;
}

static int32_t catalog_grow(app_catalog_t* c) {
    if (c->count < c->capacity)
        return WASMOS_ERR_NONE;
    const uint32_t cap = c->capacity ? c->capacity * 2u : 16u;
    app_entry_t* items = (app_entry_t*)realloc(c->items, (size_t)cap * sizeof(*items));
    if (!items)
        return WASMOS_NOMEM;
    c->items = items;
    c->capacity = cap;
    return WASMOS_ERR_NONE;
}

int32_t app_catalog_add_package(app_catalog_t* catalog, const char* path, const uint8_t* table,
                                uint32_t size, uint32_t count) {
    wasmos_cbor_item_t root, launchers, launcher;
    uint32_t n = 0;
    if (count == 0)
        return WASMOS_ERR_NONE; /* no assets: no manifest, not an app */
    int32_t rc = wasmos_wap_manifest(table, size, count, &root);
    if (rc == WASMOS_ERR_PACKAGE_NO_ASSET)
        return WASMOS_ERR_NONE;
    if (rc != WASMOS_ERR_NONE)
        return rc;
    if (wasmos_cbor_map_get(&root, "launchers", &launchers) != WASMOS_ERR_NONE)
        return WASMOS_ERR_NONE;
    rc = wasmos_cbor_array_len(&launchers, &n);
    if (rc != WASMOS_ERR_NONE)
        return rc;

    uint32_t app_name_len, app_cat_len, app_icon_len;
    const char* app_name = text_of(&root, "display_name", &app_name_len);
    const char* app_cat = text_of(&root, "category", &app_cat_len);
    const char* app_icon = text_of(&root, "icon", &app_icon_len);
    if (!app_name)
        return WASMOS_ERR_PACKAGE_CBOR_NO_KEY;

    const uint32_t first = catalog->count;
    for (uint32_t i = 0; i < n; ++i) {
        rc = wasmos_cbor_array_at(&launchers, i, &launcher);
        if (rc != WASMOS_ERR_NONE)
            break;
        uint32_t name_len, cat_len, icon_len;
        const char* name = text_of(&launcher, "name", &name_len);
        const char* cat = text_of(&launcher, "category", &cat_len);
        const char* icon = text_of(&launcher, "icon", &icon_len);
        if (!name) {
            name = app_name;
            name_len = app_name_len;
        }
        if (!cat) {
            cat = app_cat ? app_cat : "Other";
            cat_len = app_cat ? app_cat_len : 5u;
        }
        if (!icon) {
            icon = app_icon;
            icon_len = app_icon_len;
        }
        rc = catalog_grow(catalog);
        if (rc != WASMOS_ERR_NONE)
            break;
        app_entry_t* e = &catalog->items[catalog->count];
        memset(e, 0, sizeof(*e));
        e->name = dup_n(name, name_len);
        e->category = dup_n(cat, cat_len);
        e->path = dup_n(path, (uint32_t)strlen(path));
        e->args = arg_list(&launcher, &e->args_len);
        int icon_lost = 0; /* the icon is there but could not be copied */
        if (icon) {
            char asset_name[WASMOS_APP_ASSET_NAME_MAX + 1];
            wasmos_wap_asset_t asset;
            if (icon_len <= WASMOS_APP_ASSET_NAME_MAX) {
                memcpy(asset_name, icon, icon_len);
                asset_name[icon_len] = '\0';
                if (wasmos_wap_asset_find(table, size, count, asset_name, &asset) ==
                        WASMOS_ERR_NONE &&
                    asset.size > 0) {
                    e->icon = (uint8_t*)malloc(asset.size);
                    if (e->icon) {
                        memcpy(e->icon, asset.data, asset.size);
                        e->icon_size = asset.size;
                        e->icon_format = asset.format;
                    } else {
                        icon_lost = 1;
                    }
                }
            }
        }
        if (!e->name || !e->category || !e->path || !e->args || icon_lost) {
            entry_free(e);
            rc = WASMOS_NOMEM;
            break;
        }
        catalog->count++;
    }
    if (rc != WASMOS_ERR_NONE) {
        while (catalog->count > first)
            entry_free(&catalog->items[--catalog->count]);
    }
    return rc;
}

static int entry_cmp(const void* a, const void* b) {
    const app_entry_t* x = (const app_entry_t*)a;
    const app_entry_t* y = (const app_entry_t*)b;
    const int c = strcmp(x->category, y->category);
    return c ? c : strcmp(x->name, y->name);
}

void app_catalog_sort(app_catalog_t* catalog) {
    if (catalog->count > 1)
        qsort(catalog->items, catalog->count, sizeof(app_entry_t), entry_cmp);
}

const app_entry_t* app_catalog_find(const app_catalog_t* catalog, const char* name) {
    for (uint32_t i = 0; i < catalog->count; ++i)
        if (strcmp(catalog->items[i].name, name) == 0)
            return &catalog->items[i];
    return NULL;
}

void app_catalog_clear(app_catalog_t* catalog) {
    for (uint32_t i = 0; i < catalog->count; ++i)
        entry_free(&catalog->items[i]);
    free(catalog->items);
    memset(catalog, 0, sizeof(*catalog));
}
