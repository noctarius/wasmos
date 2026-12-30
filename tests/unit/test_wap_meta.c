/* Host unit test for the libsys package reader (src/libsys/wasm/wap_meta.c,
 * wasmos/wap_meta.h): a .wap header, its asset table, and the restricted
 * deterministic CBOR of the app manifest.
 *
 * The CBOR decoder is held to RFC 8949 Appendix A's examples -- the ones inside
 * the subset must decode to the values the RFC gives, the ones outside it must be
 * refused with the code that names why -- so it is checked against the standard
 * and not only against the packer that writes manifests.
 * k_golden_manifest is the packer's encoding of a full manifest; the packer test
 * (tests/test_make_wasmos_app_manifest.py) asserts it produces exactly these
 * bytes, so the two sides are pinned to one fixture.
 *
 * Each case returns 0 to pass or __LINE__ to fail (test_shuffle.h). */

#include "wasmos/wap_meta.h"

#include <stdint.h>
#include <stdio.h>
#include <string.h>

#include "test_shuffle.h"

/* Decodes a hex string into g_buf and returns its length. */
static uint8_t g_buf[4096];

static uint8_t nibble(char c) {
    return (uint8_t)(c <= '9' ? c - '0' : (c | 0x20) - 'a' + 10);
}

static uint32_t hex(const char* s) {
    uint32_t n = 0;
    while (s[0] && s[1]) {
        g_buf[n++] = (uint8_t)((nibble(s[0]) << 4) | nibble(s[1]));
        s += 2;
    }
    return n;
}

static int32_t validate_hex(const char* s, wasmos_cbor_item_t* root) {
    uint32_t n = hex(s);
    return wasmos_cbor_validate(g_buf, n, root);
}

static int text_is(const wasmos_cbor_item_t* item, const char* want) {
    const char* s;
    uint32_t n;
    return wasmos_cbor_text(item, &s, &n) == WASMOS_ERR_NONE && n == strlen(want) &&
           memcmp(s, want, n) == 0;
}

/* ---- RFC 8949 Appendix A ------------------------------------------------------------ */

static int test_rfc_integers_decode(void) {
    static const struct {
        const char* hex;
        uint64_t value;
    } k[] = {
        {"00", 0u},
        {"01", 1u},
        {"0a", 10u},
        {"17", 23u},
        {"1818", 24u},
        {"1819", 25u},
        {"1864", 100u},
        {"1903e8", 1000u},
        {"1a000f4240", 1000000u},
        {"1b000000e8d4a51000", 1000000000000u},
        {"1bffffffffffffffff", 18446744073709551615u},
    };
    for (uint32_t i = 0; i < sizeof(k) / sizeof(k[0]); ++i) {
        wasmos_cbor_item_t root;
        uint64_t v = 0;
        if (validate_hex(k[i].hex, &root) != WASMOS_ERR_NONE ||
            wasmos_cbor_uint(&root, &v) != WASMOS_ERR_NONE || v != k[i].value) {
            fprintf(stderr, "integer %s\n", k[i].hex);
            return __LINE__;
        }
    }
    /* Negative integers are inside the subset; the reader has no accessor for
     * them yet, so they only have to validate. */
    const char* neg[] = {"20", "29", "3863", "3903e7"};
    for (uint32_t i = 0; i < sizeof(neg) / sizeof(neg[0]); ++i) {
        wasmos_cbor_item_t root;
        if (validate_hex(neg[i], &root) != WASMOS_ERR_NONE) {
            return __LINE__;
        }
    }
    return 0;
}

static int test_rfc_text_strings_decode(void) {
    static const struct {
        const char* hex;
        const char* text;
    } k[] = {
        {"60", ""},
        {"6161", "a"},
        {"6449455446", "IETF"},
        {"62225c", "\"\\"},
        {"62c3bc", "\xc3\xbc"},
        {"63e6b0b4", "\xe6\xb0\xb4"},
        {"64f0908591", "\xf0\x90\x85\x91"},
    };
    for (uint32_t i = 0; i < sizeof(k) / sizeof(k[0]); ++i) {
        wasmos_cbor_item_t root;
        if (validate_hex(k[i].hex, &root) != WASMOS_ERR_NONE || !text_is(&root, k[i].text)) {
            fprintf(stderr, "text %s\n", k[i].hex);
            return __LINE__;
        }
    }
    return 0;
}

