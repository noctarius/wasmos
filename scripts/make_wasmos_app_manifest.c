/* make_wasmos_app_manifest.c - the packer's app manifest (CBOR) and asset table.
 * See make_wasmos_app_manifest.h for the contract and
 * docs/architecture/13-runtime-and-packaging.md ("App Manifest") for the keys. */
#include "make_wasmos_app_manifest.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "cbor.h"
#include "nanosvg.h"
#include "tinyvg.h"
#include "wasmos_wap_format.h"

/* ---- growable byte buffer ---------------------------------------------------- */

typedef struct {
    uint8_t* p;
    size_t n;
    size_t cap;
} buf_t;

static int buf_put(buf_t* b, const void* data, size_t len) {
    if (b->n + len > b->cap) {
        size_t cap = b->cap ? b->cap * 2u : 64u;
        while (cap < b->n + len) {
            cap *= 2u;
        }
        uint8_t* p = (uint8_t*)realloc(b->p, cap);
        if (!p) {
            return -1;
        }
        b->p = p;
        b->cap = cap;
    }
    if (len) {
        memcpy(b->p + b->n, data, len);
    }
    b->n += len;
    return 0;
}

static void buf_free(buf_t* b) {
    free(b->p);
    b->p = NULL;
    b->n = b->cap = 0;
}

/* ---- the [app] tables ------------------------------------------------------------ */

#define MAX_LIST 32
#define MAX_DOCUMENTS 16
#define MAX_LAUNCHERS 16

typedef struct {
    char* item[MAX_LIST];
    int n;
    int set;
} str_list_t;

typedef struct {
    char* name;
    char* role;
    str_list_t extensions;
} document_t;

typedef struct {
    char* name;
    char* category;
    char* icon; /* path, as written in the manifest */
    str_list_t args;
} launcher_t;

typedef struct {
    int present;
    char* display_name;
    char* version;
    char* category;
    char* description;
    char* icon;
    document_t doc[MAX_DOCUMENTS];
    int doc_count;
    launcher_t launcher[MAX_LAUNCHERS];
    int launcher_count;
} app_t;

static void list_free(str_list_t* l) {
    for (int i = 0; i < l->n; ++i) {
        free(l->item[i]);
    }
    l->n = 0;
}

static void app_free(app_t* a) {
    free(a->display_name);
    free(a->version);
    free(a->category);
    free(a->description);
    free(a->icon);
    for (int i = 0; i < a->doc_count; ++i) {
        free(a->doc[i].name);
        free(a->doc[i].role);
        list_free(&a->doc[i].extensions);
    }
    for (int i = 0; i < a->launcher_count; ++i) {
        free(a->launcher[i].name);
        free(a->launcher[i].category);
        free(a->launcher[i].icon);
        list_free(&a->launcher[i].args);
    }
    memset(a, 0, sizeof(*a));
}

static char* skip_ws(char* s) {
    while (*s == ' ' || *s == '\t') {
        ++s;
    }
    return s;
}

/* Parses a TOML basic string at *pp ("..." with \" and \\ as the only escapes)
 * into a malloc'd copy and advances *pp past it. */
static char* parse_string(char** pp) {
    char* p = *pp;
    if (*p != '"') {
        return NULL;
    }
    ++p;
    size_t cap = strlen(p) + 1u;
    char* out = (char*)malloc(cap);
    size_t n = 0;
    if (!out) {
        return NULL;
    }
    while (*p && *p != '"') {
        if (*p == '\\') {
            ++p;
            if (*p != '"' && *p != '\\') {
                free(out);
                return NULL;
            }
        }
        out[n++] = *p++;
    }
    if (*p != '"') {
        free(out);
        return NULL;
    }
    out[n] = '\0';
    *pp = p + 1;
    return out;
}

/* Parses `[ "a", "b" ]` into *l. */
static int parse_string_list(char* p, str_list_t* l) {
    p = skip_ws(p);
    if (*p != '[') {
        return -1;
    }
    p = skip_ws(p + 1);
    l->set = 1;
    if (*p == ']') {
        return *skip_ws(p + 1) == '\0' ? 0 : -1;
    }
    for (;;) {
        if (l->n >= MAX_LIST) {
            return -1;
        }
        char* s = parse_string(&p);
        if (!s) {
            return -1;
        }
        l->item[l->n++] = s;
        p = skip_ws(p);
        if (*p == ',') {
            p = skip_ws(p + 1);
            continue;
        }
        if (*p == ']') {
            return *skip_ws(p + 1) == '\0' ? 0 : -1;
        }
        return -1;
    }
}

