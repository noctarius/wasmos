#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <ctype.h>
#include <limits.h>

#include "monocypher.h"
#include "monocypher-ed25519.h"

#include "make_wasmos_app_catalog.h"
#include "make_wasmos_app_rsa.h"

/* The container layout -- magic, version, header, every record, flags and
 * bounds -- is wasmos_wap_format.h, shared with the kernel parser
 * (src/kernel/wasmos_app.c) and the guest-side reader. A package is written in
 * exactly the order that header lists; nothing is padded or aligned between
 * sections, and the parser advances by the header's counts alone. All fields are
 * little-endian (the format is not byte-order portable). */
#include "wasmos_wap_format.h"
#include "make_wasmos_app_manifest.h"
#include "make_wasmos_app_needed.h"
#include "native_lib.h"
/* WASMOS_NATIVE_SYSCALL_ABI_TAG (--native-abi ring3), by path: the packer is
 * also built with nothing but the flags in .github/workflows/ci.yml. */
#include "../abi/generated/c/wasmos_syscall_ids.h"

/* ELF e_machine values that tag the WARP AOT binaries. */
#define EM_X86_64 62u
#define EM_AARCH64 183u
/* An Ed25519 signature (RFC 8032), and the seed and public key it is made from.
 * This packer signs with Ed25519 or RSA-PSS (make_wasmos_app_rsa.c). */
#define SIGNATURE_LEN WASMOS_APP_SIG_ED25519_LEN
#define SIG_RECORD_ED25519_LEN (WASMOS_APP_SIG_HEAD_LEN + SIGNATURE_LEN)
#define SEED_LEN 32u
#define PUBKEY_LEN 32u

/* Region kinds, as src/drivers/include/wasmos_driver_abi.h defines them (an
 * enum there, which the packer does not include). */
#define WASMOS_APP_REGION_IO 0u
#define WASMOS_APP_REGION_BAR 1u

static int capability_name_supported(const char* name) {
    if (!name) {
        return 0;
    }
    return strcmp(name, "ipc.basic") == 0 || strcmp(name, "io.port") == 0 ||
           strcmp(name, "irq.route") == 0 || strcmp(name, "mmio.map") == 0 ||
           strcmp(name, "dma.buffer") == 0 || strcmp(name, "system.control") == 0 ||
           strcmp(name, "subsystem.register") == 0 || strcmp(name, "svc.class") == 0 ||
           strcmp(name, "console.owner") == 0 || strcmp(name, "spawn.grant") == 0 ||
           strcmp(name, "svc.control") == 0 || strcmp(name, "pci.config") == 0 ||
           strcmp(name, "rtc.efi") == 0 || strcmp(name, "inventory.device") == 0 ||
           strcmp(name, "inventory.storage") == 0 || strcmp(name, "keyring.register") == 0 ||
           strcmp(name, "keyring.admin") == 0 || strcmp(name, "fs.inspect") == 0 ||
           strcmp(name, "acpi.opregion") == 0 || strcmp(name, "apps.install") == 0 ||
           strcmp(name, "sysfs.register") == 0 || strcmp(name, "keymap.set") == 0;
}

static int subsystem_tag_has_valid_char(char c) {
    return ((c >= 'A') && (c <= 'Z')) || ((c >= '0') && (c <= '9')) || c == '+' || c == '_' ||
           c == '-';
}

static int subsystem_tag_valid(const char* tag) {
    size_t len = 0;
    if (!tag || !tag[0]) {
        return 0;
    }
    for (; tag[len] != '\0'; ++len) {
        if (len >= WASMOS_APP_SUBSYSTEM_TAG_LEN || !subsystem_tag_has_valid_char(tag[len])) {
            return 0;
        }
    }
    return len > 0 && len <= WASMOS_APP_SUBSYSTEM_TAG_LEN;
}

static void subsystem_tag_copy(char dst[WASMOS_APP_SUBSYSTEM_TAG_LEN], const char* src) {
    memset(dst, 0, WASMOS_APP_SUBSYSTEM_TAG_LEN);
    if (!src) {
        return;
    }
    for (size_t i = 0; i < WASMOS_APP_SUBSYSTEM_TAG_LEN && src[i] != '\0'; ++i) {
        dst[i] = src[i];
    }
}

typedef struct {
    char name[64];
    uint32_t flags;
} manifest_cap_t;

/* One register window the driver declares it needs. A driver names windows, not
 * ports: `io` is a fixed range it knows statically (legacy/ISA-compat), `bar` is
 * wherever firmware put a BAR of the matched device. Declaration order is the
 * region index the driver addresses at runtime. */
typedef struct {
    uint8_t kind; /* WASMOS_APP_REGION_* */
    uint8_t bar_index;
    uint16_t first;
    uint16_t last;
} manifest_region_t;

/* One [deps] entry. `name` is NUL-terminated here and written without the
 * terminator. */
typedef struct {
    uint8_t strength; /* DEP_* */
    uint8_t kind;     /* DEP_KIND_* */
    char name[WASMOS_APP_DEP_NAME_MAX + 1];
} manifest_dep_t;

/* Parsed form of a linker manifest: the packer's whole input apart from the
 * payload bytes. The capability table grows with the manifest -- a package
 * carries as many capability records as it declares -- and manifest_release()
 * frees it. Every other table has a fixed capacity, and parse_linker_manifest()
 * fails rather than truncating when one overflows. `kind` is the manifest's kind
 * string ("driver", "service", "app" or "library"; main() maps it to a FLAG_*
 * bit and refuses any other). Strings are NUL-terminated here but are written to the package as raw
 * bytes with an explicit length. */
typedef struct {
    char name[64];
    char entry[64];
    char kind[16];
    char subsystem[WASMOS_APP_SUBSYSTEM_TAG_LEN + 1];
    uint8_t native;
    uint8_t storage_bootstrap;
    uint8_t wants_tty;
    uint8_t wants_gui;
    uint32_t stack_pages;
    uint32_t heap_pages;
    manifest_dep_t deps[WASMOS_APP_MAX_DEPS];
    uint32_t dep_count;
    manifest_cap_t* caps; /* cap_count used of cap_capacity, heap-allocated */
    uint32_t cap_count;
    uint32_t cap_capacity;
    manifest_region_t regions[WASMOS_APP_MAX_REGIONS];
    uint32_t region_count;
} linker_manifest_t;

/* Frees what parse_linker_manifest() allocated for *m, which it may have
 * filled only partly; safe on a manifest it zeroed and on one released before. */
static void manifest_release(linker_manifest_t* m) {
    free(m->caps);
    m->caps = NULL;
    m->cap_count = 0;
    m->cap_capacity = 0;
}

/* Appends a zeroed capability entry to m->caps, growing the table by doubling.
 * Returns its index, or -1, after saying why, when the table would outgrow what
 * a header's u32 cap_count, an int index or a size_t byte count can express,
 * or when memory runs out. */
static int manifest_add_cap(linker_manifest_t* m) {
    if (m->cap_count >= (uint32_t)INT_MAX) {
        fprintf(stderr, "more than %d [[capabilities]] entries\n", INT_MAX);
        return -1;
    }
    if (m->cap_count == m->cap_capacity) {
        uint32_t capacity = 8u;
        if (m->cap_capacity != 0u) {
            if (m->cap_capacity > UINT32_MAX / 2u) {
                fprintf(stderr, "[[capabilities]] table too large\n");
                return -1;
            }
            capacity = m->cap_capacity * 2u;
        }
        if ((size_t)capacity > SIZE_MAX / sizeof(manifest_cap_t)) {
            fprintf(stderr, "[[capabilities]] table too large\n");
            return -1;
        }
        manifest_cap_t* grown =
            (manifest_cap_t*)realloc(m->caps, (size_t)capacity * sizeof(*grown));
        if (!grown) {
            fprintf(stderr, "out of memory for the [[capabilities]] table\n");
            return -1;
        }
        m->caps = grown;
        m->cap_capacity = capacity;
    }
    memset(&m->caps[m->cap_count], 0, sizeof(m->caps[0]));
    return (int)m->cap_count++;
}

static int parse_u32_auto(const char* s, uint32_t* out) {
    if (!s || !out || !*s) {
        return -1;
    }
    char* end = NULL;
    unsigned long v = strtoul(s, &end, 0);
    if ((end && *end != '\0') || v > 0xFFFFFFFFUL) {
        return -1;
    }
    *out = (uint32_t)v;
    return 0;
}

static int manifest_parse_bool(const char* s, uint8_t* out) {
    if (!s || !out) {
        return -1;
    }
    if (strcmp(s, "true") == 0) {
        *out = 1;
        return 0;
    }
    if (strcmp(s, "false") == 0) {
        *out = 0;
        return 0;
    }
    return -1;
}