static int test_rfc_arrays_maps_and_booleans_decode(void) {
    wasmos_cbor_item_t root;
    wasmos_cbor_item_t it;
    wasmos_cbor_item_t inner;
    uint32_t n;
    uint64_t v;
    int b;
    /* [] and [1, 2, 3] */
    if (validate_hex("80", &root) != 0 || wasmos_cbor_array_len(&root, &n) != 0 || n != 0u) {
        return __LINE__;
    }
    if (validate_hex("83010203", &root) != 0 || wasmos_cbor_array_len(&root, &n) != 0 || n != 3u ||
        wasmos_cbor_array_at(&root, 2, &it) != 0 || wasmos_cbor_uint(&it, &v) != 0 || v != 3u ||
        wasmos_cbor_array_at(&root, 3, &it) != WASMOS_ERR_PACKAGE_CBOR_NO_KEY) {
        return __LINE__;
    }
    /* [1, [2, 3], [4, 5]] */
    if (validate_hex("8301820203820405", &root) != 0 || wasmos_cbor_array_at(&root, 2, &it) != 0 ||
        wasmos_cbor_array_at(&it, 1, &inner) != 0 || wasmos_cbor_uint(&inner, &v) != 0 || v != 5u) {
        return __LINE__;
    }
    /* A 25-element array: its count needs a one-byte argument. */
    if (validate_hex("98190102030405060708090a0b0c0d0e0f101112131415161718181819", &root) != 0 ||
        wasmos_cbor_array_len(&root, &n) != 0 || n != 25u) {
        return __LINE__;
    }
    /* {} and {"a": 1, "b": [2, 3]} */
    if (validate_hex("a0", &root) != 0 ||
        wasmos_cbor_map_get(&root, "a", &it) != WASMOS_ERR_PACKAGE_CBOR_NO_KEY) {
        return __LINE__;
    }
    if (validate_hex("a26161016162820203", &root) != 0 ||
        wasmos_cbor_map_get(&root, "a", &it) != 0 || wasmos_cbor_uint(&it, &v) != 0 || v != 1u ||
        wasmos_cbor_map_get(&root, "b", &it) != 0 || wasmos_cbor_array_at(&it, 0, &inner) != 0 ||
        wasmos_cbor_uint(&inner, &v) != 0 || v != 2u) {
        return __LINE__;
    }
    /* ["a", {"b": "c"}] */
    if (validate_hex("826161a161626163", &root) != 0 || wasmos_cbor_array_at(&root, 1, &it) != 0 ||
        wasmos_cbor_map_get(&it, "b", &inner) != 0 || !text_is(&inner, "c")) {
        return __LINE__;
    }
    /* {"a": "A", "b": "B", "c": "C", "d": "D", "e": "E"} */
    if (validate_hex("a56161614161626142616361436164614461656145", &root) != 0 ||
        wasmos_cbor_map_get(&root, "e", &it) != 0 || !text_is(&it, "E")) {
        return __LINE__;
    }
    if (validate_hex("f4", &root) != 0 || wasmos_cbor_bool(&root, &b) != 0 || b != 0 ||
        validate_hex("f5", &root) != 0 || wasmos_cbor_bool(&root, &b) != 0 || b != 1) {
        return __LINE__;
    }
    return 0;
}

/* RFC examples outside the subset are refused, and the code says why. */
static int test_rfc_items_outside_the_subset_are_refused(void) {
    static const struct {
        const char* hex;
        int32_t rc;
    } k[] = {
        {"f6", WASMOS_ERR_PACKAGE_CBOR_UNSUPPORTED},                         /* null */
        {"f7", WASMOS_ERR_PACKAGE_CBOR_UNSUPPORTED},                         /* undefined */
        {"f0", WASMOS_ERR_PACKAGE_CBOR_UNSUPPORTED},                         /* simple(16) */
        {"f8ff", WASMOS_ERR_PACKAGE_CBOR_UNSUPPORTED},                       /* simple(255) */
        {"f93c00", WASMOS_ERR_PACKAGE_CBOR_UNSUPPORTED},                     /* 1.0 (half) */
        {"fa47c35000", WASMOS_ERR_PACKAGE_CBOR_UNSUPPORTED},                 /* 100000.0 */
        {"fb3ff199999999999a", WASMOS_ERR_PACKAGE_CBOR_UNSUPPORTED},         /* 1.1 */
        {"c11a514b67b0", WASMOS_ERR_PACKAGE_CBOR_UNSUPPORTED},               /* tag 1 (epoch) */
        {"40", WASMOS_ERR_PACKAGE_CBOR_UNSUPPORTED},                         /* h'' */
        {"4401020304", WASMOS_ERR_PACKAGE_CBOR_UNSUPPORTED},                 /* h'01020304' */
        {"5f42010243030405ff", WASMOS_ERR_PACKAGE_CBOR_UNSUPPORTED},         /* indefinite bytes */
        {"7f657374726561646d696e67ff", WASMOS_ERR_PACKAGE_CBOR_UNSUPPORTED}, /* (_ "strea", ...) */
        {"9fff", WASMOS_ERR_PACKAGE_CBOR_UNSUPPORTED},                       /* [_ ] */
        {"bf61610161629f0203ffff", WASMOS_ERR_PACKAGE_CBOR_UNSUPPORTED},     /* {_ "a": 1, ...} */
        {"a201020304", WASMOS_ERR_PACKAGE_CBOR_UNSUPPORTED},                 /* {1: 2, 3: 4} */
    };
    for (uint32_t i = 0; i < sizeof(k) / sizeof(k[0]); ++i) {
        wasmos_cbor_item_t root;
        int32_t rc = validate_hex(k[i].hex, &root);
        if (rc != k[i].rc) {
            fprintf(stderr, "%s: got %d want %d\n", k[i].hex, rc, k[i].rc);
            return __LINE__;
        }
    }
    return 0;
}

