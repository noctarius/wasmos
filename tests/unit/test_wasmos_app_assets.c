/* Host unit test for the .wap asset table (v14) in wasmos_app_parse()
 * (src/kernel/wasmos_app.c): the named blobs a package carries for whoever
 * presents it -- its app manifest, its icons. The kernel validates the table's
 * framing and keeps a pointer to it; it never reads an asset's bytes. The
 * signature covers the table like every other byte.
 *
 * wasmos_app.c is compiled in for real with the subsystem registry under it;
 * the runtime start hooks are stubbed (stubs_app_runtime.c). Blobs are built
 * byte by byte in the packer's section order. Each case returns 0 to pass or
 * __LINE__ to fail (test_shuffle.h). */

#include "wasmos_app.h"

#include <stdint.h>
#include <stdio.h>
#include <string.h>

#include "monocypher.h"
#include "monocypher-ed25519.h"
#include "test_shuffle.h"

#define SIG_RECORD_LEN (WASMOS_APP_SIG_HEAD_LEN + WASMOS_APP_SIG_ED25519_LEN)

typedef struct {
    uint16_t format;
    const char* name;
    const char* data;
} test_asset_t;

static uint8_t g_blob[8192];

static uint32_t put(uint32_t off, const void* bytes, uint32_t len) {
    memcpy(&g_blob[off], bytes, len);
    return off + len;
}

/* Where the asset table of a build() package starts: header, name "t", entry
 * "m", two mem hints. */
#define ASSET_OFFSET ((uint32_t)sizeof(wasmos_app_header_t) + 2u + 24u)

/* Serializes `n` assets at g_blob[off] and returns the table's length. */
static uint32_t put_assets(uint32_t off, const test_asset_t* a, uint32_t n) {
    uint32_t start = off;
    for (uint32_t i = 0; i < n; ++i) {
        wasmos_app_asset_record_t rec;
        rec.format = a[i].format;
        rec.name_len = (uint16_t)strlen(a[i].name);
        rec.size = (uint32_t)strlen(a[i].data);
        off = put(off, &rec, sizeof(rec));
        off = put(off, a[i].name, rec.name_len);
        off = put(off, a[i].data, rec.size);
    }
    return off - start;
}

/* Builds an app package carrying `n` assets and returns its length. The header's
 * asset fields are the true ones; a case corrupts them afterwards through
 * set_header(). */
static uint32_t build(const test_asset_t* assets, uint32_t n) {
    wasmos_app_header_t hdr;
    memset(&hdr, 0, sizeof(hdr));
    memcpy(hdr.magic, WASMOS_APP_MAGIC, WASMOS_APP_MAGIC_LEN);
    hdr.version = WASMOS_APP_VERSION;
    hdr.header_size = (uint16_t)sizeof(hdr);
    hdr.flags = WASMOS_APP_FLAG_APP | WASMOS_APP_FLAG_WANTS_GUI;
    hdr.name_len = 1;
    hdr.entry_len = 1;
    hdr.wasm_size = 4;
    hdr.mem_hint_count = 2;
    memcpy(hdr.subsystem_tag, "WASM", 4);

    uint32_t off = sizeof(hdr);
    off = put(off, "t", 1);
    off = put(off, "m", 1);
    uint32_t hints[6] = {WASMOS_APP_MEM_HINT_STACK, 3u, 0u, WASMOS_APP_MEM_HINT_HEAP, 5u, 0u};
    off = put(off, hints, sizeof(hints));
    uint32_t size = put_assets(off, assets, n);
    if (n != 0u) {
        hdr.asset_count = n;
        hdr.asset_offset = off;
        hdr.asset_size = size;
    }
    off += size;
    off = put(off, "\0asm", 4);
    memcpy(g_blob, &hdr, sizeof(hdr));
    return off;
}

static wasmos_app_header_t* header(void) {
    return (wasmos_app_header_t*)g_blob;
}

