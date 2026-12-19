/* app_catalog.c - see app_catalog.h. */
#include "app_catalog.h"

#include <stdlib.h>
#include <string.h>

#include "wasmos/wap_meta.h"
#include "wasmos_driver_abi.h"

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

static void doc_free(app_doc_t* d) {
    free(d->extension);
    free(d->app);
    free(d->path);
    memset(d, 0, sizeof(*d));
}

static int32_t docs_grow(app_catalog_t* c) {
    if (c->doc_count < c->doc_capacity)
        return WASMOS_ERR_NONE;
    const uint32_t cap = c->doc_capacity ? c->doc_capacity * 2u : 16u;
    app_doc_t* docs = (app_doc_t*)realloc(c->docs, (size_t)cap * sizeof(*docs));
    if (!docs)
        return WASMOS_NOMEM;
    c->docs = docs;
    c->doc_capacity = cap;
    return WASMOS_ERR_NONE;
}

/* The role `doc` names, or -1 when it names none of APP_DOC_*. */
static int32_t doc_role(const wasmos_cbor_item_t* doc) {
    uint32_t len;
    const char* role = text_of(doc, "role", &len);
    if (role && len == 6 && memcmp(role, "editor", 6) == 0)
        return APP_DOC_EDITOR;
    if (role && len == 6 && memcmp(role, "viewer", 6) == 0)
        return APP_DOC_VIEWER;
    return -1;
}

/* Add a record per extension of every well-formed document in `root`'s
 * `documents`. */
static int32_t add_documents(app_catalog_t* catalog, const char* path,
                             const wasmos_cbor_item_t* root, const char* app_name,
                             uint32_t app_name_len) {
    wasmos_cbor_item_t docs, doc, exts, ext;
    uint32_t n = 0;
    if (wasmos_cbor_map_get(root, "documents", &docs) != WASMOS_ERR_NONE ||
        wasmos_cbor_array_len(&docs, &n) != WASMOS_ERR_NONE)
        return WASMOS_ERR_NONE;
    for (uint32_t i = 0; i < n; ++i) {
        uint32_t m = 0;
        if (wasmos_cbor_array_at(&docs, i, &doc) != WASMOS_ERR_NONE)
            continue;
        const int32_t role = doc_role(&doc);
        if (role < 0 || wasmos_cbor_map_get(&doc, "extensions", &exts) != WASMOS_ERR_NONE ||
            wasmos_cbor_array_len(&exts, &m) != WASMOS_ERR_NONE)
            continue;
        for (uint32_t k = 0; k < m; ++k) {
            const char* s;
            uint32_t l;
            if (wasmos_cbor_array_at(&exts, k, &ext) != WASMOS_ERR_NONE ||
                wasmos_cbor_text(&ext, &s, &l) != WASMOS_ERR_NONE || l == 0)
                continue;
            int32_t rc = docs_grow(catalog);
            if (rc != WASMOS_ERR_NONE)
                return rc;
            app_doc_t* d = &catalog->docs[catalog->doc_count];
            memset(d, 0, sizeof(*d));
            d->extension = dup_n(s, l);
            d->app = dup_n(app_name, app_name_len);
            d->path = dup_n(path, (uint32_t)strlen(path));
            d->role = (uint32_t)role;
            if (!d->extension || !d->app || !d->path) {
                doc_free(d);
                return WASMOS_NOMEM;
            }
            catalog->doc_count++;
        }
    }
    return WASMOS_ERR_NONE;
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
    const int has_launchers =
        wasmos_cbor_map_get(&root, "launchers", &launchers) == WASMOS_ERR_NONE;
    wasmos_cbor_item_t docs;
    if (!has_launchers && wasmos_cbor_map_get(&root, "documents", &docs) != WASMOS_ERR_NONE)
        return WASMOS_ERR_NONE;
    if (has_launchers) {
        rc = wasmos_cbor_array_len(&launchers, &n);
        if (rc != WASMOS_ERR_NONE)
            return rc;
    }

    uint32_t app_name_len, app_cat_len, app_icon_len;
    const char* app_name = text_of(&root, "display_name", &app_name_len);
    const char* app_cat = text_of(&root, "category", &app_cat_len);
    const char* app_icon = text_of(&root, "icon", &app_icon_len);
    if (!app_name)
        return WASMOS_ERR_PACKAGE_CBOR_NO_KEY;

    const uint32_t first = catalog->count;
    const uint32_t first_doc = catalog->doc_count;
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
    if (rc == WASMOS_ERR_NONE)
        rc = add_documents(catalog, path, &root, app_name, app_name_len);
    if (rc != WASMOS_ERR_NONE) {
        while (catalog->count > first)
            entry_free(&catalog->items[--catalog->count]);
        while (catalog->doc_count > first_doc)
            doc_free(&catalog->docs[--catalog->doc_count]);
    }
    return rc;
}