/* ---- the subset's own rules ------------------------------------------------------------ */

static int test_non_deterministic_encodings_are_refused(void) {
    static const char* k[] = {
        "1817",               /* 23 in a one-byte argument */
        "1900ff",             /* 255 in a two-byte argument */
        "1a0000ffff",         /* 65535 in a four-byte argument */
        "1b00000000ffffffff", /* 2^32-1 in an eight-byte argument */
        "780161",             /* "a" with a one-byte length */
        "a2616201616102",     /* {"b": 1, "a": 2}: keys out of order */
        "a2616101616102",     /* {"a": 1, "a": 2}: a repeated key */
        "a2626161016162 02",  /* {"aa": 1, "b": 2}: the shorter key sorts first */
    };
    for (uint32_t i = 0; i < sizeof(k) / sizeof(k[0]); ++i) {
        char compact[64];
        uint32_t n = 0;
        for (const char* s = k[i]; *s; ++s) {
            if (*s != ' ') {
                compact[n++] = *s;
            }
        }
        compact[n] = '\0';
        wasmos_cbor_item_t root;
        if (validate_hex(compact, &root) != WASMOS_ERR_PACKAGE_CBOR_NOT_DETERMINISTIC) {
            fprintf(stderr, "%s accepted\n", compact);
            return __LINE__;
        }
    }
    return 0;
}

static int test_malformed_input_is_refused(void) {
    static const char* k[] = {
        "1903",               /* argument cut short */
        "6261",               /* text cut short */
        "81",                 /* array missing its element */
        "a16161",             /* map missing its value */
        "0000",               /* bytes after the item */
        "61ff",               /* not UTF-8 */
        "62c080",             /* overlong UTF-8 */
        "63eda080",           /* a UTF-16 surrogate */
        "64f4908080",         /* above U+10FFFF */
        "1c",                 /* reserved additional information */
        "9bffffffffffffffff", /* a count no buffer can hold */
    };
    for (uint32_t i = 0; i < sizeof(k) / sizeof(k[0]); ++i) {
        wasmos_cbor_item_t root;
        if (validate_hex(k[i], &root) != WASMOS_ERR_PACKAGE_CBOR_MALFORMED) {
            fprintf(stderr, "%s not malformed\n", k[i]);
            return __LINE__;
        }
    }
    wasmos_cbor_item_t root;
    if (wasmos_cbor_validate(g_buf, 0, &root) != WASMOS_ERR_PACKAGE_CBOR_MALFORMED) {
        return __LINE__;
    }
    return 0;
}

static int test_nesting_is_bounded(void) {
    char s[64];
    wasmos_cbor_item_t root;
    /* WASMOS_CBOR_MAX_DEPTH arrays around a 0 are fine; one more is not. */
    uint32_t n = 0;
    for (uint32_t i = 0; i < WASMOS_CBOR_MAX_DEPTH; ++i) {
        s[n++] = '8';
        s[n++] = '1';
    }
    s[n++] = '0';
    s[n++] = '0';
    s[n] = '\0';
    if (validate_hex(s, &root) != WASMOS_ERR_NONE) {
        return __LINE__;
    }
    memmove(s + 2, s, n + 1);
    s[0] = '8';
    s[1] = '1';
    if (validate_hex(s, &root) != WASMOS_ERR_PACKAGE_CBOR_TOO_DEEP) {
        return __LINE__;
    }
    return 0;
}

/* Far past the bound: TinyCBOR's validator stops at the subset's depth
 * (CBOR_PARSER_MAX_RECURSIONS) instead of recursing a thousand levels into a
 * guest's stack first. */
static int test_very_deep_nesting_is_refused(void) {
    static uint8_t deep[2001];
    wasmos_cbor_item_t root;
    memset(deep, 0x81, 2000);
    deep[2000] = 0x00;
    if (wasmos_cbor_validate(deep, sizeof(deep), &root) != WASMOS_ERR_PACKAGE_CBOR_TOO_DEEP) {
        return __LINE__;
    }
    return 0;
}