static const test_asset_t k_two[] = {
    {WASMOS_APP_ASSET_FORMAT_CBOR, WASMOS_APP_MANIFEST_ASSET, "\xa0"},
    {WASMOS_APP_ASSET_FORMAT_SVG, "icon.svg", "<svg/>"},
};

static int refused(uint32_t len) {
    wasmos_app_desc_t desc;
    return wasmos_app_parse(g_blob, len, &desc) != 0;
}

static int test_a_package_without_assets_parses(void) {
    wasmos_app_desc_t desc;
    uint32_t len = build(NULL, 0);
    if (wasmos_app_parse(g_blob, len, &desc) != 0 || desc.assets != NULL ||
        desc.asset_count != 0u || desc.asset_size != 0u || desc.wasm_size != 4u ||
        memcmp(desc.wasm_bytes, "\0asm", 4) != 0) {
        return __LINE__;
    }
    return 0;
}

static int test_assets_are_kept_and_the_payload_follows_them(void) {
    wasmos_app_desc_t desc;
    uint32_t len = build(k_two, 2);
    if (wasmos_app_parse(g_blob, len, &desc) != 0) {
        return __LINE__;
    }
    if (desc.assets != &g_blob[ASSET_OFFSET] || desc.asset_count != 2u ||
        desc.asset_size != header()->asset_size || desc.wasm_size != 4u ||
        memcmp(desc.wasm_bytes, "\0asm", 4) != 0 ||
        (desc.flags & WASMOS_APP_FLAG_WANTS_GUI) == 0u || desc.stack_pages_hint != 3u ||
        desc.heap_pages_hint != 5u) {
        return __LINE__;
    }
    return 0;
}

/* The header's offset is what lets a reader skip the walk, so it must name
 * exactly where the walk ends. */
static int test_an_offset_that_disagrees_with_the_walk_is_refused(void) {
    uint32_t len = build(k_two, 2);
    header()->asset_offset += 1u;
    if (!refused(len)) {
        return __LINE__;
    }
    build(k_two, 2);
    header()->asset_offset -= 1u;
    if (!refused(len)) {
        return __LINE__;
    }
    return 0;
}

static int test_a_size_the_records_do_not_fill_is_refused(void) {
    /* Larger than the records: the table would swallow the payload's head. */
    uint32_t len = build(k_two, 2);
    header()->asset_size += 4u;
    if (!refused(len)) {
        return __LINE__;
    }
    /* Smaller than the records: the last record runs out of the table. */
    build(k_two, 2);
    header()->asset_size -= 1u;
    if (!refused(len)) {
        return __LINE__;
    }
    /* A count above the records present. */
    build(k_two, 2);
    header()->asset_count = 3u;
    if (!refused(len)) {
        return __LINE__;
    }
    return 0;
}

static int test_inconsistent_empty_fields_are_refused(void) {
    uint32_t len = build(NULL, 0);
    header()->asset_offset = ASSET_OFFSET;
    if (!refused(len)) {
        return __LINE__;
    }
    build(NULL, 0);
    header()->asset_size = 4u;
    if (!refused(len)) {
        return __LINE__;
    }
    build(NULL, 0);
    header()->asset_count = 1u;
    if (!refused(len)) {
        return __LINE__;
    }
    return 0;
}

static int test_counts_and_sizes_over_the_bounds_are_refused(void) {
    uint32_t len = build(k_two, 2);
    header()->asset_count = WASMOS_APP_MAX_ASSETS + 1u;
    if (!refused(len)) {
        return __LINE__;
    }
    build(k_two, 2);
    header()->asset_size = WASMOS_APP_MAX_ASSET_BYTES + 1u;
    if (!refused(len)) {
        return __LINE__;
    }
    return 0;
}