static int parse_u32(const char* s, uint32_t* out) {
    if (!s || !out || !*s) {
        return -1;
    }
    char* end = NULL;
    unsigned long v = strtoul(s, &end, 10);
    if ((end && *end != '\0') || v > 0xFFFFFFFFUL) {
        return -1;
    }
    *out = (uint32_t)v;
    return 0;
}

static char* trim(char* s) {
    while (*s && isspace((unsigned char)*s)) {
        s++;
    }
    char* end = s + strlen(s);
    while (end > s && isspace((unsigned char)end[-1])) {
        end--;
    }
    *end = '\0';
    return s;
}

static void strip_quotes(char* s) {
    size_t n = strlen(s);
    if (n >= 2 && s[0] == '"' && s[n - 1] == '"') {
        memmove(s, s + 1, n - 2);
        s[n - 2] = '\0';
    }
}

/* Parse one [deps] value, a single-line array of double-quoted strings such as
 * ["fs.vfs", "class:block"], appending each entry to out->deps with `strength`.
 * A "class:" prefix makes the entry a class; anything else is a service name.
 * Names use [a-z0-9._-] and must fit their kind's limit (WASMOS_APP_DEP_NAME_MAX /
 * WASMOS_APP_DEP_CLASS_MAX). Returns 0, or -1 with a message on stderr for a malformed
 * array, an invalid or duplicate entry, or more than WASMOS_APP_MAX_DEPS entries in total. */
static int parse_dep_list(const char* path, const char* val, uint8_t strength,
                          linker_manifest_t* out) {
    const char* p = val;
    while (isspace((unsigned char)*p)) {
        p++;
    }
    if (*p != '[') {
        fprintf(stderr, "%s: [deps] value must be an array of strings\n", path);
        return -1;
    }
    p++;
    for (;;) {
        while (isspace((unsigned char)*p) || *p == ',') {
            p++;
        }
        if (*p == ']') {
            p++;
            break;
        }
        if (*p != '"') {
            fprintf(stderr, "%s: [deps] entries must be double-quoted strings\n", path);
            return -1;
        }
        const char* start = ++p;
        while (*p && *p != '"') {
            p++;
        }
        if (*p != '"') {
            fprintf(stderr, "%s: unterminated [deps] entry\n", path);
            return -1;
        }
        size_t len = (size_t)(p - start);
        p++;
        uint8_t kind = WASMOS_APP_DEP_KIND_NAME;
        size_t max_len = WASMOS_APP_DEP_NAME_MAX;
        if (len > 6 && strncmp(start, "class:", 6) == 0) {
            kind = WASMOS_APP_DEP_KIND_CLASS;
            max_len = WASMOS_APP_DEP_CLASS_MAX;
            start += 6;
            len -= 6;
        }
        if (len == 0 || len > max_len) {
            fprintf(stderr,
                    "%s: [deps] entry '%.*s' is empty or longer than %zu\n",
                    path,
                    (int)len,
                    start,
                    max_len);
            return -1;
        }
        for (size_t i = 0; i < len; ++i) {
            char c = start[i];
            if (!((c >= 'a' && c <= 'z') || (c >= '0' && c <= '9') || c == '.' || c == '_' ||
                  c == '-')) {
                fprintf(stderr,
                        "%s: [deps] entry '%.*s' has a character outside [a-z0-9._-]\n",
                        path,
                        (int)len,
                        start);
                return -1;
            }
        }
        for (uint32_t i = 0; i < out->dep_count; ++i) {
            const manifest_dep_t* d = &out->deps[i];
            if (d->strength == strength && d->kind == kind && strlen(d->name) == len &&
                memcmp(d->name, start, len) == 0) {
                fprintf(stderr, "%s: duplicate [deps] entry '%.*s'\n", path, (int)len, start);
                return -1;
            }
        }
        if (out->dep_count >= WASMOS_APP_MAX_DEPS) {
            fprintf(stderr, "%s: more than %u [deps] entries\n", path, WASMOS_APP_MAX_DEPS);
            return -1;
        }
        manifest_dep_t* d = &out->deps[out->dep_count++];
        d->strength = strength;
        d->kind = kind;
        memcpy(d->name, start, len);
        d->name[len] = '\0';
    }
    while (isspace((unsigned char)*p)) {
        p++;
    }
    if (*p != '\0') {
        fprintf(stderr, "%s: trailing text after a [deps] array\n", path);
        return -1;
    }
    return 0;
}

/* Read a TOML-ish linker manifest into *out. The accepted grammar is a small
 * subset: '#' starts a comment to end of line, blank lines are skipped, section
 * headers are [package], [resources], [deps], [link] and the repeatable
 * [[capabilities]] and [[regions]], and everything else must be a key = value
 * line whose value may be double-quoted. Keys outside a known section, and
 * unknown keys inside one, are ignored silently. [deps] takes needs, wants and
 * provides, each a single-line array (parse_dep_list); an unknown key there is
 * an error, since a misspelt dependency would otherwise vanish. The [ipc] table
 * of .wap v9 and earlier is refused with a pointer to [deps]. [link] is recognized and wholly
 * ignored: it holds link-time memory sizes the toolchain driver reads, and
 * recognizing it keeps its keys from being read as keys of the section above.
 *
 * Defaults applied before parsing: kind "app" and no dependencies. Each
 * [[regions]] block starts as an I/O region with an empty
 * range. A missing
 * subsystem is filled in from the native flag as "NATIVE" or "WASM".
 *
 * Returns 0 on success, -1 on any failure: unreadable file, a malformed numeric
 * or boolean value, an unknown region kind, a table exceeding its capacity
 * (WASMOS_APP_MAX_REGIONS regions, WASMOS_APP_MAX_DEPS dependencies), no memory
 * for the capability table, an invalid [deps] entry, an [ipc] table, a missing
 * name or entry, or an invalid subsystem tag. *out is fully overwritten either
 * way and holds partial data on failure; the caller releases it with
 * manifest_release() in both cases. */