static int test_accessors_check_the_type(void) {
    wasmos_cbor_item_t root;
    wasmos_cbor_item_t it;
    const char* s;
    uint32_t n;
    uint64_t v;
    int b;
    if (validate_hex("6161", &root) != 0 ||
        wasmos_cbor_uint(&root, &v) != WASMOS_ERR_PACKAGE_CBOR_TYPE ||
        wasmos_cbor_bool(&root, &b) != WASMOS_ERR_PACKAGE_CBOR_TYPE ||
        wasmos_cbor_array_len(&root, &n) != WASMOS_ERR_PACKAGE_CBOR_TYPE ||
        wasmos_cbor_map_get(&root, "a", &it) != WASMOS_ERR_PACKAGE_CBOR_TYPE) {
        return __LINE__;
    }
    if (validate_hex("01", &root) != 0 ||
        wasmos_cbor_text(&root, &s, &n) != WASMOS_ERR_PACKAGE_CBOR_TYPE) {
        return __LINE__;
    }
    return 0;
}

/* ---- the packer's manifest ---------------------------------------------------------------- */

/* make_wasmos_app --print-app-manifest of this manifest (the packer test holds
 * the same TOML and bytes):
 *   [app] display_name "Text Editor", version "0.3.0", category "Utilities",
 *         description "Edit plain text", icon "ic/edit.svg" (packed as the
 *         TinyVG asset "edit.tvg", the name the manifest records)
 *   [[app.document]] name "Plain text", extensions ["txt", "md"], role "editor"
 *   [[app.launcher]] args []
 *   [[app.launcher]] name "New Window", args ["--new"] */
static const char k_golden_manifest[] =
    "a76469636f6e68656469742e7476676776657273696f6e65302e332e306863617465676f7279695574696c69"
    "7469657369646f63756d656e747381a3646e616d656a506c61696e207465787464726f6c6566656469746f72"
    "6a657874656e73696f6e738263747874626d64696c61756e636865727382a1646172677380a2646172677381"
    "652d2d6e6577646e616d656a4e65772057696e646f776b6465736372697074696f6e6f4564697420706c6169"
    "6e20746578746c646973706c61795f6e616d656b5465787420456469746f72";

static int test_the_packers_manifest_reads_back(void) {
    wasmos_cbor_item_t root;
    wasmos_cbor_item_t it;
    wasmos_cbor_item_t el;
    wasmos_cbor_item_t v;
    uint32_t n;
    if (validate_hex(k_golden_manifest, &root) != WASMOS_ERR_NONE) {
        return __LINE__;
    }
    if (wasmos_cbor_map_get(&root, "display_name", &it) != 0 || !text_is(&it, "Text Editor") ||
        wasmos_cbor_map_get(&root, "version", &it) != 0 || !text_is(&it, "0.3.0") ||
        wasmos_cbor_map_get(&root, "category", &it) != 0 || !text_is(&it, "Utilities") ||
        wasmos_cbor_map_get(&root, "description", &it) != 0 || !text_is(&it, "Edit plain text") ||
        wasmos_cbor_map_get(&root, "icon", &it) != 0 || !text_is(&it, "edit.tvg")) {
        return __LINE__;
    }
    if (wasmos_cbor_map_get(&root, "documents", &it) != 0 || wasmos_cbor_array_len(&it, &n) != 0 ||
        n != 1u || wasmos_cbor_array_at(&it, 0, &el) != 0 ||
        wasmos_cbor_map_get(&el, "role", &v) != 0 || !text_is(&v, "editor") ||
        wasmos_cbor_map_get(&el, "extensions", &v) != 0 || wasmos_cbor_array_len(&v, &n) != 0 ||
        n != 2u) {
        return __LINE__;
    }
    if (wasmos_cbor_map_get(&root, "launchers", &it) != 0 || wasmos_cbor_array_len(&it, &n) != 0 ||
        n != 2u || wasmos_cbor_array_at(&it, 1, &el) != 0 ||
        wasmos_cbor_map_get(&el, "name", &v) != 0 || !text_is(&v, "New Window") ||
        wasmos_cbor_map_get(&el, "args", &v) != 0 || wasmos_cbor_array_at(&v, 0, &v) != 0 ||
        !text_is(&v, "--new")) {
        return __LINE__;
    }
    if (wasmos_cbor_map_get(&root, "missing", &it) != WASMOS_ERR_PACKAGE_CBOR_NO_KEY) {
        return __LINE__;
    }
    return 0;
}

/* ---- header and assets ------------------------------------------------------------------- */

static uint8_t g_pkg[1024];

/* A header, padding standing in for the sections before the assets, and the
 * asset table: app.manifest (CBOR {}), then icon.svg. Returns the table's
 * offset; *size and *count describe it. */
