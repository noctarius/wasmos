/* make_wasmos_app_needed.c - the NEEDED list of a fixed-layout main module
 * (make_wasmos_app_needed.h). */
#include "make_wasmos_app_needed.h"

#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

/* dylink.0 subsection types (DynamicLinking.md). */
#define DYLINK_MEM_INFO 1u
#define DYLINK_NEEDED 2u

/* A growable byte buffer; `failed` is set once an allocation fails, after
 * which every append is a no-op. */
typedef struct {
    uint8_t* bytes;
    size_t len;
    size_t cap;
    int failed;
} buf_t;

static void buf_put(buf_t* b, const void* p, size_t n) {
    if (b->failed) {
        return;
    }
    if (b->len + n > b->cap) {
        size_t cap = b->cap ? b->cap * 2u : 256u;
        while (cap < b->len + n) {
            cap *= 2u;
        }
        uint8_t* grown = realloc(b->bytes, cap);
        if (!grown) {
            b->failed = 1;
            return;
        }
        b->bytes = grown;
        b->cap = cap;
    }
    memcpy(b->bytes + b->len, p, n);
    b->len += n;
}

static void buf_leb(buf_t* b, uint32_t v) {
    do {
        uint8_t byte = (uint8_t)(v & 0x7Fu);
        v >>= 7;
        if (v) {
            byte |= 0x80u;
        }
        buf_put(b, &byte, 1);
    } while (v);
}

static void buf_name(buf_t* b, const char* s) {
    buf_leb(b, (uint32_t)strlen(s));
    buf_put(b, s, strlen(s));
}

/* An unsigned LEB128 of at most 32 bits from [*p, end); 0 on success. */
static int read_leb(const uint8_t** p, const uint8_t* end, uint32_t* out) {
    uint32_t v = 0;
    for (uint32_t i = 0; i < 5u; ++i) {
        if (*p >= end) {
            return -1;
        }
        uint8_t b = *(*p)++;
        v |= (uint32_t)(b & 0x7Fu) << (7u * i);
        if ((b & 0x80u) == 0u) {
            *out = v;
            return 0;
        }
    }
    return -1;
}

/* The manifest's [libraries] needed list: *count names in *names (each
 * malloc'd), 0 names when the manifest has none. Returns 0 or -1. */
static int read_needed(const char* path, char*** names, uint32_t* count) {
    *names = NULL;
    *count = 0;
    FILE* f = fopen(path, "r");
    if (!f) {
        fprintf(stderr, "%s: cannot open\n", path);
        return -1;
    }
    char line[4096];
    int in_section = 0;
    int rc = 0;
    while (fgets(line, sizeof(line), f)) {
        char* s = line;
        char* hash = strchr(s, '#');
        if (hash) {
            *hash = '\0';
        }
        while (*s == ' ' || *s == '\t') {
            s++;
        }
        if (*s == '[') {
            in_section = strncmp(s, "[libraries]", 11) == 0;
            continue;
        }
        if (!in_section || strncmp(s, "needed", 6) != 0) {
            continue;
        }
        char* open = strchr(s, '[');
        char* close = open ? strchr(open, ']') : NULL;
        if (!open || !close) {
            fprintf(stderr, "%s: [libraries] needed must be a one-line array of strings\n", path);
            rc = -1;
            break;
        }
        for (char* q = open + 1; q < close;) {
            char* start = strchr(q, '"');
            if (!start || start > close) {
                break;
            }
            char* end = strchr(start + 1, '"');
            if (!end || end > close) {
                fprintf(stderr, "%s: [libraries] needed: unterminated string\n", path);
                rc = -1;
                break;
            }
            size_t len = (size_t)(end - start - 1);
            int bad =
                len < 5u || memchr(start + 1, '/', len) != NULL || memcmp(end - 4, ".wlp", 4) != 0;
            if (bad) {
                fprintf(stderr,
                        "%s: [libraries] needed: \"%.*s\" is not a library package file name "
                        "(<name>.wlp, no '/')\n",
                        path,
                        (int)len,
                        start + 1);
                rc = -1;
                break;
            }
            char** grown = realloc(*names, sizeof(char*) * (*count + 1u));
            if (grown) {
                *names = grown;
            }
            char* name = grown ? malloc(len + 1u) : NULL;
            if (!name) {
                fprintf(stderr, "%s: out of memory\n", path);
                rc = -1;
                break;
            }
            memcpy(name, start + 1, len);
            name[len] = '\0';
            (*names)[(*count)++] = name;
            q = end + 1;
        }
        break;
    }
    fclose(f);
    return rc;
}