static int parse_linker_manifest(const char* path, linker_manifest_t* out) {
    if (!path || !out) {
        return -1;
    }
    memset(out, 0, sizeof(*out));
    strcpy(out->kind, "app");
    FILE* f = fopen(path, "rb");
    if (!f) {
        return -1;
    }
    enum {
        SEC_NONE,
        SEC_PACKAGE,
        SEC_RESOURCES,
        SEC_DEPS,
        SEC_LINK,
        SEC_CAP,
        SEC_REGION,
        SEC_APP
    } sec = SEC_NONE;
    int region_idx = -1;
    int cap_idx = -1;
    char line[512];
    while (fgets(line, sizeof(line), f)) {
        char* s = trim(line);
        if (*s == '\0' || *s == '#') {
            continue;
        }
        char* hash = strchr(s, '#');
        if (hash) {
            *hash = '\0';
            s = trim(s);
            if (*s == '\0') {
                continue;
            }
        }
        if (strcmp(s, "[package]") == 0) {
            sec = SEC_PACKAGE;
            continue;
        }
        if (strcmp(s, "[resources]") == 0) {
            sec = SEC_RESOURCES;
            continue;
        }
        if (strcmp(s, "[deps]") == 0) {
            sec = SEC_DEPS;
            continue;
        }
        if (strcmp(s, "[ipc]") == 0) {
            fprintf(stderr,
                    "%s: the [ipc] table (required_endpoint_name) was removed in .wap v10; "
                    "declare peers in [deps] instead\n",
                    path);
            fclose(f);
            return -1;
        }
        /* [link] carries link-time memory sizes for the toolchain driver
         * (wasmos-clang) and nothing the container needs.  It is recognized so
         * that its keys are dropped here rather than read as keys of whichever
         * section preceded it. */
        if (strcmp(s, "[link]") == 0) {
            sec = SEC_LINK;
            continue;
        }
        /* The app tables ([app], [[app.document]], [[app.launcher]]) are the
         * app manifest, read by wap_assets_build (make_wasmos_app_manifest.c);
         * their keys are skipped here. */
        if (strcmp(s, "[app]") == 0 || strncmp(s, "[app.", 5) == 0 ||
            strncmp(s, "[[app.", 6) == 0) {
            sec = SEC_APP;
            continue;
        }
        if (strcmp(s, "[[capabilities]]") == 0) {
            sec = SEC_CAP;
            cap_idx = manifest_add_cap(out);
            if (cap_idx < 0) {
                fclose(f);
                return -1;
            }
            continue;
        }
        if (strcmp(s, "[[regions]]") == 0) {
            sec = SEC_REGION;
            if (out->region_count >= WASMOS_APP_MAX_REGIONS) {
                fclose(f);
                return -1;
            }
            region_idx = (int)out->region_count++;
            out->regions[region_idx].kind = WASMOS_APP_REGION_IO;
            out->regions[region_idx].bar_index = 0;
            out->regions[region_idx].first = 0;
            out->regions[region_idx].last = 0;
            continue;
        }
        if (sec == SEC_APP) {
            continue;
        }
        char* eq = strchr(s, '=');
        if (!eq) {
            continue;
        }
        *eq = '\0';
        char* key = trim(s);
        char* val = trim(eq + 1);
        if (sec == SEC_DEPS) {
            uint8_t strength = 0;
            if (strcmp(key, "needs") == 0) {
                strength = WASMOS_APP_DEP_NEEDS;
            } else if (strcmp(key, "wants") == 0) {
                strength = WASMOS_APP_DEP_WANTS;
            } else if (strcmp(key, "provides") == 0) {
                strength = WASMOS_APP_DEP_PROVIDES;
            } else {
                fprintf(stderr, "%s: unknown [deps] key '%s'\n", path, key);
                fclose(f);
                return -1;
            }
            if (parse_dep_list(path, val, strength, out) != 0) {
                fclose(f);
                return -1;
            }
            continue;
        }
        strip_quotes(val);

        if (sec == SEC_PACKAGE) {
            if (strcmp(key, "name") == 0) {
                snprintf(out->name, sizeof(out->name), "%s", val);
            } else if (strcmp(key, "entry") == 0) {
                snprintf(out->entry, sizeof(out->entry), "%s", val);
            } else if (strcmp(key, "kind") == 0) {
                snprintf(out->kind, sizeof(out->kind), "%s", val);
            } else if (strcmp(key, "subsystem") == 0) {
                snprintf(out->subsystem, sizeof(out->subsystem), "%s", val);
            } else if (strcmp(key, "native") == 0) {
                if (manifest_parse_bool(val, &out->native) != 0) {
                    fclose(f);
                    return -1;
                }
            } else if (strcmp(key, "storage_bootstrap") == 0) {
                if (manifest_parse_bool(val, &out->storage_bootstrap) != 0) {
                    fclose(f);
                    return -1;
                }
            } else if (strcmp(key, "wants_tty") == 0) {
                if (manifest_parse_bool(val, &out->wants_tty) != 0) {
                    fclose(f);
                    return -1;
                }
            } else if (strcmp(key, "wants_gui") == 0) {
                if (manifest_parse_bool(val, &out->wants_gui) != 0) {
                    fclose(f);
                    return -1;
                }
            }
        } else if (sec == SEC_REGION) {
            if (region_idx < 0) {
                continue;
            }
            if (strcmp(key, "kind") == 0) {
                if (strcmp(val, "io") == 0) {
                    out->regions[region_idx].kind = WASMOS_APP_REGION_IO;
                } else if (strcmp(val, "bar") == 0) {
                    out->regions[region_idx].kind = WASMOS_APP_REGION_BAR;
                } else {
                    fclose(f);
                    return -1;
                }
            } else if (strcmp(key, "index") == 0) {
                uint32_t v = 0;
                if (parse_u32_auto(val, &v) != 0 || v >= 6u) {
                    fclose(f);
                    return -1;
                }
                out->regions[region_idx].bar_index = (uint8_t)v;
            } else if (strcmp(key, "first") == 0) {
                uint32_t v = 0;
                if (parse_u32_auto(val, &v) != 0 || v > 0xFFFFu) {
                    fclose(f);
                    return -1;
                }
                out->regions[region_idx].first = (uint16_t)v;
            } else if (strcmp(key, "last") == 0) {
                uint32_t v = 0;
                if (parse_u32_auto(val, &v) != 0 || v > 0xFFFFu) {
                    fclose(f);
                    return -1;
                }
                out->regions[region_idx].last = (uint16_t)v;
            }
        } else if (sec == SEC_RESOURCES) {
            if (strcmp(key, "stack_pages") == 0) {
                if (parse_u32_auto(val, &out->stack_pages) != 0) {
                    fclose(f);
                    return -1;
                }
            } else if (strcmp(key, "heap_pages") == 0) {
                if (parse_u32_auto(val, &out->heap_pages) != 0) {
                    fclose(f);
                    return -1;
                }
            }
        } else if (sec == SEC_CAP && cap_idx >= 0) {
            if (strcmp(key, "name") == 0) {
                snprintf(out->caps[cap_idx].name, sizeof(out->caps[cap_idx].name), "%s", val);
            } else if (strcmp(key, "flags") == 0) {
                if (parse_u32_auto(val, &out->caps[cap_idx].flags) != 0) {
                    fclose(f);
                    return -1;
                }
            }
        }
    }
    fclose(f);
    /* A library has no entry; every other kind names one. */
    if (out->name[0] == '\0' || (out->entry[0] == '\0') != (strcmp(out->kind, "library") == 0)) {
        return -1;
    }
    if (out->subsystem[0] == '\0') {
        snprintf(out->subsystem, sizeof(out->subsystem), "%s", out->native ? "NATIVE" : "WASM");
    }
    if (!subsystem_tag_valid(out->subsystem)) {
        return -1;
    }
    return 0;
}

/* State of the --check-deps walk: one unit per manifest, and per unit the DFS
 * colour (0 unvisited, 1 on the current path, 2 finished). */
typedef struct {
    const char* path;
    linker_manifest_t manifest;
    uint8_t colour;
} dep_unit_t;

static int dep_provides(const linker_manifest_t* m, const manifest_dep_t* need) {
    for (uint32_t i = 0; i < m->dep_count; ++i) {
        const manifest_dep_t* d = &m->deps[i];
        if (d->strength == WASMOS_APP_DEP_PROVIDES && d->kind == need->kind &&
            strcmp(d->name, need->name) == 0) {
            return 1;
        }
    }
    return 0;
}

/* Depth-first walk over NEEDS edges from units[u]. path[] holds the units on
 * the current path (depth entries). Returns 1 after printing the first cycle
 * found, 0 when none is reachable from u. */
static int dep_walk(dep_unit_t* units, size_t count, size_t u, size_t* path, size_t depth) {
    units[u].colour = 1;
    path[depth] = u;
    const linker_manifest_t* m = &units[u].manifest;
    for (uint32_t i = 0; i < m->dep_count; ++i) {
        const manifest_dep_t* need = &m->deps[i];
        if (need->strength != WASMOS_APP_DEP_NEEDS) {
            continue;
        }
        for (size_t v = 0; v < count; ++v) {
            if (v == u || !dep_provides(&units[v].manifest, need)) {
                continue;
            }
            if (units[v].colour == 1) {
                fprintf(stderr, "dependency cycle over [deps] needs:");
                size_t start = 0;
                while (path[start] != v) {
                    start++;
                }
                for (size_t k = start; k <= depth; ++k) {
                    fprintf(stderr, " %s ->", units[path[k]].manifest.name);
                }
                fprintf(stderr,
                        " %s (closed by '%s%s' in %s)\n",
                        units[v].manifest.name,
                        need->kind == WASMOS_APP_DEP_KIND_CLASS ? "class:" : "",
                        need->name,
                        units[u].path);
                return 1;
            }
            if (units[v].colour == 0 && dep_walk(units, count, v, path, depth + 1)) {
                return 1;
            }
        }
    }
    units[u].colour = 2;
    return 0;
}

/* --check-deps: parse every manifest with the packer's own rules and fail when
 * the NEEDS edges form a cycle. An edge runs from a unit to every OTHER unit
 * that provides the needed name or class, so a unit that both provides and
 * needs a class (a partition driver over disks) has no self-edge, and a class
 * need is conservatively an edge to each provider. WANTS never forms an edge:
 * a soft dependency may be circular. A NEEDS entry no manifest provides is
 * reported as a note and does not fail the check, since a provider may live
 * out of tree. Returns 0, or 1 on a parse failure or a cycle. */