static uint32_t build_pkg(uint32_t* size, uint32_t* count) {
    wasmos_app_header_t hdr;
    memset(&hdr, 0, sizeof(hdr));
    memcpy(hdr.magic, WASMOS_APP_MAGIC, WASMOS_APP_MAGIC_LEN);
    hdr.version = WASMOS_APP_VERSION;
    hdr.header_size = (uint16_t)sizeof(hdr);
    hdr.flags = WASMOS_APP_FLAG_APP | WASMOS_APP_FLAG_WANTS_GUI;
    uint32_t off = (uint32_t)sizeof(hdr) + 16u;
    uint32_t start = off;
    const struct {
        uint16_t format;
        const char* name;
        const char* data;
    } a[] = {{WASMOS_APP_ASSET_FORMAT_CBOR, WASMOS_APP_MANIFEST_ASSET, "\xa0"},
             {WASMOS_APP_ASSET_FORMAT_SVG, "icon.svg", "<svg/>"}};
    for (uint32_t i = 0; i < 2; ++i) {
        wasmos_app_asset_record_t rec = {
            a[i].format, (uint16_t)strlen(a[i].name), (uint32_t)strlen(a[i].data)};
        memcpy(&g_pkg[off], &rec, sizeof(rec));
        off += (uint32_t)sizeof(rec);
        memcpy(&g_pkg[off], a[i].name, rec.name_len);
        off += rec.name_len;
        memcpy(&g_pkg[off], a[i].data, rec.size);
        off += rec.size;
    }
    hdr.asset_count = 2;
    hdr.asset_offset = start;
    hdr.asset_size = off - start;
    memcpy(g_pkg, &hdr, sizeof(hdr));
    *size = hdr.asset_size;
    *count = 2;
    return start;
}

/* A package declaring three capabilities -- ipc.basic, svc.control and
 * dma.buffer -- after its name, entry and one dependency record: the mask
 * names the two kinds (ipc.basic has no bit), bytes that stop short ask for
 * more, and a name that is no capability is refused. This is what the
 * workbench reads before it starts a package for another process (#557). */
/* The version build_caps_pkg writes; its header is that version's length. */
static uint16_t g_caps_version = WASMOS_APP_VERSION;

static uint32_t build_caps_pkg(const char* second_cap) {
    wasmos_app_header_t hdr;
    memset(g_pkg, 0, sizeof(g_pkg));
    memset(&hdr, 0, sizeof(hdr));
    memcpy(hdr.magic, WASMOS_APP_MAGIC, WASMOS_APP_MAGIC_LEN);
    hdr.version = g_caps_version;
    hdr.header_size = (uint16_t)wasmos_app_header_size(g_caps_version);
    hdr.name_len = 3;
    hdr.entry_len = 4;
    hdr.dep_count = 1;
    hdr.cap_count = 3;
    uint32_t off = hdr.header_size;
    memcpy(&g_pkg[off], "pkgmain", 7);
    off += 7;
    wasmos_app_dep_record_t dep = {WASMOS_APP_DEP_NEEDS, WASMOS_APP_DEP_KIND_NAME, 2};
    memcpy(&g_pkg[off], &dep, sizeof(dep));
    off += (uint32_t)sizeof(dep);
    memcpy(&g_pkg[off], "fs", 2);
    off += 2;
    const char* caps[3] = {"ipc.basic", second_cap, "dma.buffer"};
    for (int i = 0; i < 3; ++i) {
        wasmos_cap_request_t cap = {(uint32_t)strlen(caps[i]), 0};
        memcpy(&g_pkg[off], &cap, sizeof(cap));
        off += (uint32_t)sizeof(cap);
        memcpy(&g_pkg[off], caps[i], cap.name_len);
        off += cap.name_len;
    }
    memcpy(g_pkg, &hdr, hdr.header_size);
    return off;
}

static int test_the_declared_capabilities_read_as_a_mask(void) {
    const uint32_t end = build_caps_pkg("svc.control");
    uint32_t mask = 0;
    uint32_t needed = 0;
    if (wasmos_wap_cap_mask(g_pkg, end, &mask, &needed) != WASMOS_ERR_NONE ||
        mask != ((1u << WASMOS_CAP_SVC_CONTROL) | (1u << WASMOS_CAP_DMA_BUFFER))) {
        return __LINE__;
    }
    if (wasmos_wap_cap_mask(g_pkg, end - 3u, &mask, &needed) != WASMOS_ERR_PACKAGE_SHORT ||
        needed < end) {
        return __LINE__; /* the last name cut short: read further */
    }
    if (wasmos_wap_cap_mask(g_pkg, 10, &mask, &needed) != WASMOS_ERR_PACKAGE_SHORT ||
        needed != sizeof(wasmos_app_header_t)) {
        return __LINE__; /* not even the header */
    }
    const uint32_t bogus_end = build_caps_pkg("svc.controls");
    if (wasmos_wap_cap_mask(g_pkg, bogus_end, &mask, &needed) != WASMOS_ERR_PACKAGE_BAD_CAPS) {
        return __LINE__; /* a name that is no capability */
    }
    return 0;
}