/* Parses a lone string value: the whole remainder must be one string. */
static int parse_string_value(char* p, char** out) {
    if (*out) {
        return -1; /* a key given twice */
    }
    p = skip_ws(p);
    char* s = parse_string(&p);
    if (!s) {
        return -1;
    }
    if (*skip_ws(p) != '\0') {
        free(s);
        return -1;
    }
    *out = s;
    return 0;
}

/* Strips a '#' comment that is outside a string, and trailing whitespace. */
static void strip_comment(char* s) {
    int in_str = 0;
    for (char* p = s; *p; ++p) {
        if (in_str && *p == '\\' && p[1]) {
            ++p;
            continue;
        }
        if (*p == '"') {
            in_str = !in_str;
        } else if (*p == '#' && !in_str) {
            *p = '\0';
            break;
        }
    }
    size_t n = strlen(s);
    while (n && (s[n - 1] == ' ' || s[n - 1] == '\t' || s[n - 1] == '\r' || s[n - 1] == '\n')) {
        s[--n] = '\0';
    }
}

enum { SEC_OTHER, SEC_APP, SEC_DOC, SEC_LAUNCHER };

static int app_set(app_t* a, int sec, const char* key, char* val) {
    if (sec == SEC_APP) {
        if (strcmp(key, "display_name") == 0)
            return parse_string_value(val, &a->display_name);
        if (strcmp(key, "version") == 0)
            return parse_string_value(val, &a->version);
        if (strcmp(key, "category") == 0)
            return parse_string_value(val, &a->category);
        if (strcmp(key, "description") == 0)
            return parse_string_value(val, &a->description);
        if (strcmp(key, "icon") == 0)
            return parse_string_value(val, &a->icon);
        return -2;
    }
    if (sec == SEC_DOC) {
        document_t* d = &a->doc[a->doc_count - 1];
        if (strcmp(key, "name") == 0)
            return parse_string_value(val, &d->name);
        if (strcmp(key, "role") == 0)
            return parse_string_value(val, &d->role);
        if (strcmp(key, "extensions") == 0)
            return d->extensions.set ? -1 : parse_string_list(val, &d->extensions);
        return -2;
    }
    launcher_t* l = &a->launcher[a->launcher_count - 1];
    if (strcmp(key, "name") == 0)
        return parse_string_value(val, &l->name);
    if (strcmp(key, "category") == 0)
        return parse_string_value(val, &l->category);
    if (strcmp(key, "icon") == 0)
        return parse_string_value(val, &l->icon);
    if (strcmp(key, "args") == 0)
        return l->args.set ? -1 : parse_string_list(val, &l->args);
    return -2;
}