int32_t app_catalog_add_record(app_catalog_t* catalog, const uint8_t* data, uint32_t avail,
                               uint32_t* used) {
    wasmos_appreg_entry_t h;
    if (avail < sizeof(h))
        return WASMOS_INVAL;
    memcpy(&h, data, sizeof(h));
    const uint64_t content =
        (uint64_t)h.name_len + h.category_len + h.path_len + h.args_len + h.icon_len;
    if (h.bytes < sizeof(h) + content || h.bytes > avail || h.name_len == 0 || h.path_len == 0)
        return WASMOS_INVAL;
    const int32_t rc = catalog_grow(catalog);
    if (rc != WASMOS_ERR_NONE)
        return rc;
    const char* s = (const char*)data + sizeof(h);
    app_entry_t* e = &catalog->items[catalog->count];
    memset(e, 0, sizeof(*e));
    e->name = dup_n(s, h.name_len);
    s += h.name_len;
    e->category = dup_n(s, h.category_len);
    s += h.category_len;
    e->path = dup_n(s, h.path_len);
    s += h.path_len;
    e->args = (char*)malloc((size_t)h.args_len + 1u);
    if (e->args) {
        memcpy(e->args, s, h.args_len);
        e->args[h.args_len] = '\0';
        e->args_len = h.args_len;
    }
    s += h.args_len;
    if (h.icon_len) {
        e->icon = (uint8_t*)malloc(h.icon_len);
        if (e->icon) {
            memcpy(e->icon, s, h.icon_len);
            e->icon_size = h.icon_len;
            e->icon_format = h.icon_format;
        }
    }
    if (!e->name || !e->category || !e->path || !e->args || (h.icon_len && !e->icon)) {
        entry_free(e);
        return WASMOS_NOMEM;
    }
    e->cap_mask = h.cap_mask;
    e->caps_known = 1;
    e->trust = h.trust;
    e->trust_flags = h.flags;
    memcpy(e->key_id, h.key_id, sizeof(e->key_id));
    e->trust_known = 1;
    catalog->count++;
    *used = h.bytes;
    return WASMOS_ERR_NONE;
}

static int entry_cmp(const void* a, const void* b) {
    const app_entry_t* x = (const app_entry_t*)a;
    const app_entry_t* y = (const app_entry_t*)b;
    int c = strcmp(x->category, y->category);
    if (!c)
        c = strcmp(x->name, y->name);
    if (!c)
        c = strcmp(x->path, y->path);
    if (!c && x->args_len != y->args_len)
        c = x->args_len < y->args_len ? -1 : 1;
    if (!c && x->args_len)
        c = memcmp(x->args, y->args, x->args_len);
    return c;
}

static int lower(int c) {
    return c >= 'A' && c <= 'Z' ? c - 'A' + 'a' : c;
}

/* strcmp with ASCII letters folded to lower case. */
static int cmp_nocase(const char* a, const char* b) {
    for (;; ++a, ++b) {
        const int x = lower((unsigned char)*a), y = lower((unsigned char)*b);
        if (x != y || x == 0)
            return x - y;
    }
}

static int doc_cmp(const void* a, const void* b) {
    const app_doc_t* x = (const app_doc_t*)a;
    const app_doc_t* y = (const app_doc_t*)b;
    int c = cmp_nocase(x->extension, y->extension);
    if (c == 0)
        c = (int)x->role - (int)y->role;
    if (c == 0)
        c = strcmp(x->app, y->app);
    return c ? c : strcmp(x->path, y->path);
}

void app_catalog_sort(app_catalog_t* catalog) {
    if (catalog->count > 1)
        qsort(catalog->items, catalog->count, sizeof(app_entry_t), entry_cmp);
    if (catalog->doc_count > 1)
        qsort(catalog->docs, catalog->doc_count, sizeof(app_doc_t), doc_cmp);
}

uint32_t app_catalog_openers(const app_catalog_t* catalog, const char* name, const app_doc_t** out,
                             uint32_t max) {
    const char* base = strrchr(name, '/');
    base = base ? base + 1 : name;
    const char* dot = strrchr(base, '.');
    if (!dot || dot == base || dot[1] == '\0')
        return 0; /* no suffix; a name starting with its only dot has none */
    const char* ext = dot + 1;
    uint32_t found = 0;
    for (uint32_t i = 0; i < catalog->doc_count; ++i) {
        const app_doc_t* d = &catalog->docs[i];
        if (cmp_nocase(d->extension, ext) != 0)
            continue;
        /* One per package: its first record, the editor one when it has both. */
        int seen = 0;
        for (uint32_t k = 0; k < i && !seen; ++k)
            seen = cmp_nocase(catalog->docs[k].extension, ext) == 0 &&
                   strcmp(catalog->docs[k].path, d->path) == 0;
        if (seen)
            continue;
        if (found < max)
            out[found] = d;
        found++;
    }
    return found;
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
    for (uint32_t i = 0; i < catalog->doc_count; ++i)
        doc_free(&catalog->docs[i]);
    free(catalog->docs);
    memset(catalog, 0, sizeof(*catalog));
}
