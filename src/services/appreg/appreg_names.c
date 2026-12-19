/* appreg_names.c - the app registry's naming rule (appreg_names.h). */
#include "appreg_names.h"

#include <stdlib.h>
#include <string.h>
#include <strings.h>

#include "wasmos_driver_abi.h"

static int trust_verified(uint8_t trust) {
    return trust == APP_TRUST_SYSTEM || trust == APP_TRUST_PUBLISHER;
}

/* Whether `name` is a verified name (appreg_names.h). */
static int verified_name(const app_catalog_t* c, const char* name) {
    for (uint32_t j = 0; j < c->count; ++j)
        if (trust_verified(c->items[j].trust) && strcasecmp(c->items[j].name, name) == 0)
            return 1;
    for (uint32_t j = 0; j < c->doc_count; ++j)
        if (trust_verified(c->docs[j].trust) && strcasecmp(c->docs[j].app, name) == 0)
            return 1;
    return 0;
}

/* Whether the `size` bytes at `icon` are the icon of an entry of a verified
 * package. */
static int verified_icon(const app_catalog_t* c, const uint8_t* icon, uint32_t size) {
    for (uint32_t j = 0; j < c->count; ++j) {
        const app_entry_t* v = &c->items[j];
        if (trust_verified(v->trust) && v->icon && v->icon_size == size &&
            memcmp(v->icon, icon, size) == 0)
            return 1;
    }
    return 0;
}

static char* copy_n(const char* s, size_t len) {
    char* out = (char*)malloc(len + 1);
    if (out) {
        memcpy(out, s, len);
        out[len] = '\0';
    }
    return out;
}

/* The file name of `path` without its ".wap" suffix, as a new string; NULL
 * when memory is short. */
static char* package_file_name(const char* path) {
    const char* base = strrchr(path, '/');
    base = base ? base + 1 : path;
    size_t len = strlen(base);
    if (len > 4 && strcmp(base + len - 4, ".wap") == 0)
        len -= 4;
    return copy_n(base, len);
}

/* The name an unverified package at `path` shows under in place of a
 * verified name, as a new string; NULL when memory is short. */
static char* own_name(const app_catalog_t* c, const char* path) {
    char* name = package_file_name(path);
    if (name && verified_name(c, name)) {
        free(name);
        name = copy_n(path, strlen(path));
    }
    return name;
}

/* Rename the record whose name is `*name` when it is a verified name. Every
 * decision reads the names as they were before any renaming: a verified
 * record is never renamed, so the verified names do not change while this
 * runs. Returns whether the record was renamed. */
static int rename_if_verified(const app_catalog_t* c, char** name, const char* path,
                              uint8_t* flags) {
    if (!verified_name(c, *name))
        return 0;
    char* own = own_name(c, path);
    if (own) {
        free(*name);
        *name = own;
    }
    *flags |= WASMOS_APPREG_ENTRY_RENAMED;
    return 1;
}

void appreg_icon_cap(app_catalog_t* c, uint32_t max) {
    for (uint32_t i = 0; i < c->count; ++i) {
        app_entry_t* e = &c->items[i];
        if (e->icon && e->icon_size > max) {
            free(e->icon);
            e->icon = NULL;
            e->icon_size = 0;
            e->icon_format = 0;
            e->trust_flags |= WASMOS_APPREG_ENTRY_ICON_TOO_LARGE;
        }
    }
}

/* The rule for entry `e` against the verified names and icons of `c`. */
static void entry_rule(const app_catalog_t* c, app_entry_t* e) {
    if (trust_verified(e->trust))
        return;
    const int renamed = rename_if_verified(c, &e->name, e->path, &e->trust_flags);
    if (e->icon && (renamed || verified_icon(c, e->icon, e->icon_size))) {
        free(e->icon);
        e->icon = NULL;
        e->icon_size = 0;
        e->icon_format = 0;
        e->trust_flags |= WASMOS_APPREG_ENTRY_ICON_WITHHELD;
    }
}

void appreg_naming_rule_entry(const app_catalog_t* listing, app_entry_t* e) {
    entry_rule(listing, e);
}

void appreg_naming_rule(app_catalog_t* c) {
    for (uint32_t i = 0; i < c->count; ++i)
        entry_rule(c, &c->items[i]);
    for (uint32_t i = 0; i < c->doc_count; ++i) {
        app_doc_t* d = &c->docs[i];
        if (!trust_verified(d->trust))
            (void)rename_if_verified(c, &d->app, d->path, &d->trust_flags);
    }
}