static int check_deps(int count, char** paths) {
    if (count <= 0) {
        fprintf(stderr, "--check-deps needs at least one manifest\n");
        return 1;
    }
    dep_unit_t* units = (dep_unit_t*)calloc((size_t)count, sizeof(dep_unit_t));
    size_t* path = (size_t*)calloc((size_t)count + 1u, sizeof(size_t));
    if (!units || !path) {
        free(units);
        free(path);
        return 1;
    }
    int rc = 0;
    for (int i = 0; i < count; ++i) {
        units[i].path = paths[i];
        if (parse_linker_manifest(paths[i], &units[i].manifest) != 0) {
            fprintf(stderr, "failed to parse linker manifest: %s\n", paths[i]);
            rc = 1;
        }
    }
    for (int i = 0; rc == 0 && i < count; ++i) {
        const linker_manifest_t* m = &units[i].manifest;
        for (uint32_t d = 0; d < m->dep_count; ++d) {
            if (m->deps[d].strength != WASMOS_APP_DEP_NEEDS) {
                continue;
            }
            int found = 0;
            for (int j = 0; j < count && !found; ++j) {
                found = j != i && dep_provides(&units[j].manifest, &m->deps[d]);
            }
            if (!found) {
                fprintf(stderr,
                        "note: %s needs '%s%s', which no checked manifest provides\n",
                        m->name,
                        m->deps[d].kind == WASMOS_APP_DEP_KIND_CLASS ? "class:" : "",
                        m->deps[d].name);
            }
        }
    }
    for (int i = 0; rc == 0 && i < count; ++i) {
        if (units[i].colour == 0 && dep_walk(units, (size_t)count, (size_t)i, path, 0)) {
            rc = 1;
        }
    }
    for (int i = 0; i < count; ++i) {
        manifest_release(&units[i].manifest);
    }
    free(path);
    free(units);
    return rc;
}

/* Read what warp_aot wrote next to a .warpbin, `<path>.abi`: the host-call
 * table tag, one non-zero 32-bit value, then optionally the CPU features the
 * code requires (WASMOS_APP_CPU_*), a 32-bit value that is 0 for the baseline
 * -- both in C syntax, "0x..." as warp_aot writes them, separated by white
 * space. A sidecar with the tag alone is an older warp_aot's, whose code is
 * the baseline. Both are the compiler's, never this packer's: a .warpbin
 * compiled by another tree's warp_aot keeps the table and features it was
 * compiled for. Returns 0, or -1 after a message when the sidecar is missing
 * or does not hold such values. */
static int read_abi_sidecar(const char* path, uint32_t* out, uint32_t* cpu_features) {
    char sidecar[1024];
    if (snprintf(sidecar, sizeof(sidecar), "%s.abi", path) >= (int)sizeof(sidecar)) {
        fprintf(stderr, "--compiled path too long: %s\n", path);
        return -1;
    }
    FILE* f = fopen(sidecar, "r");
    if (!f) {
        fprintf(
            stderr, "%s: no host-call table tag (warp_aot writes it beside the binary)\n", sidecar);
        return -1;
    }
    char text[64] = {0};
    size_t n = fread(text, 1, sizeof(text) - 1, f);
    fclose(f);
    text[n] = '\0';
    char* end = NULL;
    unsigned long v = strtoul(text, &end, 0);
    while (end && (*end == '\n' || *end == '\r' || *end == ' ')) {
        ++end;
    }
    if (n == 0 || !end || end == text || v == 0ul || v > 0xFFFFFFFFul) {
        fprintf(stderr, "%s: not a non-zero 32-bit host-call table tag\n", sidecar);
        return -1;
    }
    unsigned long features = 0ul;
    if (*end != '\0') {
        char* at = end;
        features = strtoul(at, &end, 0);
        while (end && (*end == '\n' || *end == '\r' || *end == ' ')) {
            ++end;
        }
        if (!end || end == at || *end != '\0' || features > 0xFFFFFFFFul) {
            fprintf(
                stderr, "%s: not a host-call table tag and a 32-bit CPU feature set\n", sidecar);
            return -1;
        }
    }
    *out = (uint32_t)v;
    *cpu_features = (uint32_t)features;
    return 0;
}

/* Load one `--compiled <arch>=<path>` or `--native <arch>=<path>` argument:
 * `arch` is x86_64 or aarch64, `kind` the record's WASMOS_APP_COMPILED_KIND_*.
 * An AOT binary's ABI tag and required CPU features come from its .abi
 * sidecar; a native payload is validated as the kernel validates it
 * (native_lib_parse) and tagged WASMOS_NLIB_ABI_VERSION, with no CPU
 * features. Fills *rec and hands the bytes to *data (malloc'd,
 * the caller frees). Returns 0, or -1 after a message for an unknown
 * architecture, an unreadable or empty file, a file over 4 GiB, or a native
 * payload the kernel would refuse. */
static int load_compiled(const char* arg, uint16_t kind, wasmos_app_compiled_record_t* rec,
                         uint8_t** data) {
    const char* flag = kind == WASMOS_APP_COMPILED_KIND_NATIVE ? "--native" : "--compiled";
    const char* eq = strchr(arg, '=');
    if (!eq) {
        fprintf(stderr, "%s wants <arch>=<path>: %s\n", flag, arg);
        return -1;
    }
    size_t arch_len = (size_t)(eq - arg);
    if (arch_len == 6 && strncmp(arg, "x86_64", 6) == 0) {
        rec->machine = EM_X86_64;
    } else if (arch_len == 7 && strncmp(arg, "aarch64", 7) == 0) {
        rec->machine = EM_AARCH64;
    } else {
        fprintf(stderr, "%s: unknown architecture in %s\n", flag, arg);
        return -1;
    }
    rec->kind = kind;
    const char* path = eq + 1;
    uint32_t hostcall_abi = WASMOS_NLIB_ABI_VERSION;
    uint32_t cpu_features = 0u;
    if (kind == WASMOS_APP_COMPILED_KIND_AOT &&
        read_abi_sidecar(path, &hostcall_abi, &cpu_features) != 0) {
        return -1;
    }
    rec->hostcall_abi = hostcall_abi;
    rec->cpu_features = cpu_features;
    FILE* cf = fopen(path, "rb");
    if (!cf) {
        perror(path);
        return -1;
    }
    long csz = -1;
    if (fseek(cf, 0, SEEK_END) == 0) {
        csz = ftell(cf);
    }
    if (csz <= 0 || (unsigned long)csz > 0xFFFFFFFFul || fseek(cf, 0, SEEK_SET) != 0) {
        fprintf(stderr, "compiled file is empty or unreadable: %s\n", path);
        fclose(cf);
        return -1;
    }
    *data = (uint8_t*)malloc((size_t)csz);
    if (!*data || fread(*data, 1, (size_t)csz, cf) != (size_t)csz) {
        perror(path);
        free(*data);
        *data = NULL;
        fclose(cf);
        return -1;
    }
    fclose(cf);
    rec->size = (uint32_t)csz;
    native_lib_image_t image;
    if (kind == WASMOS_APP_COMPILED_KIND_NATIVE &&
        native_lib_parse(*data, rec->size, rec->machine, &image) != 0) {
        fprintf(stderr,
                "%s: not a native payload the kernel loads: an ELF64 shared object of the "
                "architecture, linked at 0, with no undefined symbol, only relative "
                "relocations, a SysV hash table and no writable executable segment "
                "(wasmos_native_lib.h)\n",
                path);
        free(*data);
        *data = NULL;
        return -1;
    }
    return 0;
}

static void free_compiled(uint8_t** data, uint32_t count) {
    for (uint32_t i = 0; i < count; ++i) {
        free(data[i]);
    }
}

/* Read a signing seed: SEED_LEN bytes written as hex, whitespace ignored. */
static int read_seed(const char* path, uint8_t seed[SEED_LEN]) {
    FILE* f = fopen(path, "r");
    if (!f) {
        perror(path);
        return -1;
    }
    uint32_t n = 0;
    int hi = -1;
    int c;
    while ((c = fgetc(f)) != EOF) {
        if (isspace(c)) {
            continue;
        }
        int v = isdigit(c) ? c - '0' : (isxdigit(c) ? (tolower(c) - 'a' + 10) : -1);
        if (v < 0 || n >= SEED_LEN) {
            fclose(f);
            fprintf(stderr, "%s: not a %u-byte hex seed\n", path, SEED_LEN);
            return -1;
        }
        if (hi < 0) {
            hi = v;
        } else {
            seed[n++] = (uint8_t)((hi << 4) | v);
            hi = -1;
        }
    }
    fclose(f);
    if (n != SEED_LEN || hi >= 0) {
        fprintf(stderr, "%s: not a %u-byte hex seed\n", path, SEED_LEN);
        return -1;
    }
    return 0;
}

/* The Ed25519 key pair a seed file names. The seed is wiped once used. */
static int load_key_pair(const char* seed_path, uint8_t secret[64], uint8_t pub[PUBKEY_LEN]) {
    uint8_t seed[SEED_LEN];
    if (read_seed(seed_path, seed) != 0) {
        return -1;
    }
    crypto_ed25519_key_pair(secret, pub, seed); /* wipes seed */
    return 0;
}