/* A package with `count` capability records cycling through five kinds, the
 * header claiming `cap_count` of them. Returns where the records end. */
static uint32_t build_many_caps_pkg(uint32_t cap_count, uint32_t count) {
    static const char* const kinds[5] = {
        "io.port", "mmio.map", "irq.route", "dma.buffer", "svc.control"};
    wasmos_app_header_t hdr;
    memset(g_pkg, 0, sizeof(g_pkg));
    memset(&hdr, 0, sizeof(hdr));
    memcpy(hdr.magic, WASMOS_APP_MAGIC, WASMOS_APP_MAGIC_LEN);
    hdr.version = WASMOS_APP_VERSION;
    hdr.header_size = (uint16_t)sizeof(hdr);
    hdr.name_len = 1;
    hdr.cap_count = cap_count;
    uint32_t off = hdr.header_size;
    g_pkg[off++] = 'p';
    for (uint32_t i = 0; i < count; ++i) {
        const char* name = kinds[i % 5u];
        wasmos_cap_request_t cap = {(uint32_t)strlen(name), 0};
        memcpy(&g_pkg[off], &cap, sizeof(cap));
        off += (uint32_t)sizeof(cap);
        memcpy(&g_pkg[off], name, cap.name_len);
        off += cap.name_len;
    }
    memcpy(g_pkg, &hdr, hdr.header_size);
    return off;
}

/* The record count follows the header: forty records, more than any fixed
 * table the reader once kept, all read into the mask; a count past the
 * records present asks for more bytes (the workbench reads on until the file
 * ends), even one no package could hold. */
static int test_the_record_count_follows_the_header(void) {
    const uint32_t all = (1u << WASMOS_CAP_IO_PORT) | (1u << WASMOS_CAP_MMIO_MAP) |
                         (1u << WASMOS_CAP_IRQ_ROUTE) | (1u << WASMOS_CAP_DMA_BUFFER) |
                         (1u << WASMOS_CAP_SVC_CONTROL);
    uint32_t end = build_many_caps_pkg(40u, 40u);
    uint32_t mask = 0;
    uint32_t needed = 0;
    if (end > sizeof(g_pkg) || wasmos_wap_cap_mask(g_pkg, end, &mask, &needed) != WASMOS_ERR_NONE ||
        mask != all) {
        return __LINE__;
    }
    end = build_many_caps_pkg(41u, 40u);
    if (wasmos_wap_cap_mask(g_pkg, end, &mask, &needed) != WASMOS_ERR_PACKAGE_SHORT ||
        needed <= end) {
        return __LINE__;
    }
    end = build_many_caps_pkg(0xFFFFFFFFu, 40u);
    if (wasmos_wap_cap_mask(g_pkg, end, &mask, &needed) != WASMOS_ERR_PACKAGE_SHORT ||
        needed <= end) {
        return __LINE__;
    }
    return 0;
}

/* A version 15 package's header ends 4 bytes before a version 16 one's
 * (wasmos_app_header_size): its records start at its own header_size, and a
 * read of just that header is a whole header. */
static int test_a_version_15_package_reads_from_its_own_header_length(void) {
    g_caps_version = 15u;
    const uint32_t end = build_caps_pkg("svc.control");
    g_caps_version = WASMOS_APP_VERSION;
    uint32_t mask = 0;
    uint32_t needed = 0;
    if (wasmos_wap_cap_mask(g_pkg, end, &mask, &needed) != WASMOS_ERR_NONE ||
        mask != ((1u << WASMOS_CAP_SVC_CONTROL) | (1u << WASMOS_CAP_DMA_BUFFER))) {
        return __LINE__;
    }
    wasmos_wap_info_t info;
    if (wasmos_wap_read_header(g_pkg, wasmos_app_header_size(15u), &info) != WASMOS_ERR_NONE) {
        return __LINE__;
    }
    if (wasmos_wap_read_header(g_pkg, wasmos_app_header_size(15u) - 1u, &info) == WASMOS_ERR_NONE) {
        return __LINE__;
    }
    return 0;
}

static int test_the_header_locates_the_assets(void) {
    uint32_t size;
    uint32_t count;
    uint32_t at = build_pkg(&size, &count);
    wasmos_wap_info_t info;
    if (wasmos_wap_read_header(g_pkg, sizeof(wasmos_app_header_t), &info) != WASMOS_ERR_NONE ||
        info.asset_offset != at || info.asset_size != size || info.asset_count != count ||
        (info.flags & WASMOS_APP_FLAG_WANTS_GUI) == 0u) {
        return __LINE__;
    }
    if (wasmos_wap_read_header(g_pkg, sizeof(wasmos_app_header_t) - 1u, &info) !=
        WASMOS_ERR_PACKAGE_BAD_HEADER) {
        return __LINE__;
    }
    g_pkg[8] = 13; /* the previous version */
    if (wasmos_wap_read_header(g_pkg, sizeof(wasmos_app_header_t), &info) !=
        WASMOS_ERR_PACKAGE_BAD_HEADER) {
        return __LINE__;
    }
    return 0;
}

