/* appreg_catalog.c - the registry's reader of the build's app catalog
 * (appreg_catalog.h). */
#include "appreg_catalog.h"

#include <stdlib.h>
#include <string.h>

#include "wasmos_driver_abi.h"
#include "wasmos_signed_file_format.h"

/* A cursor over the payload: every read is checked against its end. */
typedef struct {
    const uint8_t* p;
    uint32_t at, size;
} reader_t;

static int take(reader_t* r, void* out, uint32_t n) {
    if (n > r->size - r->at)
        return 0;
    memcpy(out, r->p + r->at, n);
    r->at += n;
    return 1;
}

/* Skip `n` bytes, answering where they start. */
static const uint8_t* skip(reader_t* r, uint32_t n) {
    if (n > r->size - r->at)
        return NULL;
    const uint8_t* at = r->p + r->at;
    r->at += n;
    return at;
}

/* Whether `len` bytes at `s` hold the byte `c`. */
static int holds(const char* s, uint32_t len, char c) {
    for (uint32_t i = 0; i < len; ++i)
        if (s[i] == c)
            return 1;
    return 0;
}

/* `len` bytes at `s` are an absolute path the catalog can carry: '/' first,
 * no trailing '/', no NUL, 2..WASMOS_APP_CATALOG_MAX_PATH bytes. */
static int path_ok(const char* s, uint32_t len) {
    return len >= 2u && len <= WASMOS_APP_CATALOG_MAX_PATH && s[0] == '/' && s[len - 1] != '/' &&
           !holds(s, len, '\0');
}

/* The path lies directly in the directory: one more component, no '/' in it. */
static int path_in_dir(const char* path, uint32_t path_len, const char* dir, uint32_t dir_len) {
    return path_len > dir_len + 1u && memcmp(path, dir, dir_len) == 0 && path[dir_len] == '/' &&
           !holds(path + dir_len + 1u, path_len - dir_len - 1u, '/');
}

/* Bytewise order of two length-bounded strings, a prefix first. */
static int path_cmp(const char* a, uint32_t alen, const char* b, uint32_t blen) {
    const int c = memcmp(a, b, alen < blen ? alen : blen);
    if (c != 0)
        return c;
    return alen < blen ? -1 : (alen > blen ? 1 : 0);
}

static int trust_ok(uint32_t trust) {
    return trust == APP_TRUST_SYSTEM || trust == APP_TRUST_PUBLISHER ||
           trust == APP_TRUST_UNSIGNED || trust == APP_TRUST_INVALID;
}

int32_t appreg_catalog_parse(appreg_catalog_t* c, uint8_t* payload, uint32_t size) {
    reader_t r = {payload, 0, size};
    wasmos_app_catalog_header_t h;
    memset(c, 0, sizeof(*c));
    if (!payload || !take(&r, &h, sizeof(h)) || h.version != WASMOS_APP_CATALOG_VERSION ||
        h.reserved0 != 0u || h.dir_count > WASMOS_APP_CATALOG_MAX_DIRS ||
        h.entry_count > WASMOS_APP_CATALOG_MAX_ENTRIES)
        return WASMOS_ERR_APPREG_BAD_CATALOG;
    c->dirs = (const char**)calloc(h.dir_count + 1u, sizeof(*c->dirs));
    c->dir_lens = (uint32_t*)calloc(h.dir_count + 1u, sizeof(*c->dir_lens));
    c->entries = (appreg_catalog_entry_t*)calloc(h.entry_count + 1u, sizeof(*c->entries));
    if (!c->dirs || !c->dir_lens || !c->entries) {
        appreg_catalog_clear(c);
        return WASMOS_NOMEM;
    }
    for (uint32_t i = 0; i < h.dir_count; ++i) {
        uint16_t len = 0;
        if (!take(&r, &len, sizeof(len)))
            goto bad;
        const char* dir = (const char*)skip(&r, len);
        if (!dir || !path_ok(dir, len))
            goto bad;
        c->dirs[i] = dir;
        c->dir_lens[i] = len;
    }
    c->dir_count = h.dir_count;
    for (uint32_t i = 0; i < h.entry_count; ++i) {
        wasmos_app_catalog_entry_t rec;
        appreg_catalog_entry_t* e = &c->entries[i];
        if (!take(&r, &rec, sizeof(rec)) || rec.reserved0 != 0u || !trust_ok(rec.trust) ||
            rec.prefix_len > WASMOS_APP_CATALOG_MAX_PREFIX)
            goto bad;
        e->path = (const char*)skip(&r, rec.path_len);
        e->prefix = skip(&r, rec.prefix_len);
        if (!e->path || !e->prefix || !path_ok(e->path, rec.path_len))
            goto bad;
        e->path_len = rec.path_len;
        e->size = rec.size;
        e->trust = rec.trust;
        memcpy(e->key_id, rec.key_id, sizeof(e->key_id));
        e->prefix_len = rec.prefix_len;
        int covered = 0;
        for (uint32_t d = 0; d < c->dir_count && !covered; ++d)
            covered = path_in_dir(e->path, e->path_len, c->dirs[d], c->dir_lens[d]);
        if (!covered ||
            (i > 0 &&
             path_cmp(c->entries[i - 1].path, c->entries[i - 1].path_len, e->path, e->path_len) >=
                 0))
            goto bad;
    }
    if (r.at != size)
        goto bad;
    c->entry_count = h.entry_count;
    c->payload = payload;
    c->payload_size = size;
    return WASMOS_ERR_NONE;
bad:
    free(c->dirs);
    free(c->dir_lens);
    free(c->entries);
    memset(c, 0, sizeof(*c));
    return WASMOS_ERR_APPREG_BAD_CATALOG;
}

const appreg_catalog_entry_t* appreg_catalog_find(const appreg_catalog_t* c, const char* path) {
    if (!c || !path)
        return NULL;
    const size_t n = strlen(path);
    if (n > WASMOS_APP_CATALOG_MAX_PATH)
        return NULL;
    uint32_t lo = 0, hi = c->entry_count;
    while (lo < hi) {
        const uint32_t mid = lo + (hi - lo) / 2u;
        const appreg_catalog_entry_t* e = &c->entries[mid];
        const int cmp = path_cmp(e->path, e->path_len, path, (uint32_t)n);
        if (cmp == 0)
            return e;
        if (cmp < 0)
            lo = mid + 1u;
        else
            hi = mid;
    }
    return NULL;
}

void appreg_catalog_clear(appreg_catalog_t* c) {
    if (!c)
        return;
    free(c->payload);
    free(c->dirs);
    free(c->dir_lens);
    free(c->entries);
    memset(c, 0, sizeof(*c));
}
