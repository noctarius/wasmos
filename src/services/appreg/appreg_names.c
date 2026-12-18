/* appreg_names.c - the app registry's naming rule (appreg_names.h). */
#include "appreg_names.h"

#include <stdlib.h>
#include <string.h>
#include <strings.h>

#include "wasmos_driver_abi.h"

static int trust_verified(uint8_t trust) {
    return trust == APP_TRUST_SYSTEM || trust == APP_TRUST_PUBLISHER;
}

/* Whether `name` is the name of an entry of a verified package, ASCII case
 * ignored: names a reader cannot tell apart count as one. */
static int verified_name(const app_catalog_t* c, const char* name) {
    for (uint32_t j = 0; j < c->count; ++j)
        if (trust_verified(c->items[j].trust) && strcasecmp(c->items[j].name, name) == 0)
            return 1;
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

void appreg_naming_rule(app_catalog_t* c) {
    for (uint32_t i = 0; i < c->count; ++i) {
        app_entry_t* e = &c->items[i];
        if (trust_verified(e->trust) || !verified_name(c, e->name))
            continue;
        char* name = package_file_name(e->path);
        if (name && verified_name(c, name)) {
            free(name);
            name = copy_n(e->path, strlen(e->path));
        }
        if (name) {
            free(e->name);
            e->name = name;
        }
        e->trust_flags |= WASMOS_APPREG_ENTRY_RENAMED;
    }
}