/* DER SubjectPublicKeyInfo of an Ed25519 key (RFC 8410): this fixed prefix, then
 * the 32-byte key. */
static const uint8_t ED25519_SPKI_PREFIX[12] = {
    0x30, 0x2a, 0x30, 0x05, 0x06, 0x03, 0x2b, 0x65, 0x70, 0x03, 0x21, 0x00};

static void ed25519_spki(const uint8_t pub[PUBKEY_LEN], uint8_t der[44]) {
    memcpy(der, ED25519_SPKI_PREFIX, sizeof(ED25519_SPKI_PREFIX));
    memcpy(der + sizeof(ED25519_SPKI_PREFIX), pub, PUBKEY_LEN);
}

/* A key's id: the first WASMOS_APP_SIG_KEY_ID_LEN bytes of BLAKE2b-256 over its DER
 * SubjectPublicKeyInfo, the form the keyring reads it in from PEM. */
static void der_key_id(const uint8_t* der, uint32_t len, uint8_t id[WASMOS_APP_SIG_KEY_ID_LEN]) {
    uint8_t hash[32];
    crypto_blake2b(hash, sizeof(hash), der, len);
    memcpy(id, hash, WASMOS_APP_SIG_KEY_ID_LEN);
}

static void ed25519_key_id(const uint8_t pub[PUBKEY_LEN], uint8_t id[WASMOS_APP_SIG_KEY_ID_LEN]) {
    uint8_t der[44];
    ed25519_spki(pub, der);
    der_key_id(der, sizeof(der), id);
}

/* The head of a signature record, little-endian like every .wap field the kernel
 * reads: u16 algorithm, u16 signature length. The key id follows it. */
static void put_sig_head(uint8_t* record, uint16_t alg, uint16_t sig_len) {
    record[0] = (uint8_t)(alg & 0xFFu);
    record[1] = (uint8_t)(alg >> 8);
    record[2] = (uint8_t)(sig_len & 0xFFu);
    record[3] = (uint8_t)(sig_len >> 8);
}

/* Sign the package just written at `path`, whose header already says
 * signature_size = SIG_RECORD_ED25519_LEN: sign every byte of the file and
 * append the record (algorithm, length, key id, signature). */
static int sign_package(const char* path, const char* seed_path) {
    uint8_t secret[64];
    uint8_t pub[PUBKEY_LEN];
    if (load_key_pair(seed_path, secret, pub) != 0) {
        return -1;
    }
    FILE* f = fopen(path, "rb");
    if (!f || fseek(f, 0, SEEK_END) != 0) {
        perror(path);
        if (f) {
            fclose(f);
        }
        return -1;
    }
    long size = ftell(f);
    uint8_t* data = size > 0 ? (uint8_t*)malloc((size_t)size) : NULL;
    int ok = data && fseek(f, 0, SEEK_SET) == 0 && fread(data, 1, (size_t)size, f) == (size_t)size;
    fclose(f);
    if (!ok) {
        free(data);
        fprintf(stderr, "%s: cannot read back for signing\n", path);
        return -1;
    }
    uint8_t record[SIG_RECORD_ED25519_LEN];
    put_sig_head(record, WASMOS_APP_SIG_ALG_ED25519, SIGNATURE_LEN);
    ed25519_key_id(pub, record + 4);
    crypto_ed25519_sign(record + WASMOS_APP_SIG_HEAD_LEN, secret, data, (size_t)size);
    crypto_wipe(secret, sizeof(secret));
    free(data);
    f = fopen(path, "ab");
    ok = f && fwrite(record, 1, sizeof(record), f) == sizeof(record);
    if (f) {
        ok &= fclose(f) == 0;
    }
    if (!ok) {
        fprintf(stderr, "%s: cannot append the signature\n", path);
        return -1;
    }
    return 0;
}

static void emit_c_array(FILE* f, const char* name, const uint8_t* bytes, uint32_t len) {
    fprintf(f, "const uint8_t %s[%u] = {", name, len);
    for (uint32_t i = 0; i < len; ++i) {
        fprintf(f, "%s0x%02x", i ? ", " : "", bytes[i]);
    }
    fprintf(f, "};\n");
}

/* Write the public key of the build's system seed as the C
 * definitions the kernel compiles in (src/kernel/wasmos_app.c, wasmos_app_trust):
 * the one key whose signature lets a manifest grant itself privilege. Every other
 * key reaches the kernel through the keyring (--pubkey-pem). */
static int emit_pubkey_c(const char* seed_path, const char* out_path) {
    uint8_t secret[64];
    uint8_t pub[PUBKEY_LEN];
    if (load_key_pair(seed_path, secret, pub) != 0) {
        return 1;
    }
    crypto_wipe(secret, sizeof(secret));
    FILE* f = fopen(out_path, "w");
    if (!f) {
        perror(out_path);
        return 1;
    }
    fprintf(f,
            "/* GENERATED by make_wasmos_app --pubkey-c from the build's system signing\n"
            " * seed: the Ed25519 key a package signature is checked against; the kernel\n"
            " * derives its key id (src/kernel/wasmos_app.c, wasmos_app_system_key_id). */\n"
            "#include <stdint.h>\n\n");
    emit_c_array(f, "wasmos_image_signing_pubkey", pub, PUBKEY_LEN);
    return fclose(f) == 0 ? 0 : 1;
}

/* Write the public key of a seed as a PEM "PUBLIC KEY" (DER SubjectPublicKeyInfo,
 * RFC 8410), the form the keyring reads from /wasmos/system/keys. */
static int emit_pubkey_pem(const char* seed_path, const char* out_path) {
    static const char b64[] = "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789+/";
    uint8_t secret[64];
    uint8_t pub[PUBKEY_LEN];
    uint8_t der[44];
    if (load_key_pair(seed_path, secret, pub) != 0) {
        return 1;
    }
    crypto_wipe(secret, sizeof(secret));
    ed25519_spki(pub, der);
    FILE* f = fopen(out_path, "w");
    if (!f) {
        perror(out_path);
        return 1;
    }
    fprintf(f, "-----BEGIN PUBLIC KEY-----\n");
    for (uint32_t i = 0; i < sizeof(der); i += 3) {
        uint32_t n = (uint32_t)der[i] << 16;
        uint32_t left = (uint32_t)sizeof(der) - i;
        if (left > 1) {
            n |= (uint32_t)der[i + 1] << 8;
        }
        if (left > 2) {
            n |= der[i + 2];
        }
        fputc(b64[(n >> 18) & 63], f);
        fputc(b64[(n >> 12) & 63], f);
        fputc(left > 1 ? b64[(n >> 6) & 63] : '=', f);
        fputc(left > 2 ? b64[n & 63] : '=', f);
    }
    fprintf(f, "\n-----END PUBLIC KEY-----\n");
    return fclose(f) == 0 ? 0 : 1;
}

/* The --manifest form's options, as main() read them from the command line. */
typedef struct {
    const char* manifest_path;
    const char* in_path;
    const char* out_path;
    const char* const* compiled_arg;
    const uint16_t* compiled_kind;
    uint32_t compiled_count;
    const char* sign_seed_path;
    const char* sign_rsa_path;
    uint32_t hostcall_abi;
    uint32_t native_abi;
} pack_options_t;

/* Writes the package the manifest `lm` describes, from the options `o` (the
 * --manifest form of main()). Returns 0, or 1 on the failures main() lists. */