static int test_a_repeated_name_is_refused(void) {
    const test_asset_t twice[] = {
        {WASMOS_APP_ASSET_FORMAT_SVG, "icon.svg", "<svg/>"},
        {WASMOS_APP_ASSET_FORMAT_TVG, "icon.svg", "tvg"},
    };
    if (!refused(build(twice, 2))) {
        return __LINE__;
    }
    return 0;
}

static int test_malformed_names_and_zero_formats_are_refused(void) {
    static const char too_long[] =
        "0123456789012345678901234567890123456789012345678901234567890123"; /* 64 */
    const test_asset_t bad[][1] = {
        {{WASMOS_APP_ASSET_FORMAT_SVG, ".hidden", "x"}},
        {{WASMOS_APP_ASSET_FORMAT_SVG, "a/b.svg", "x"}},
        {{WASMOS_APP_ASSET_FORMAT_SVG, "a b", "x"}},
        {{WASMOS_APP_ASSET_FORMAT_SVG, "", "x"}},
        {{WASMOS_APP_ASSET_FORMAT_SVG, too_long, "x"}},
        {{0u, "icon.svg", "x"}},
    };
    for (uint32_t i = 0; i < sizeof(bad) / sizeof(bad[0]); ++i) {
        if (!refused(build(bad[i], 1))) {
            printf("case %u parsed\n", i);
            return __LINE__;
        }
    }
    /* The longest valid name is accepted, and a format the kernel does not know
     * is not refused: the kernel never interprets an asset. */
    const test_asset_t ok[] = {{0x7777u, too_long + 1, "x"}};
    if (refused(build(ok, 1))) {
        return __LINE__;
    }
    return 0;
}

/* Sign the package build() left in g_blob with the test system key, as the packer
 * does (see test_wasmos_app_aot.c for the key ids). */
static uint32_t sign_blob(uint32_t len) {
    static const uint8_t key_id[WASMOS_APP_SIG_KEY_ID_LEN] = {0x40,
                                                              0x2d,
                                                              0x8a,
                                                              0xb0,
                                                              0x0f,
                                                              0xef,
                                                              0xe6,
                                                              0xc9,
                                                              0x01,
                                                              0x52,
                                                              0x29,
                                                              0x75,
                                                              0xbd,
                                                              0xd2,
                                                              0xfd,
                                                              0xda};
    uint8_t seed[32];
    uint8_t secret[64];
    uint8_t pub[32];
    for (uint32_t i = 0; i < 32; ++i) {
        seed[i] = (uint8_t)i;
    }
    crypto_ed25519_key_pair(secret, pub, seed);
    header()->signature_size = SIG_RECORD_LEN;
    uint16_t head[2] = {WASMOS_APP_SIG_ALG_ED25519, WASMOS_APP_SIG_ED25519_LEN};
    memcpy(&g_blob[len], head, sizeof(head));
    memcpy(&g_blob[len + 4u], key_id, WASMOS_APP_SIG_KEY_ID_LEN);
    crypto_ed25519_sign(&g_blob[len + WASMOS_APP_SIG_HEAD_LEN], secret, g_blob, len);
    return len + SIG_RECORD_LEN;
}

/* An asset is signed like the code: an icon or a display name changed after
 * signing makes the package one no trusted key vouches for. */
static int test_the_signature_covers_the_assets(void) {
    wasmos_app_desc_t desc;
    uint32_t len = sign_blob(build(k_two, 2));
    if (wasmos_app_parse(g_blob, len, &desc) != 0 ||
        wasmos_app_trust(&desc) != WASMOS_APP_TRUST_SYSTEM) {
        return __LINE__;
    }
    /* The last byte of the icon's data. */
    g_blob[ASSET_OFFSET + header()->asset_size - 1u] ^= 0x01u;
    if (wasmos_app_parse(g_blob, len, &desc) != 0 ||
        wasmos_app_trust(&desc) != WASMOS_APP_TRUST_INVALID) {
        return __LINE__;
    }
    return 0;
}