static int test_assets_are_found_by_name_and_index(void) {
    uint32_t size;
    uint32_t count;
    const uint8_t* t = &g_pkg[build_pkg(&size, &count)];
    wasmos_wap_asset_t a;
    if (wasmos_wap_asset_find(t, size, count, "icon.svg", &a) != WASMOS_ERR_NONE ||
        a.format != WASMOS_APP_ASSET_FORMAT_SVG || a.size != 6u ||
        memcmp(a.data, "<svg/>", 6) != 0) {
        return __LINE__;
    }
    if (wasmos_wap_asset_find(t, size, count, WASMOS_APP_MANIFEST_ASSET, &a) != WASMOS_ERR_NONE ||
        a.format != WASMOS_APP_ASSET_FORMAT_CBOR || a.size != 1u) {
        return __LINE__;
    }
    if (wasmos_wap_asset_find(t, size, count, "icon", &a) != WASMOS_ERR_PACKAGE_NO_ASSET) {
        return __LINE__;
    }
    if (wasmos_wap_asset_at(t, size, count, 1, &a) != WASMOS_ERR_NONE || a.name_len != 8u ||
        wasmos_wap_asset_at(t, size, count, 2, &a) != WASMOS_ERR_PACKAGE_NO_ASSET) {
        return __LINE__;
    }
    return 0;
}

static int test_broken_asset_framing_is_refused(void) {
    uint32_t size;
    uint32_t count;
    uint32_t at = build_pkg(&size, &count);
    const uint8_t* t = &g_pkg[at];
    wasmos_wap_asset_t a;
    /* A table one byte short: the last record runs out of it. */
    if (wasmos_wap_asset_find(t, size - 1u, count, "icon.svg", &a) !=
        WASMOS_ERR_PACKAGE_BAD_ASSETS) {
        return __LINE__;
    }
    /* Trailing bytes the records do not account for. */
    if (wasmos_wap_asset_find(t, size + 1u, count, "icon.svg", &a) !=
        WASMOS_ERR_PACKAGE_BAD_ASSETS) {
        return __LINE__;
    }
    /* The icon renamed to app.manifest: a repeated name. */
    uint32_t icon_name = at + (uint32_t)sizeof(wasmos_app_asset_record_t) + 12u + 1u +
                         (uint32_t)sizeof(wasmos_app_asset_record_t);
    wasmos_app_asset_record_t rec;
    memcpy(&rec, &g_pkg[icon_name - sizeof(rec)], sizeof(rec));
    if (rec.name_len != 8u) {
        return __LINE__;
    }
    memcpy(&g_pkg[icon_name], "../x.svg", 8);
    if (wasmos_wap_asset_at(t, size, count, 1, &a) != WASMOS_ERR_PACKAGE_BAD_ASSETS) {
        return __LINE__;
    }
    build_pkg(&size, &count);
    g_pkg[at] = 0; /* the manifest's format low byte: format 0 */
    if (wasmos_wap_asset_at(t, size, count, 0, &a) != WASMOS_ERR_PACKAGE_BAD_ASSETS) {
        return __LINE__;
    }
    return 0;
}

/* One asset named app.manifest of `size` bytes and `format` in t[]; returns the
 * table's length. */
static uint32_t manifest_table(uint8_t* t, uint16_t format, uint32_t size) {
    wasmos_app_asset_record_t rec = {format, 12u, size};
    memcpy(t, &rec, sizeof(rec));
    memcpy(t + sizeof(rec), WASMOS_APP_MANIFEST_ASSET, 12);
    uint8_t* data = t + sizeof(rec) + 12u;
    /* A text string of size - 3 bytes behind a two-byte length head. */
    data[0] = 0x79;
    data[1] = (uint8_t)((size - 3u) >> 8);
    data[2] = (uint8_t)(size - 3u);
    memset(data + 3, 'a', size - 3u);
    return (uint32_t)sizeof(rec) + 12u + size;
}