static int pack_manifest(const linker_manifest_t* lm, const pack_options_t* o) {
    const char* manifest_path = o->manifest_path;
    const char* in_path = o->in_path;
    const char* out_path = o->out_path;
    const char* const* compiled_arg = o->compiled_arg;
    const uint16_t* compiled_kind = o->compiled_kind;
    const uint32_t compiled_count = o->compiled_count;
    const char* sign_seed_path = o->sign_seed_path;
    const char* sign_rsa_path = o->sign_rsa_path;
    const uint32_t hostcall_abi = o->hostcall_abi;
    const uint32_t native_abi = o->native_abi;
    uint32_t flags = 0;
    if (strcmp(lm->kind, "driver") == 0)
        flags |= WASMOS_APP_FLAG_DRIVER;
    else if (strcmp(lm->kind, "service") == 0)
        flags |= WASMOS_APP_FLAG_SERVICE;
    else if (strcmp(lm->kind, "app") == 0)
        flags |= WASMOS_APP_FLAG_APP;
    else if (strcmp(lm->kind, "library") == 0)
        flags |= WASMOS_APP_FLAG_LIBRARY;
    else {
        fprintf(stderr,
                "%s: unknown package kind \"%s\" (driver, service, app or library)\n",
                manifest_path,
                lm->kind);
        return 1;
    }
    if ((flags & WASMOS_APP_FLAG_LIBRARY) != 0u &&
        (lm->native || lm->storage_bootstrap || lm->wants_tty || lm->wants_gui ||
         lm->cap_count != 0u || lm->region_count != 0u)) {
        fprintf(stderr,
                "%s: a library requests nothing of a spawner: no capabilities, regions, "
                "native, storage_bootstrap, wants_tty or wants_gui "
                "(docs/architecture/41-dynamic-libraries.md)\n",
                manifest_path);
        return 1;
    }
    if (lm->native)
        flags |= WASMOS_APP_FLAG_NATIVE;
    if (native_abi != 0u && !lm->native) {
        fprintf(stderr,
                "%s: --native-abi tags a native payload; the package is not native\n",
                manifest_path);
        return 1;
    }
    if (lm->storage_bootstrap)
        flags |= WASMOS_APP_FLAG_STORAGE_BOOTSTRAP;
    if (lm->wants_tty)
        flags |= WASMOS_APP_FLAG_WANTS_TTY;
    if (lm->wants_gui)
        flags |= WASMOS_APP_FLAG_WANTS_GUI;

    const uint32_t cap_count = lm->cap_count;
    for (uint32_t i = 0; i < cap_count; ++i) {
        if (!capability_name_supported(lm->caps[i].name)) {
            fprintf(stderr, "unknown capability '%s'\n", lm->caps[i].name);
            return 1;
        }
    }

    FILE* in = fopen(in_path, "rb");
    if (!in) {
        perror("open input");
        return 1;
    }
    if (fseek(in, 0, SEEK_END) != 0) {
        perror("seek input");
        fclose(in);
        return 1;
    }
    long in_size = ftell(in);
    if (in_size < 0) {
        perror("size input");
        fclose(in);
        return 1;
    }
    if (fseek(in, 0, SEEK_SET) != 0) {
        perror("rewind input");
        fclose(in);
        return 1;
    }
    uint8_t* wasm = (uint8_t*)malloc((size_t)in_size);
    if (!wasm) {
        fclose(in);
        return 1;
    }
    if (fread(wasm, 1, (size_t)in_size, in) != (size_t)in_size) {
        perror("read input");
        fclose(in);
        free(wasm);
        return 1;
    }
    fclose(in);

    /* The WARP AOT binaries and a library's native payloads, one of each
     * kind per architecture. */
    uint8_t* compiled_data[WASMOS_APP_MAX_COMPILED] = {0};
    wasmos_app_compiled_record_t compiled_rec[WASMOS_APP_MAX_COMPILED];
    for (uint32_t i = 0; i < compiled_count; ++i) {
        if (load_compiled(compiled_arg[i], compiled_kind[i], &compiled_rec[i], &compiled_data[i]) !=
            0) {
            free_compiled(compiled_data, compiled_count);
            free(wasm);
            return 1;
        }
        if (compiled_kind[i] == WASMOS_APP_COMPILED_KIND_NATIVE &&
            (flags & WASMOS_APP_FLAG_LIBRARY) == 0u) {
            fprintf(stderr,
                    "--native: only a library package carries a native payload "
                    "(docs/architecture/41-dynamic-libraries.md): %s\n",
                    compiled_arg[i]);
            free_compiled(compiled_data, compiled_count);
            free(wasm);
            return 1;
        }
        if (hostcall_abi != 0u && compiled_kind[i] == WASMOS_APP_COMPILED_KIND_AOT) {
            compiled_rec[i].hostcall_abi = hostcall_abi;
        }
        for (uint32_t j = 0; j < i; ++j) {
            if (compiled_rec[j].machine == compiled_rec[i].machine &&
                compiled_rec[j].kind == compiled_rec[i].kind) {
                fprintf(
                    stderr, "two binaries of one kind for one architecture: %s\n", compiled_arg[i]);
                free_compiled(compiled_data, compiled_count);
                free(wasm);
                return 1;
            }
        }
    }

    wap_assets_t assets;
    if (wap_assets_build(manifest_path, &assets) != 0) {
        free_compiled(compiled_data, compiled_count);
        free(wasm);
        return 1;
    }

    FILE* outf = fopen(out_path, "wb");
    if (!outf) {
        perror("open output");
        wap_assets_free(&assets);
        free_compiled(compiled_data, compiled_count);
        free(wasm);
        return 1;
    }

    /* Zero-initialised so a header field added later cannot reach the package
     * as stack garbage on a path that forgets to assign it. */
    wasmos_app_header_t hdr = {0};
    memcpy(hdr.magic, WASMOS_APP_MAGIC, 8);
    hdr.version = WASMOS_APP_VERSION;
    hdr.header_size = sizeof(hdr);
    hdr.flags = flags;
    hdr.name_len = (uint32_t)strlen(lm->name);
    hdr.entry_len = (uint32_t)strlen(lm->entry);
    hdr.wasm_size = (uint32_t)in_size;
    hdr.dep_count = lm->dep_count;
    hdr.cap_count = cap_count;
    hdr.mem_hint_count = 2;
    hdr.compiled_count = compiled_count;
    subsystem_tag_copy(hdr.subsystem_tag, lm->subsystem);
    hdr.region_count = lm->region_count;
    hdr.asset_count = assets.count;
    hdr.asset_size = assets.size;
    hdr.native_abi = native_abi;
    if (assets.count != 0u) {
        /* Where the mem hints end: every section before the asset table. */
        uint32_t at = (uint32_t)sizeof(hdr) + hdr.name_len + hdr.entry_len;
        for (uint32_t i = 0; i < lm->dep_count; ++i) {
            at += (uint32_t)sizeof(wasmos_app_dep_record_t) + (uint32_t)strlen(lm->deps[i].name);
        }
        for (uint32_t i = 0; i < cap_count; ++i) {
            at += (uint32_t)sizeof(wasmos_cap_request_t) + (uint32_t)strlen(lm->caps[i].name);
        }
        at += lm->region_count * (uint32_t)sizeof(wasmos_app_region_t);
        at += hdr.mem_hint_count * (uint32_t)sizeof(wasmos_mem_hint_t);
        hdr.asset_offset = at;
    }
    hdr.signature_size = sign_seed_path ? SIG_RECORD_ED25519_LEN : 0u;
    if (sign_rsa_path) {
        int rsa_len = rsa_signature_len(sign_rsa_path);
        if (rsa_len < 0) {
            fclose(outf);
            (void)remove(out_path);
            wap_assets_free(&assets);
            free_compiled(compiled_data, compiled_count);
            free(wasm);
            return 1;
        }
        hdr.signature_size = WASMOS_APP_SIG_HEAD_LEN + (uint32_t)rsa_len;
    }

    wasmos_mem_hint_t stack_hint = {WASMOS_APP_MEM_HINT_STACK, lm->stack_pages, 0};
    wasmos_mem_hint_t heap_hint = {WASMOS_APP_MEM_HINT_HEAP, lm->heap_pages, 0};

    int ok = 1;
    ok &= fwrite(&hdr, sizeof(hdr), 1, outf) == 1;
    ok &= fwrite(lm->name, 1, hdr.name_len, outf) == hdr.name_len;
    ok &= fwrite(lm->entry, 1, hdr.entry_len, outf) == hdr.entry_len;
    for (uint32_t i = 0; i < lm->dep_count; ++i) {
        wasmos_app_dep_record_t rec;
        rec.strength = lm->deps[i].strength;
        rec.kind = lm->deps[i].kind;
        rec.name_len = (uint16_t)strlen(lm->deps[i].name);
        ok &= fwrite(&rec, sizeof(rec), 1, outf) == 1;
        ok &= fwrite(lm->deps[i].name, 1, rec.name_len, outf) == rec.name_len;
    }
    for (uint32_t i = 0; i < cap_count; ++i) {
        wasmos_cap_request_t rec;
        rec.name_len = (uint32_t)strlen(lm->caps[i].name);
        rec.flags = lm->caps[i].flags;
        ok &= fwrite(&rec, sizeof(rec), 1, outf) == 1;
        ok &= fwrite(lm->caps[i].name, 1, rec.name_len, outf) == rec.name_len;
    }
    for (uint32_t i = 0; i < lm->region_count; ++i) {
        wasmos_app_region_t region_entry;
        region_entry.kind = lm->regions[i].kind;
        region_entry.bar_index = lm->regions[i].bar_index;
        region_entry.first = lm->regions[i].first;
        region_entry.last = lm->regions[i].last;
        ok &= fwrite(&region_entry, sizeof(region_entry), 1, outf) == 1;
    }
    ok &= fwrite(&stack_hint, sizeof(stack_hint), 1, outf) == 1;
    ok &= fwrite(&heap_hint, sizeof(heap_hint), 1, outf) == 1;
    if (assets.count != 0u) {
        ok &= ftell(outf) == (long)hdr.asset_offset;
        ok &= fwrite(assets.bytes, 1, assets.size, outf) == assets.size;
    }
    wap_assets_free(&assets);
    ok &= fwrite(wasm, 1, (size_t)in_size, outf) == (size_t)in_size;
    for (uint32_t i = 0; i < compiled_count; ++i) {
        ok &= fwrite(&compiled_rec[i], sizeof(compiled_rec[i]), 1, outf) == 1;
    }
    for (uint32_t i = 0; i < compiled_count; ++i) {
        ok &= fwrite(compiled_data[i], 1, compiled_rec[i].size, outf) == compiled_rec[i].size;
    }

    free_compiled(compiled_data, compiled_count);
    free(wasm);
    ok &= fclose(outf) == 0;
    if (ok && sign_seed_path && sign_package(out_path, sign_seed_path) != 0) {
        ok = 0;
    }
    if (ok && sign_rsa_path && rsa_sign_package(out_path, sign_rsa_path, der_key_id) != 0) {
        ok = 0;
    }
    if (!ok) {
        (void)remove(out_path);
    }
    return ok ? 0 : 1;
}