/* wasmos_app_asset_find: what PROC_IPC_APP_ASSET hands on. An asset is found
 * by its exact name, its format and bytes pointing into the blob; a name it
 * does not carry, a prefix of one, and a package without assets find none. */
static int test_an_asset_is_found_by_its_exact_name(void) {
    wasmos_app_desc_t desc;
    wasmos_app_asset_view_t view;
    uint32_t len = build(k_two, 2);
    if (wasmos_app_parse(g_blob, len, &desc) != 0) {
        return __LINE__;
    }
    for (uint32_t i = 0; i < 2u; ++i) {
        const uint32_t n = (uint32_t)strlen(k_two[i].name);
        memset(&view, 0, sizeof(view));
        if (wasmos_app_asset_find(&desc, k_two[i].name, n, &view) != 0 ||
            view.format != k_two[i].format || view.size != strlen(k_two[i].data) ||
            view.data < g_blob || view.data + view.size > g_blob + len ||
            memcmp(view.data, k_two[i].data, view.size) != 0) {
            return __LINE__;
        }
    }
    if (wasmos_app_asset_find(&desc, "missing", 7, &view) == 0 ||
        wasmos_app_asset_find(&desc, k_two[0].name, (uint32_t)strlen(k_two[0].name) - 1u, &view) ==
            0 ||
        wasmos_app_asset_find(&desc, k_two[0].name, 0, &view) == 0) {
        return __LINE__;
    }
    /* First, middle (empty) and last of three, one a prefix of another. */
    static const test_asset_t three[] = {
        {WASMOS_APP_ASSET_FORMAT_SVG, "icon", "<svg/>"},
        {WASMOS_APP_ASSET_FORMAT_CBOR, "empty", ""},
        {WASMOS_APP_ASSET_FORMAT_TVG, "icon.tvg", "rV"},
    };
    len = build(three, 3);
    if (wasmos_app_parse(g_blob, len, &desc) != 0) {
        return __LINE__;
    }
    for (uint32_t i = 0; i < 3u; ++i) {
        const uint32_t n = (uint32_t)strlen(three[i].name);
        if (wasmos_app_asset_find(&desc, three[i].name, n, &view) != 0 ||
            view.format != three[i].format || view.size != strlen(three[i].data) ||
            memcmp(view.data, three[i].data, view.size) != 0) {
            return __LINE__;
        }
    }
    len = build(NULL, 0);
    if (wasmos_app_parse(g_blob, len, &desc) != 0 ||
        wasmos_app_asset_find(&desc, k_two[0].name, (uint32_t)strlen(k_two[0].name), &view) == 0) {
        return __LINE__;
    }
    return 0;
}

int main(void) {
    static const wasmos_test_case_t cases[] = {
        WASMOS_TEST_CASE(test_a_package_without_assets_parses),
        WASMOS_TEST_CASE(test_assets_are_kept_and_the_payload_follows_them),
        WASMOS_TEST_CASE(test_an_offset_that_disagrees_with_the_walk_is_refused),
        WASMOS_TEST_CASE(test_a_size_the_records_do_not_fill_is_refused),
        WASMOS_TEST_CASE(test_inconsistent_empty_fields_are_refused),
        WASMOS_TEST_CASE(test_counts_and_sizes_over_the_bounds_are_refused),
        WASMOS_TEST_CASE(test_a_repeated_name_is_refused),
        WASMOS_TEST_CASE(test_malformed_names_and_zero_formats_are_refused),
        WASMOS_TEST_CASE(test_the_signature_covers_the_assets),
        WASMOS_TEST_CASE(test_an_asset_is_found_by_its_exact_name),
    };
    int rc = wasmos_test_run_all(cases, sizeof(cases) / sizeof(cases[0]));
    if (rc == 0) {
        printf("test_wasmos_app_assets: ok\n");
    }
    return rc;
}