static int test_the_manifest_is_found_bounded_and_validated(void) {
    static uint8_t t[WASMOS_APP_MANIFEST_MAX + 64];
    wasmos_cbor_item_t root;
    uint32_t n = manifest_table(t, WASMOS_APP_ASSET_FORMAT_CBOR, WASMOS_APP_MANIFEST_MAX);
    if (wasmos_wap_manifest(t, n, 1, &root) != WASMOS_ERR_NONE ||
        root.len != WASMOS_APP_MANIFEST_MAX) {
        return __LINE__;
    }
    n = manifest_table(t, WASMOS_APP_ASSET_FORMAT_CBOR, WASMOS_APP_MANIFEST_MAX + 1u);
    if (wasmos_wap_manifest(t, n, 1, &root) != WASMOS_ERR_PACKAGE_MANIFEST_TOO_LARGE) {
        return __LINE__;
    }
    n = manifest_table(t, WASMOS_APP_ASSET_FORMAT_SVG, 16u);
    if (wasmos_wap_manifest(t, n, 1, &root) != WASMOS_ERR_PACKAGE_MANIFEST_NOT_CBOR) {
        return __LINE__;
    }
    uint32_t size;
    uint32_t count;
    const uint8_t* pkg = &g_pkg[build_pkg(&size, &count)];
    /* build_pkg's manifest is {} -- valid -- so drop it to test absence. */
    wasmos_wap_asset_t icon;
    if (wasmos_wap_asset_at(pkg, size, count, 1, &icon) != WASMOS_ERR_NONE) {
        return __LINE__;
    }
    uint32_t icon_rec =
        (uint32_t)(icon.name - (const char*)pkg) - (uint32_t)sizeof(wasmos_app_asset_record_t);
    if (wasmos_wap_manifest(pkg + icon_rec, size - icon_rec, 1, &root) !=
        WASMOS_ERR_PACKAGE_NO_ASSET) {
        return __LINE__;
    }
    return 0;
}

static int test_an_asset_range_past_4_gib_is_refused(void) {
    uint32_t size;
    uint32_t count;
    build_pkg(&size, &count);
    wasmos_app_header_t hdr;
    memcpy(&hdr, g_pkg, sizeof(hdr));
    hdr.asset_offset = 0xFFFFFF00u;
    hdr.asset_size = 0x200u;
    memcpy(g_pkg, &hdr, sizeof(hdr));
    wasmos_wap_info_t info;
    if (wasmos_wap_read_header(g_pkg, sizeof(hdr), &info) != WASMOS_ERR_PACKAGE_BAD_HEADER) {
        return __LINE__;
    }
    return 0;
}

static int test_a_repeated_asset_name_is_refused(void) {
    uint8_t t[64];
    uint32_t off = 0;
    for (uint32_t i = 0; i < 2; ++i) {
        wasmos_app_asset_record_t rec = {WASMOS_APP_ASSET_FORMAT_SVG, 5u, 1u};
        memcpy(&t[off], &rec, sizeof(rec));
        off += (uint32_t)sizeof(rec);
        memcpy(&t[off], "a.svg", 5);
        off += 5u;
        t[off++] = 'x';
    }
    wasmos_wap_asset_t a;
    if (wasmos_wap_asset_find(t, off, 2, "a.svg", &a) != WASMOS_ERR_PACKAGE_BAD_ASSETS) {
        return __LINE__;
    }
    return 0;
}

int main(void) {
    static const wasmos_test_case_t cases[] = {
        WASMOS_TEST_CASE(test_rfc_integers_decode),
        WASMOS_TEST_CASE(test_rfc_text_strings_decode),
        WASMOS_TEST_CASE(test_rfc_arrays_maps_and_booleans_decode),
        WASMOS_TEST_CASE(test_rfc_items_outside_the_subset_are_refused),
        WASMOS_TEST_CASE(test_non_deterministic_encodings_are_refused),
        WASMOS_TEST_CASE(test_malformed_input_is_refused),
        WASMOS_TEST_CASE(test_nesting_is_bounded),
        WASMOS_TEST_CASE(test_very_deep_nesting_is_refused),
        WASMOS_TEST_CASE(test_accessors_check_the_type),
        WASMOS_TEST_CASE(test_the_manifest_is_found_bounded_and_validated),
        WASMOS_TEST_CASE(test_an_asset_range_past_4_gib_is_refused),
        WASMOS_TEST_CASE(test_the_packers_manifest_reads_back),
        WASMOS_TEST_CASE(test_the_header_locates_the_assets),
        WASMOS_TEST_CASE(test_the_declared_capabilities_read_as_a_mask),
        WASMOS_TEST_CASE(test_the_record_count_follows_the_header),
        WASMOS_TEST_CASE(test_a_version_15_package_reads_from_its_own_header_length),
        WASMOS_TEST_CASE(test_assets_are_found_by_name_and_index),
        WASMOS_TEST_CASE(test_broken_asset_framing_is_refused),
        WASMOS_TEST_CASE(test_a_repeated_asset_name_is_refused),
    };
    int rc = wasmos_test_run_all(cases, sizeof(cases) / sizeof(cases[0]));
    if (rc == 0) {
        printf("test_wap_meta: ok\n");
    }
    return rc;
}