/* Pack one payload into a .wap package, check dependencies, or convert an
 * icon. The command lines besides the key tools (--pubkey-c, --pubkey-pem,
 * --genkey-rsa, --rsa-pubkey-pem) and --print-app-manifest:
 *
 *   --manifest <path> --in <in.wasm|elf> --out <out.wap> [--compiled <arch>=<in.warpbin>]...
 *       Preferred form. Everything except the payload comes from the linker
 *       manifest; each --compiled adds a pre-built WARP AOT binary for one
 *       architecture, and each --native <arch>=<in.elf> the native payload of
 *       a native-backed library for one (load_compiled).
 *
 *   --check-deps <manifest>...
 *       Writes nothing; fails on a cycle of [deps] needs edges (check_deps).
 *
 *   --set-needed <manifest> <in.wasm> <out.wasm>
 *       Writes the manifest's [libraries] needed list into the module's
 *       dylink.0 NEEDED subsection (wap_set_needed), for a fixed-layout main
 *       module; <in.wasm> and <out.wasm> may be the same file.
 *
 *   --catalog --sign <seed.hex> [--key <pem>]... [--dir <dir>]...
 *             [--entry <path>=<file>]... --out <file>
 *       Writes the build's signed app catalog (wap_catalog_main).
 *
 *   --svg2tvg <in.svg> <out.tvg>
 *       Converts an SVG icon to TinyVG (wap_svg_to_tvg), for icons a build
 *       compiles in.
 *
 *   <in.wasm> <out.wap> <name> <entry> <stack_pages> <heap_pages> <flags>
 *   <cap_count> [<cap_name> <cap_flags>]...
 *       Positional form, kept for callers that have no manifest. This form
 *       emits no AOT binary, no region records and no dependencies.
 *
 * Writes the header and sections in the exact order src/kernel/wasmos_app.c
 * parses them, then the payload, then the AOT table and binaries. Returns 0 on
 * success and 1 on any failure: bad arguments, an unknown capability name, a
 * non-zero capability flags value, an unreadable input, an empty --compiled
 * file, or a short write. A failed run may leave a truncated output file behind,
 * because errors after fopen do not remove it. */