static uint8_t* read_file(const char* path, size_t* size) {
    FILE* f = fopen(path, "rb");
    if (!f) {
        return NULL;
    }
    uint8_t* bytes = NULL;
    size_t len = 0;
    uint8_t chunk[65536];
    size_t n;
    while ((n = fread(chunk, 1, sizeof(chunk), f)) > 0) {
        uint8_t* grown = realloc(bytes, len + n);
        if (!grown) {
            free(bytes);
            fclose(f);
            return NULL;
        }
        bytes = grown;
        memcpy(bytes + len, chunk, n);
        len += n;
    }
    fclose(f);
    *size = len;
    return bytes;
}

int wap_set_needed(const char* manifest_path, const char* in_path, const char* out_path) {
    char** names = NULL;
    uint32_t count = 0;
    if (read_needed(manifest_path, &names, &count) != 0) {
        return -1;
    }
    size_t size = 0;
    uint8_t* wasm = read_file(in_path, &size);
    static const uint8_t header[8] = {0x00, 0x61, 0x73, 0x6D, 0x01, 0x00, 0x00, 0x00};
    int rc = -1;
    buf_t out = {0};
    buf_t dylink = {0};
    buf_t rest = {0};
    if (!wasm || size < sizeof(header) || memcmp(wasm, header, sizeof(header)) != 0) {
        fprintf(stderr, "%s: not a wasm module\n", in_path);
        goto done;
    }
    if (count == 0) {
        rc = 0;
        if (strcmp(in_path, out_path) != 0) {
            FILE* f = fopen(out_path, "wb");
            rc = (f && fwrite(wasm, 1, size, f) == size) ? 0 : -1;
            if (f) {
                rc = fclose(f) == 0 ? rc : -1;
            }
        }
        goto done;
    }

    /* The new dylink.0 body: its name, the old subsections but NEEDED, then the
     * new NEEDED. Every other section is copied in order after it. */
    buf_name(&dylink, "dylink.0");
    int had_dylink = 0;
    const uint8_t* p = wasm + sizeof(header);
    const uint8_t* end = wasm + size;
    while (p < end) {
        const uint8_t* section = p;
        uint8_t id = *p++;
        uint32_t len = 0;
        if (read_leb(&p, end, &len) != 0 || len > (size_t)(end - p)) {
            fprintf(stderr, "%s: malformed section\n", in_path);
            goto done;
        }
        const uint8_t* body = p;
        const uint8_t* body_end = p + len;
        p = body_end;
        if (id == 0u) {
            const uint8_t* q = body;
            uint32_t name_len = 0;
            if (read_leb(&q, body_end, &name_len) != 0 || name_len > (size_t)(body_end - q)) {
                fprintf(stderr, "%s: malformed custom section\n", in_path);
                goto done;
            }
            if (name_len == 8u && memcmp(q, "dylink.0", 8) == 0) {
                had_dylink = 1;
                q += name_len;
                while (q < body_end) {
                    const uint8_t* sub = q;
                    uint8_t type = *q++;
                    uint32_t sub_len = 0;
                    if (read_leb(&q, body_end, &sub_len) != 0 || sub_len > (size_t)(body_end - q)) {
                        fprintf(stderr, "%s: malformed dylink.0 section\n", in_path);
                        goto done;
                    }
                    q += sub_len;
                    if (type != DYLINK_NEEDED) {
                        buf_put(&dylink, sub, (size_t)(q - sub));
                    }
                }
                continue;
            }
        }
        buf_put(&rest, section, (size_t)(body_end - section));
    }
    if (!had_dylink) {
        static const uint8_t mem_info[] = {DYLINK_MEM_INFO, 4, 0, 0, 0, 0};
        buf_put(&dylink, mem_info, sizeof(mem_info));
    }
    buf_t needed = {0};
    buf_leb(&needed, count);
    for (uint32_t i = 0; i < count; ++i) {
        buf_name(&needed, names[i]);
    }
    uint8_t type = DYLINK_NEEDED;
    buf_put(&dylink, &type, 1);
    buf_leb(&dylink, (uint32_t)needed.len);
    buf_put(&dylink, needed.bytes, needed.len);
    int needed_failed = needed.failed;
    free(needed.bytes);

    buf_put(&out, header, sizeof(header));
    uint8_t custom = 0;
    buf_put(&out, &custom, 1);
    buf_leb(&out, (uint32_t)dylink.len);
    buf_put(&out, dylink.bytes, dylink.len);
    buf_put(&out, rest.bytes, rest.len);
    if (out.failed || dylink.failed || rest.failed || needed_failed) {
        fprintf(stderr, "%s: out of memory\n", in_path);
        goto done;
    }
    FILE* f = fopen(out_path, "wb");
    if (!f || fwrite(out.bytes, 1, out.len, f) != out.len) {
        fprintf(stderr, "%s: cannot write\n", out_path);
        if (f) {
            fclose(f);
        }
        goto done;
    }
    rc = fclose(f) == 0 ? 0 : -1;

done:
    for (uint32_t i = 0; i < count; ++i) {
        free(names[i]);
    }
    free(names);
    free(wasm);
    free(out.bytes);
    free(dylink.bytes);
    free(rest.bytes);
    return rc;
}