static int extension_valid(const char* e) {
    if (!*e) {
        return 0;
    }
    for (; *e; ++e) {
        char c = *e;
        if (!((c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') || (c >= '0' && c <= '9'))) {
            return 0;
        }
    }
    return 1;
}

/* Reads the [app] tables of `path` into *a. */
static int app_parse(const char* path, app_t* a) {
    memset(a, 0, sizeof(*a));
    FILE* f = fopen(path, "rb");
    if (!f) {
        fprintf(stderr, "%s: cannot open\n", path);
        return -1;
    }
    int sec = SEC_OTHER;
    int lineno = 0;
    char line[1024];
    while (fgets(line, sizeof(line), f)) {
        ++lineno;
        strip_comment(line);
        char* s = skip_ws(line);
        if (*s == '\0') {
            continue;
        }
        if (*s == '[') {
            if (strcmp(s, "[app]") == 0) {
                if (a->present) {
                    fprintf(stderr, "%s:%d: [app] given twice\n", path, lineno);
                    goto fail;
                }
                a->present = 1;
                sec = SEC_APP;
            } else if (strcmp(s, "[[app.document]]") == 0) {
                if (a->doc_count >= MAX_DOCUMENTS) {
                    fprintf(stderr,
                            "%s:%d: more than %d [[app.document]]\n",
                            path,
                            lineno,
                            MAX_DOCUMENTS);
                    goto fail;
                }
                ++a->doc_count;
                sec = SEC_DOC;
            } else if (strcmp(s, "[[app.launcher]]") == 0) {
                if (a->launcher_count >= MAX_LAUNCHERS) {
                    fprintf(stderr,
                            "%s:%d: more than %d [[app.launcher]]\n",
                            path,
                            lineno,
                            MAX_LAUNCHERS);
                    goto fail;
                }
                ++a->launcher_count;
                sec = SEC_LAUNCHER;
            } else if (strncmp(s, "[app.", 5) == 0 || strncmp(s, "[[app.", 6) == 0) {
                fprintf(stderr, "%s:%d: unknown app table %s\n", path, lineno, s);
                goto fail;
            } else {
                sec = SEC_OTHER;
            }
            continue;
        }
        if (sec == SEC_OTHER) {
            continue;
        }
        char* eq = strchr(s, '=');
        if (!eq) {
            fprintf(stderr, "%s:%d: expected key = value\n", path, lineno);
            goto fail;
        }
        *eq = '\0';
        char* key = s;
        size_t kn = strlen(key);
        while (kn && (key[kn - 1] == ' ' || key[kn - 1] == '\t')) {
            key[--kn] = '\0';
        }
        int rc = app_set(a, sec, key, eq + 1);
        if (rc == -2) {
            fprintf(stderr, "%s:%d: unknown key '%s'\n", path, lineno, key);
            goto fail;
        }
        if (rc != 0) {
            fprintf(stderr, "%s:%d: bad or repeated value for '%s'\n", path, lineno, key);
            goto fail;
        }
    }
    fclose(f);
    f = NULL;
    if ((a->doc_count || a->launcher_count) && !a->present) {
        fprintf(stderr, "%s: [[app.document]] / [[app.launcher]] without [app]\n", path);
        goto fail;
    }
    if (a->present && (!a->display_name || !a->display_name[0])) {
        fprintf(stderr, "%s: [app] needs display_name\n", path);
        goto fail;
    }
    for (int i = 0; i < a->doc_count; ++i) {
        document_t* d = &a->doc[i];
        if (!d->name || !d->name[0] || d->extensions.n == 0) {
            fprintf(stderr, "%s: [[app.document]] #%d needs name and extensions\n", path, i + 1);
            goto fail;
        }
        for (int j = 0; j < d->extensions.n; ++j) {
            if (!extension_valid(d->extensions.item[j])) {
                fprintf(stderr,
                        "%s: extension '%s' is not [A-Za-z0-9]+ (no dot)\n",
                        path,
                        d->extensions.item[j]);
                goto fail;
            }
        }
        if (!d->role) {
            d->role = strdup("viewer");
        } else if (strcmp(d->role, "editor") != 0 && strcmp(d->role, "viewer") != 0) {
            fprintf(stderr, "%s: role '%s' is not editor or viewer\n", path, d->role);
            goto fail;
        }
    }
    return 0;
fail:
    if (f) {
        fclose(f);
    }
    app_free(a);
    return -1;
}

/* ---- icons ------------------------------------------------------------------------- */

typedef struct {
    char* path; /* as written in the manifest */
    char name[WASMOS_APP_ASSET_NAME_MAX + 1];
    uint16_t format;
    uint8_t* data;
    uint32_t size;
} icon_t;

typedef struct {
    icon_t icon[1 + MAX_LAUNCHERS];
    int n;
} icons_t;

static void icons_free(icons_t* ic) {
    for (int i = 0; i < ic->n; ++i) {
        free(ic->icon[i].path);
        free(ic->icon[i].data);
    }
    ic->n = 0;
}

/* ---- SVG icons -------------------------------------------------------------------
 * libui draws SVG icons with nanosvg (wasmos/libui_svg.h), which skips every
 * element it does not know without a word, so an icon using one would ship
 * drawing partly or blank. An icon must use only the elements below, all of
 * which nanosvg draws or which draw nothing anyway, with <svg> only as the
 * root (nanosvg takes an inner <svg>'s size as the image's). Namespaced
 * elements are accepted only under the editor-metadata prefixes below: any
 * other prefix may be bound to the SVG namespace itself, and nanosvg, which
 * matches bare names, would skip a <s:path> that a renderer draws. */

static const char* const SVG_ELEMENTS[] = {
    "svg",
    "g",
    "defs",
    "path",
    "rect",
    "circle",
    "ellipse",
    "line",
    "polyline",
    "polygon",
    "stop",
    "linearGradient",
    "radialGradient",
    "title",
    "desc",
    "metadata",
};

static const char* const SVG_METADATA_PREFIXES[] = {
    "sodipodi",
    "inkscape",
    "rdf",
    "cc",
    "dc",
    "sketch",
};

/* Whether `name` (`len` bytes) is in `set` (`n` entries). */
static int name_in(const char* const* set, size_t n, const char* name, size_t len) {
    for (size_t i = 0; i < n; ++i) {
        if (strlen(set[i]) == len && strncmp(name, set[i], len) == 0) {
            return 1;
        }
    }
    return 0;
}

/* Skips `p` past the first `end` at or after it; NULL when there is none. */
static const char* skip_past(const char* p, const char* end) {
    const char* at = strstr(p, end);
    return at ? at + strlen(end) : NULL;
}

/* 0 when every element of the NUL-terminated document `text` is one nanosvg
 * draws (SVG_ELEMENTS); otherwise reports the first other one and returns -1. */
static int svg_elements_ok(const char* manifest, const char* rel, const char* text) {
    int elements = 0;
    for (const char* p = strchr(text, '<'); p; p = strchr(p, '<')) {
        ++p;
        if (*p == '?') {
            p = skip_past(p, "?>");
        } else if (strncmp(p, "!--", 3) == 0) {
            p = skip_past(p + 3, "-->");
        } else if (strncmp(p, "![CDATA[", 8) == 0) {
            p = skip_past(p + 8, "]]>");
        } else if (*p == '!' || *p == '/') {
            p = skip_past(p, ">");
        } else {
            size_t len = strcspn(p, " \t\r\n/>");
            const char* colon = memchr(p, ':', len);
            const int is_svg = len == 3 && strncmp(p, "svg", 3) == 0;
            int known;
            if (colon) {
                known = name_in(SVG_METADATA_PREFIXES,
                                sizeof(SVG_METADATA_PREFIXES) / sizeof(SVG_METADATA_PREFIXES[0]),
                                p,
                                (size_t)(colon - p));
            } else if (is_svg) {
                known = elements == 0;
            } else {
                known =
                    name_in(SVG_ELEMENTS, sizeof(SVG_ELEMENTS) / sizeof(SVG_ELEMENTS[0]), p, len);
            }
            elements++;
            if (!known) {
                fprintf(stderr,
                        "%s: icon %s uses <%.*s>%s, which the icon renderer (nanosvg) does not "
                        "draw\n",
                        manifest,
                        rel,
                        (int)len,
                        p,
                        is_svg ? " below the root" : "");
                return -1;
            }
            continue;
        }
        if (!p) {
            fprintf(stderr, "%s: icon %s has an unterminated markup section\n", manifest, rel);
            return -1;
        }
    }
    return 0;
}

/* The `n` bytes at `data` parsed, when they are an SVG icon libui can draw:
 * only elements nanosvg draws, and an image nanosvg parses into at least one
 * shape with a size. Reports the problem and returns NULL otherwise. The
 * caller releases the image with nsvgDelete. */
static NSVGimage* svg_icon_parse(const char* manifest, const char* rel, const uint8_t* data,
                                 size_t n) {
    char* text = (char*)malloc(n + 1u);
    if (!text) {
        fprintf(stderr, "%s: out of memory checking icon %s\n", manifest, rel);
        return NULL;
    }
    memcpy(text, data, n);
    text[n] = '\0';
    if (strlen(text) != n) {
        fprintf(stderr, "%s: icon %s contains a NUL byte\n", manifest, rel);
        free(text);
        return NULL;
    }
    if (svg_elements_ok(manifest, rel, text) != 0) {
        free(text);
        return NULL;
    }
    /* nsvgParse parses in place; `text` is not used afterwards. */
    NSVGimage* image = nsvgParse(text, "px", 96.0f);
    free(text);
    const char* why = !image                                              ? "is not an SVG image"
                      : !image->shapes                                    ? "has no shape"
                      : !(image->width > 0.0f) || !(image->height > 0.0f) ? "has no size"
                                                                          : NULL;
    if (why) {
        fprintf(stderr, "%s: icon %s %s\n", manifest, rel, why);
        if (image) {
            nsvgDelete(image);
        }
        return NULL;
    }
    return image;
}

/* 0 when the `n` bytes at `data` are a TinyVG document libui can draw (the
 * decoder of src/shared/tinyvg accepts it and it draws something). Reports
 * the problem and returns -1 otherwise. */
static int tvg_icon_ok(const char* manifest, const char* rel, const uint8_t* data, size_t n) {
    NSVGimage* image = NULL;
    const tvg_status_t st = tvg_decode(data, n, &image);
    if (st != TVG_OK) {
        fprintf(stderr, "%s: icon %s: TinyVG %s\n", manifest, rel, tvg_status_str(st));
        return -1;
    }
    nsvgDelete(image);
    return 0;
}

static int asset_name_ok(const char* s) {
    size_t n = strlen(s);
    if (n == 0 || n > WASMOS_APP_ASSET_NAME_MAX || s[0] == '.') {
        return 0;
    }
    for (; *s; ++s) {
        char c = *s;
        if (!((c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') || (c >= '0' && c <= '9') ||
              c == '.' || c == '_' || c == '-')) {
            return 0;
        }
    }
    return 1;
}

/* Adds the icon at `rel` (relative to the manifest at `manifest`) unless already
 * added, and points *name at its asset name. */
static int icon_add(icons_t* ic, const char* manifest, const char* rel, const char** name) {
    for (int i = 0; i < ic->n; ++i) {
        if (strcmp(ic->icon[i].path, rel) == 0) {
            *name = ic->icon[i].name;
            return 0;
        }
    }
    const char* base = strrchr(rel, '/');
    base = base ? base + 1 : rel;
    const char* ext = strrchr(base, '.');
    uint16_t format = 0;
    if (ext && strcmp(ext, ".svg") == 0) {
        format = WASMOS_APP_ASSET_FORMAT_SVG;
    } else if (ext && strcmp(ext, ".tvg") == 0) {
        format = WASMOS_APP_ASSET_FORMAT_TVG;
    } else {
        fprintf(stderr, "%s: icon '%s' is neither .svg nor .tvg\n", manifest, rel);
        return -1;
    }
    if (!asset_name_ok(base) || strcmp(base, WASMOS_APP_MANIFEST_ASSET) == 0) {
        fprintf(stderr, "%s: icon file name '%s' is not a valid asset name\n", manifest, base);
        return -1;
    }
    for (int i = 0; i < ic->n; ++i) {
        if (strcmp(ic->icon[i].name, base) == 0) {
            fprintf(stderr, "%s: two icons share the file name '%s'\n", manifest, base);
            return -1;
        }
    }
    /* Resolve against the manifest's directory. */
    const char* slash = strrchr(manifest, '/');
    size_t dir_len = slash ? (size_t)(slash - manifest) + 1u : 0u;
    char* full = (char*)malloc(dir_len + strlen(rel) + 1u);
    if (!full) {
        return -1;
    }
    memcpy(full, manifest, dir_len);
    strcpy(full + dir_len, rel);
    FILE* f = fopen(full, "rb");
    if (!f) {
        fprintf(stderr, "%s: cannot read icon %s\n", manifest, full);
        free(full);
        return -1;
    }
    free(full);
    buf_t b = {0};
    uint8_t chunk[4096];
    size_t got;
    while ((got = fread(chunk, 1, sizeof(chunk), f)) > 0) {
        if (b.n + got > WASMOS_APP_MAX_ASSET_BYTES || buf_put(&b, chunk, got) != 0) {
            fprintf(stderr, "%s: icon %s is too large\n", manifest, rel);
            fclose(f);
            buf_free(&b);
            return -1;
        }
    }
    fclose(f);
    if (b.n == 0) {
        fprintf(stderr, "%s: icon %s is empty\n", manifest, rel);
        return -1;
    }
    char asset[WASMOS_APP_ASSET_NAME_MAX + 1];
    snprintf(asset, sizeof(asset), "%s", base);
    if (format == WASMOS_APP_ASSET_FORMAT_TVG && tvg_icon_ok(manifest, rel, b.p, b.n) != 0) {
        buf_free(&b);
        return -1;
    }
    if (format == WASMOS_APP_ASSET_FORMAT_SVG) {
        NSVGimage* image = svg_icon_parse(manifest, rel, b.p, b.n);
        if (!image) {
            buf_free(&b);
            return -1;
        }
        /* An SVG icon TinyVG draws the same (tinyvg.h) is packed as TinyVG,
         * smaller and drawn without parsing XML, under the name with the .tvg
         * extension; any other stays SVG. */
        uint8_t* tvg = NULL;
        size_t tvg_len = 0;
        if (tvg_encode(image, &tvg, &tvg_len, NULL) == TVG_OK) {
            buf_free(&b);
            b.p = tvg;
            b.n = tvg_len;
            format = WASMOS_APP_ASSET_FORMAT_TVG;
            snprintf(asset + (ext - base), sizeof(asset) - (size_t)(ext - base), ".tvg");
        }
        nsvgDelete(image);
    }
    for (int i = 0; i < ic->n; ++i) {
        if (strcmp(ic->icon[i].name, asset) == 0) {
            fprintf(stderr, "%s: two icons pack as the asset '%s'\n", manifest, asset);
            buf_free(&b);
            return -1;
        }
    }
    icon_t* icon = &ic->icon[ic->n++];
    icon->path = strdup(rel);
    snprintf(icon->name, sizeof(icon->name), "%s", asset);
    icon->format = format;
    icon->data = b.p;
    icon->size = (uint32_t)b.n;
    *name = icon->name;
    return 0;
}

/* ---- encoding ------------------------------------------------------------------------
 * TinyCBOR writes the items; this code only fixes their order. Deterministic
 * encoding (RFC 8949 §4.2.1) sorts a map's keys by the bytewise order of their
 * encodings, which for text keys is shorter first, then bytewise -- so each map
 * below emits its keys in that order, and app_encode validates the result with
 * TinyCBOR's canonical-form check, which fails the build if a key is ever added
 * out of order. */

static CborError put_text(CborEncoder* e, const char* key, const char* value) {
    CborError err = cbor_encode_text_stringz(e, key);
    return err ? err : cbor_encode_text_stringz(e, value);
}

static CborError put_list(CborEncoder* e, const char* key, const str_list_t* l) {
    CborEncoder arr;
    CborError err = cbor_encode_text_stringz(e, key);
    err = err ? err : cbor_encoder_create_array(e, &arr, (size_t)l->n);
    for (int i = 0; !err && i < l->n; ++i) {
        err = cbor_encode_text_stringz(&arr, l->item[i]);
    }
    return err ? err : cbor_encoder_close_container(e, &arr);
}

/* {"name", "role", "extensions"} */
static CborError put_document(CborEncoder* e, const document_t* d) {
    CborEncoder m;
    CborError err = cbor_encoder_create_map(e, &m, 3);
    err = err ? err : put_text(&m, "name", d->name);
    err = err ? err : put_text(&m, "role", d->role);
    err = err ? err : put_list(&m, "extensions", &d->extensions);
    return err ? err : cbor_encoder_close_container(e, &m);
}

/* {"args", "icon"?, "name"?, "category"?}; `icon` is the asset name. */
static CborError put_launcher(CborEncoder* e, const launcher_t* l, const char* icon) {
    CborEncoder m;
    size_t n = 1u + (icon != NULL) + (l->name != NULL) + (l->category != NULL);
    CborError err = cbor_encoder_create_map(e, &m, n);
    err = err ? err : put_list(&m, "args", &l->args);
    if (!err && icon)
        err = put_text(&m, "icon", icon);
    if (!err && l->name)
        err = put_text(&m, "name", l->name);
    if (!err && l->category)
        err = put_text(&m, "category", l->category);
    return err ? err : cbor_encoder_close_container(e, &m);
}

/* Encodes *a as the app.manifest map into out[0..cap) and sets *len, collecting
 * icons into *ic. The top-level keys, in order: icon, version, category,
 * documents, launchers, description, display_name. */
static int app_encode(const char* path, const app_t* a, icons_t* ic, uint8_t* out, size_t cap,
                      size_t* len) {
    const char* icon = NULL;
    const char* launcher_icon[MAX_LAUNCHERS] = {0};
    if (a->icon && icon_add(ic, path, a->icon, &icon) != 0) {
        return -1;
    }
    for (int i = 0; i < a->launcher_count; ++i) {
        if (a->launcher[i].icon &&
            icon_add(ic, path, a->launcher[i].icon, &launcher_icon[i]) != 0) {
            return -1;
        }
    }
    CborEncoder root;
    CborEncoder m;
    size_t n = 1u + (icon != NULL) + (a->version != NULL) + (a->category != NULL) +
               (a->doc_count != 0) + (a->launcher_count != 0) + (a->description != NULL);
    cbor_encoder_init(&root, out, cap, 0);
    CborError err = cbor_encoder_create_map(&root, &m, n);
    if (!err && icon)
        err = put_text(&m, "icon", icon);
    if (!err && a->version)
        err = put_text(&m, "version", a->version);
    if (!err && a->category)
        err = put_text(&m, "category", a->category);
    if (!err && a->doc_count) {
        CborEncoder arr;
        err = cbor_encode_text_stringz(&m, "documents");
        err = err ? err : cbor_encoder_create_array(&m, &arr, (size_t)a->doc_count);
        for (int i = 0; !err && i < a->doc_count; ++i) {
            err = put_document(&arr, &a->doc[i]);
        }
        err = err ? err : cbor_encoder_close_container(&m, &arr);
    }
    if (!err && a->launcher_count) {
        CborEncoder arr;
        err = cbor_encode_text_stringz(&m, "launchers");
        err = err ? err : cbor_encoder_create_array(&m, &arr, (size_t)a->launcher_count);
        for (int i = 0; !err && i < a->launcher_count; ++i) {
            err = put_launcher(&arr, &a->launcher[i], launcher_icon[i]);
        }
        err = err ? err : cbor_encoder_close_container(&m, &arr);
    }
    if (!err && a->description)
        err = put_text(&m, "description", a->description);
    err = err ? err : put_text(&m, "display_name", a->display_name);
    err = err ? err : cbor_encoder_close_container(&root, &m);
    if (err == CborErrorOutOfMemory) {
        fprintf(stderr, "%s: app manifest is over %u bytes\n", path, WASMOS_APP_MANIFEST_MAX);
        return -1;
    }
    if (err) {
        fprintf(stderr, "%s: encoding the app manifest: %s\n", path, cbor_error_string(err));
        return -1;
    }
    *len = cbor_encoder_get_buffer_size(&root, out);

    /* What a reader will demand of it (wasmos/wap_meta.h). */
    CborParser parser;
    CborValue it;
    err = cbor_parser_init(out, *len, 0, &parser, &it);
    err = err ? err
              : cbor_value_validate(&it,
                                    CborValidateCanonicalFormat | CborValidateMapKeysAreUnique |
                                        CborValidateMapKeysAreString | CborValidateUtf8 |
                                        CborValidateCompleteData);
    if (err) {
        fprintf(stderr,
                "%s: the app manifest is not deterministic CBOR (%s); this is a packer bug\n",
                path,
                cbor_error_string(err));
        return -1;
    }
    return 0;
}

static int put_asset(buf_t* t, uint16_t format, const char* name, const uint8_t* data,
                     uint32_t size) {
    wasmos_app_asset_record_t rec;
    rec.format = format;
    rec.name_len = (uint16_t)strlen(name);
    rec.size = size;
    return buf_put(t, &rec, sizeof(rec)) != 0 || buf_put(t, name, rec.name_len) != 0 ||
                   buf_put(t, data, size) != 0
               ? -1
               : 0;
}

int wap_app_manifest_encode(const char* path, uint8_t** out, size_t* out_len) {
    app_t a;
    *out = NULL;
    *out_len = 0;
    if (app_parse(path, &a) != 0) {
        return -1;
    }
    if (!a.present) {
        app_free(&a);
        return 1;
    }
    icons_t ic = {0};
    uint8_t* cbor = (uint8_t*)malloc(WASMOS_APP_MANIFEST_MAX);
    int rc = cbor ? app_encode(path, &a, &ic, cbor, WASMOS_APP_MANIFEST_MAX, out_len) : -1;
    icons_free(&ic);
    app_free(&a);
    if (rc != 0) {
        free(cbor);
        *out_len = 0;
        return -1;
    }
    *out = cbor;
    return 0;
}

int wap_assets_build(const char* path, wap_assets_t* out) {
    app_t a;
    icons_t ic = {0};
    buf_t table = {0};
    size_t manifest_len = 0;
    memset(out, 0, sizeof(*out));
    if (app_parse(path, &a) != 0) {
        return -1;
    }
    if (!a.present) {
        app_free(&a);
        return 0;
    }
    uint8_t* manifest = (uint8_t*)malloc(WASMOS_APP_MANIFEST_MAX);
    int ok = manifest &&
             app_encode(path, &a, &ic, manifest, WASMOS_APP_MANIFEST_MAX, &manifest_len) == 0;
    app_free(&a);
    if (ok) {
        ok = put_asset(&table,
                       WASMOS_APP_ASSET_FORMAT_CBOR,
                       WASMOS_APP_MANIFEST_ASSET,
                       manifest,
                       (uint32_t)manifest_len) == 0;
    }
    for (int i = 0; ok && i < ic.n; ++i) {
        ok = put_asset(
                 &table, ic.icon[i].format, ic.icon[i].name, ic.icon[i].data, ic.icon[i].size) == 0;
    }
    uint32_t count = 1u + (uint32_t)ic.n;
    if (ok && (count > WASMOS_APP_MAX_ASSETS || table.n > WASMOS_APP_MAX_ASSET_BYTES)) {
        fprintf(stderr,
                "%s: assets exceed %u entries or %u bytes\n",
                path,
                WASMOS_APP_MAX_ASSETS,
                WASMOS_APP_MAX_ASSET_BYTES);
        ok = 0;
    }
    icons_free(&ic);
    free(manifest);
    if (!ok) {
        buf_free(&table);
        return -1;
    }
    out->bytes = table.p;
    out->size = (uint32_t)table.n;
    out->count = count;
    return 0;
}

void wap_assets_free(wap_assets_t* assets) {
    free(assets->bytes);
    memset(assets, 0, sizeof(*assets));
}

int wap_svg_to_tvg(const char* in, const char* out) {
    FILE* f = fopen(in, "rb");
    if (!f) {
        fprintf(stderr, "%s: cannot read\n", in);
        return 1;
    }
    buf_t b = {0};
    uint8_t chunk[4096];
    size_t got;
    while ((got = fread(chunk, 1, sizeof(chunk), f)) > 0) {
        if (buf_put(&b, chunk, got) != 0) {
            fprintf(stderr, "%s: out of memory\n", in);
            fclose(f);
            buf_free(&b);
            return 1;
        }
    }
    fclose(f);
    NSVGimage* image = svg_icon_parse(in, in, b.p, b.n);
    buf_free(&b);
    if (!image) {
        return 1;
    }
    uint8_t* tvg = NULL;
    size_t len = 0;
    const char* detail = NULL;
    const tvg_status_t st = tvg_encode(image, &tvg, &len, &detail);
    nsvgDelete(image);
    if (st != TVG_OK) {
        fprintf(stderr,
                "%s: not convertible to TinyVG: %s%s%s\n",
                in,
                tvg_status_str(st),
                detail ? ": " : "",
                detail ? detail : "");
        return 1;
    }
    FILE* o = fopen(out, "wb");
    int ok = o && fwrite(tvg, 1, len, o) == len;
    ok &= o && fclose(o) == 0;
    free(tvg);
    if (!ok) {
        fprintf(stderr, "%s: cannot write\n", out);
        return 1;
    }
    return 0;
}