int main(int argc, char** argv) {
    if (argc == 4 && strcmp(argv[1], "--pubkey-c") == 0) {
        return emit_pubkey_c(argv[2], argv[3]);
    }
    if (argc == 4 && strcmp(argv[1], "--pubkey-pem") == 0) {
        return emit_pubkey_pem(argv[2], argv[3]);
    }
    if (argc == 4 && strcmp(argv[1], "--genkey-rsa") == 0) {
        char* end = NULL;
        unsigned long bits = strtoul(argv[2], &end, 10);
        if (!end || *end != '\0' || bits > 0xFFFFFFFFul) {
            fprintf(stderr, "--genkey-rsa: '%s' is not a bit count\n", argv[2]);
            return 1;
        }
        return rsa_genkey(argv[3], (unsigned)bits) == 0 ? 0 : 1;
    }
    if (argc == 4 && strcmp(argv[1], "--rsa-pubkey-pem") == 0) {
        return rsa_pubkey_pem(argv[2], argv[3]) == 0 ? 0 : 1;
    }
    if (argc >= 2 && strcmp(argv[1], "--catalog") == 0) {
        return wap_catalog_main(argc - 2, argv + 2, load_key_pair);
    }
    if (argc == 4 && strcmp(argv[1], "--svg2tvg") == 0) {
        return wap_svg_to_tvg(argv[2], argv[3]);
    }
    if (argc == 4 && strcmp(argv[1], "--print-app-manifest") == 0) {
        /* The app.manifest CBOR a package built from this manifest carries,
         * for tests and inspection. */
        uint8_t* cbor = NULL;
        size_t len = 0;
        int rc = wap_app_manifest_encode(argv[2], &cbor, &len);
        if (rc != 0) {
            if (rc == 1) {
                fprintf(stderr, "%s: no [app] table\n", argv[2]);
            }
            return 1;
        }
        FILE* f = fopen(argv[3], "wb");
        int ok = f && fwrite(cbor, 1, len, f) == len;
        ok &= f && fclose(f) == 0;
        free(cbor);
        return ok ? 0 : 1;
    }
    if (argc == 5 && strcmp(argv[1], "--set-needed") == 0) {
        return wap_set_needed(argv[2], argv[3], argv[4]) == 0 ? 0 : 1;
    }
    if (argc >= 2 && strcmp(argv[1], "--check-deps") == 0) {
        return check_deps(argc - 2, argv + 2);
    }
    if (argc >= 6 && strcmp(argv[1], "--manifest") == 0) {
        const char* manifest_path = argv[2];
        const char* in_path = NULL;
        const char* out_path = NULL;
        const char* compiled_arg[WASMOS_APP_MAX_COMPILED];
        uint16_t compiled_kind[WASMOS_APP_MAX_COMPILED];
        uint32_t compiled_count = 0;
        const char* sign_seed_path = NULL;
        const char* sign_rsa_path = NULL;
        /* --hostcall-abi replaces the tag every AOT record names (from each
         * binary's .abi sidecar): a test fixture for a package compiled against
         * a table the kernel does not have. 0 when not given. */
        uint32_t hostcall_abi = 0;
        /* --native-abi stamps the header's native_abi: "ring3" names this
         * tree's system-call table (WASMOS_NATIVE_SYSCALL_ABI_TAG), the tag of
         * a native image built against the libsys_native start file; a
         * number is a test fixture for an image built against a table the
         * kernel does not have. 0 when not given. */
        uint32_t native_abi = 0;
        for (int i = 3; i + 1 < argc; i += 2) {
            if (strcmp(argv[i], "--in") == 0) {
                in_path = argv[i + 1];
            } else if (strcmp(argv[i], "--out") == 0) {
                out_path = argv[i + 1];
            } else if (strcmp(argv[i], "--compiled") == 0 || strcmp(argv[i], "--native") == 0) {
                if (compiled_count >= WASMOS_APP_MAX_COMPILED) {
                    fprintf(stderr,
                            "more than %u --compiled and --native binaries\n",
                            WASMOS_APP_MAX_COMPILED);
                    return 1;
                }
                compiled_kind[compiled_count] = argv[i][2] == 'n'
                                                    ? (uint16_t)WASMOS_APP_COMPILED_KIND_NATIVE
                                                    : (uint16_t)WASMOS_APP_COMPILED_KIND_AOT;
                compiled_arg[compiled_count++] = argv[i + 1];
            } else if (strcmp(argv[i], "--sign") == 0) {
                sign_seed_path = argv[i + 1];
            } else if (strcmp(argv[i], "--sign-rsa") == 0) {
                sign_rsa_path = argv[i + 1];
            } else if (strcmp(argv[i], "--hostcall-abi") == 0) {
                char* end = NULL;
                unsigned long v = strtoul(argv[i + 1], &end, 0);
                if (!end || *end != '\0' || v == 0ul || v > 0xFFFFFFFFul) {
                    fprintf(
                        stderr, "--hostcall-abi wants a non-zero 32-bit value: %s\n", argv[i + 1]);
                    return 1;
                }
                hostcall_abi = (uint32_t)v;
            } else if (strcmp(argv[i], "--native-abi") == 0) {
                char* end = NULL;
                unsigned long v = strcmp(argv[i + 1], "ring3") == 0
                                      ? (unsigned long)WASMOS_NATIVE_SYSCALL_ABI_TAG
                                      : strtoul(argv[i + 1], &end, 0);
                if ((end && *end != '\0') || v == 0ul || v > 0xFFFFFFFFul) {
                    fprintf(stderr,
                            "--native-abi wants ring3 or a non-zero 32-bit value: %s\n",
                            argv[i + 1]);
                    return 1;
                }
                native_abi = (uint32_t)v;
            } else {
                fprintf(stderr, "unknown flag '%s'\n", argv[i]);
                return 1;
            }
        }
        if (!in_path || !out_path || (sign_seed_path && sign_rsa_path)) {
            fprintf(stderr,
                    "usage: %s --manifest <path> --in <in.wasm|elf> --out <out.wap> [--compiled "
                    "<arch>=<in.warpbin>]... [--native <arch>=<in.elf>]... [--sign <seed.hex> | "
                    "--sign-rsa <key.pem>] "
                    "[--hostcall-abi <tag>] [--native-abi ring3|<tag>]\n",
                    argv[0]);
            return 1;
        }
        linker_manifest_t lm;
        if (parse_linker_manifest(manifest_path, &lm) != 0) {
            fprintf(stderr, "failed to parse linker manifest: %s\n", manifest_path);
            manifest_release(&lm);
            return 1;
        }
        const pack_options_t options = {
            .manifest_path = manifest_path,
            .in_path = in_path,
            .out_path = out_path,
            .compiled_arg = compiled_arg,
            .compiled_kind = compiled_kind,
            .compiled_count = compiled_count,
            .sign_seed_path = sign_seed_path,
            .sign_rsa_path = sign_rsa_path,
            .hostcall_abi = hostcall_abi,
            .native_abi = native_abi,
        };
        const int rc = pack_manifest(&lm, &options);
        manifest_release(&lm);
        return rc;
    }
    if (argc < 9) {
        fprintf(stderr,
                "usage: %s <in.wasm> <out.wap> <name> <entry> <stack_pages> <heap_pages> <flags> "
                "<cap_count> [<cap_name> <cap_flags>]...\n"
                "       %s --manifest <path> --in <in.wasm|elf> --out <out.wap> [--compiled "
                "<arch>=<in.warpbin>]... [--native <arch>=<in.elf>]... [--sign <seed.hex> | "
                "--sign-rsa <key.pem>]\n"
                "       %s --pubkey-c <system-seed.hex> <out.c>\n"
                "       %s --pubkey-pem <seed.hex> <out.pem>\n"
                "       %s --genkey-rsa <bits> <out.pem>\n"
                "       %s --rsa-pubkey-pem <key.pem> <out.pem>\n"
                "       %s --check-deps <manifest>...\n"
                "       %s --print-app-manifest <manifest> <out.cbor>\n",
                argv[0],
                argv[0],
                argv[0],
                argv[0],
                argv[0],
                argv[0],
                argv[0],
                argv[0]);
        return 1;
    }

    const char* in_path = argv[1];
    const char* out_path = argv[2];
    const char* name = argv[3];
    const char* entry = argv[4];
    uint32_t stack_pages = 0;
    uint32_t heap_pages = 0;
    uint32_t flags = 0;
    uint32_t cap_count = 0;
    if (parse_u32(argv[5], &stack_pages) != 0 || parse_u32(argv[6], &heap_pages) != 0) {
        fprintf(stderr, "invalid stack/heap page value\n");
        return 1;
    }
    if (parse_u32(argv[7], &flags) != 0) {
        fprintf(stderr, "invalid flags value\n");
        return 1;
    }
    if (parse_u32(argv[8], &cap_count) != 0) {
        fprintf(stderr, "invalid cap_count value\n");
        return 1;
    }
    /* Every capability is a <cap_name> <cap_flags> pair after the ninth
     * argument; the count is checked against the pairs given before it is
     * used, so it bounds nothing but the arguments. */
    if (cap_count > (uint32_t)(argc - 9) / 2u) {
        fprintf(stderr, "invalid capability argument layout\n");
        return 1;
    }
    const int min_tail = (int)(9u + (cap_count * 2u));
    for (uint32_t i = 0; i < cap_count; ++i) {
        const char* cap_name = argv[9 + (i * 2u)];
        uint32_t cap_flags = 0;
        if (!cap_name || cap_name[0] == '\0' || (cap_name[0] == '-' && cap_name[1] == '\0') ||
            parse_u32(argv[10 + (i * 2u)], &cap_flags) != 0) {
            fprintf(stderr, "invalid capability entry at index %u\n", i);
            return 1;
        }
        if (!capability_name_supported(cap_name)) {
            fprintf(stderr, "unknown capability '%s' at index %u\n", cap_name, i);
            return 1;
        }
        if (cap_flags != 0) {
            fprintf(stderr, "unsupported capability flags for '%s' at index %u\n", cap_name, i);
            return 1;
        }
    }
    /* The positional form takes no trailing options: everything past the
     * capability pairs would have to be a flag, and none remain. */
    if (argc > min_tail) {
        fprintf(stderr, "unknown trailing argument '%s'\n", argv[min_tail]);
        return 1;
    }

    FILE* in = fopen(in_path, "rb");
    if (!in) {
        perror("open input");
        return 1;
    }
    if (fseek(in, 0, SEEK_END) != 0) {
        perror("seek input");
        fclose(in);
        return 1;
    }
    long in_size = ftell(in);
    if (in_size < 0) {
        perror("size input");
        fclose(in);
        return 1;
    }
    if (fseek(in, 0, SEEK_SET) != 0) {
        perror("rewind input");
        fclose(in);
        return 1;
    }

    uint8_t* wasm = (uint8_t*)malloc((size_t)in_size);
    if (!wasm) {
        fclose(in);
        return 1;
    }
    if (fread(wasm, 1, (size_t)in_size, in) != (size_t)in_size) {
        perror("read input");
        fclose(in);
        free(wasm);
        return 1;
    }
    fclose(in);

    FILE* out = fopen(out_path, "wb");
    if (!out) {
        perror("open output");
        free(wasm);
        return 1;
    }

    /* Zero-initialised: see the manifest path's note. */
    wasmos_app_header_t hdr = {0};
    memcpy(hdr.magic, WASMOS_APP_MAGIC, 8);
    hdr.version = WASMOS_APP_VERSION;
    hdr.header_size = sizeof(hdr);
    hdr.flags = flags;
    hdr.name_len = (uint32_t)strlen(name);
    hdr.entry_len = (uint32_t)strlen(entry);
    hdr.wasm_size = (uint32_t)in_size;
    hdr.dep_count = 0; /* dependencies need the manifest's [deps] table */
    hdr.cap_count = cap_count;
    hdr.mem_hint_count = 2;
    hdr.compiled_count = 0; /* positional path emits no AOT binary; use --manifest --compiled */
    subsystem_tag_copy(hdr.subsystem_tag,
                       (flags & WASMOS_APP_FLAG_NATIVE) != 0 ? "NATIVE" : "WASM");
    /* No regions without a manifest: declaring a register window needs the
     * [[regions]] table, so this path emits none.  The count must still be
     * written, because the parser consumes exactly this many region entries
     * before the memory hints and would otherwise read the following section at
     * the wrong offset. */
    hdr.region_count = 0;

    wasmos_mem_hint_t stack_hint = {WASMOS_APP_MEM_HINT_STACK, stack_pages, 0};
    wasmos_mem_hint_t heap_hint = {WASMOS_APP_MEM_HINT_HEAP, heap_pages, 0};

    int ok = 1;
    ok &= fwrite(&hdr, sizeof(hdr), 1, out) == 1;
    ok &= fwrite(name, 1, hdr.name_len, out) == hdr.name_len;
    ok &= fwrite(entry, 1, hdr.entry_len, out) == hdr.entry_len;
    for (uint32_t i = 0; i < cap_count; ++i) {
        const char* cap_name = argv[9 + (i * 2u)];
        wasmos_cap_request_t rec = {(uint32_t)strlen(cap_name), 0u};
        ok &= fwrite(&rec, sizeof(rec), 1, out) == 1;
        ok &= fwrite(cap_name, 1, rec.name_len, out) == rec.name_len;
    }
    ok &= fwrite(&stack_hint, sizeof(stack_hint), 1, out) == 1;
    ok &= fwrite(&heap_hint, sizeof(heap_hint), 1, out) == 1;
    ok &= fwrite(wasm, 1, (size_t)in_size, out) == (size_t)in_size;

    free(wasm);
    fclose(out);
    return ok ? 0 : 1;
}
