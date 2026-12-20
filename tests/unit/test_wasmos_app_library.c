/* Host unit test for library packages in wasmos_app_parse()
 * (src/kernel/wasmos_app.c): WASMOS_APP_FLAG_LIBRARY is a package kind of its
 * own that requests nothing of a spawner (wasmos_wap_format.h;
 * docs/architecture/41-dynamic-libraries.md, "Library Packages").
 *
 * Blobs are built byte by byte in the packer's section order. Each case returns
 * 0 to pass or __LINE__ to fail (test_shuffle.h). */

#include "wasmos_app.h"

#include <stdint.h>
#include <stdio.h>
#include <string.h>

#include "test_shuffle.h"

static uint8_t g_blob[1024];

static uint32_t put(uint32_t off, const void* bytes, uint32_t len) {
    memcpy(&g_blob[off], bytes, len);
    return off + len;
}

/* A package "libt.wlp" with header flags `flags`, entry `entry` ("" for none),
 * `caps` capability requests named "ipc.basic", no regions, then the payload
 * "\0asm". Returns the blob length. */
static uint32_t build(uint32_t flags, const char* entry, uint32_t caps) {
    wasmos_app_header_t hdr;
    memset(&hdr, 0, sizeof(hdr));
    memcpy(hdr.magic, "WASMOSAP", 8);
    hdr.version = WASMOS_APP_VERSION;
    hdr.header_size = (uint16_t)sizeof(hdr);
    hdr.flags = flags;
    hdr.name_len = 8;
    hdr.entry_len = (uint32_t)strlen(entry);
    hdr.wasm_size = 4;
    hdr.cap_count = caps;
    memcpy(hdr.subsystem_tag, "WASM", 4);

    uint32_t off = put(0, &hdr, sizeof(hdr));
    off = put(off, "libt.wlp", 8);
    off = put(off, entry, (uint32_t)strlen(entry));
    for (uint32_t i = 0; i < caps; ++i) {
        uint32_t cap[2] = {9u, 0u};
        off = put(off, cap, sizeof(cap));
        off = put(off, "ipc.basic", 9);
    }
    off = put(off, "\0asm", 4);
    return off;
}

static int parses(uint32_t len) {
    wasmos_app_desc_t desc;
    return wasmos_app_parse(g_blob, len, &desc) == 0;
}

static int test_a_library_package_parses(void) {
    uint32_t len = build(WASMOS_APP_FLAG_LIBRARY, "", 0);
    wasmos_app_desc_t desc;
    if (wasmos_app_parse(g_blob, len, &desc) != 0) {
        return __LINE__;
    }
    if ((desc.flags & WASMOS_APP_FLAG_LIBRARY) == 0u || desc.entry_len != 0u) {
        return __LINE__;
    }
    if (desc.wasm_size != 4 || memcmp(desc.wasm_bytes, "\0asm", 4) != 0) {
        return __LINE__;
    }
    return 0;
}

static int test_a_library_is_no_other_kind(void) {
    static const uint32_t others[] = {
        WASMOS_APP_FLAG_APP, WASMOS_APP_FLAG_SERVICE, WASMOS_APP_FLAG_DRIVER};
    for (uint32_t i = 0; i < sizeof(others) / sizeof(others[0]); ++i) {
        if (parses(build(WASMOS_APP_FLAG_LIBRARY | others[i], "", 0))) {
            return __LINE__;
        }
    }
    return 0;
}

static int test_a_library_requests_nothing_of_a_spawner(void) {
    static const uint32_t requests[] = {WASMOS_APP_FLAG_NATIVE,
                                        WASMOS_APP_FLAG_NEEDS_PRIV,
                                        WASMOS_APP_FLAG_STORAGE_BOOTSTRAP,
                                        WASMOS_APP_FLAG_WANTS_TTY,
                                        WASMOS_APP_FLAG_WANTS_GUI};
    for (uint32_t i = 0; i < sizeof(requests) / sizeof(requests[0]); ++i) {
        if (parses(build(WASMOS_APP_FLAG_LIBRARY | requests[i], "", 0))) {
            return __LINE__;
        }
    }
    if (parses(build(WASMOS_APP_FLAG_LIBRARY, "", 1))) {
        return __LINE__;
    }
    return 0;
}

static int test_a_library_has_no_entry(void) {
    if (parses(build(WASMOS_APP_FLAG_LIBRARY, "wasmos_main", 0))) {
        return __LINE__;
    }
    /* The same package as an application, with its entry, still parses. */
    if (!parses(build(WASMOS_APP_FLAG_APP, "wasmos_main", 1))) {
        return __LINE__;
    }
    return 0;
}

int main(void) {
    static const wasmos_test_case_t cases[] = {
        WASMOS_TEST_CASE(test_a_library_package_parses),
        WASMOS_TEST_CASE(test_a_library_is_no_other_kind),
        WASMOS_TEST_CASE(test_a_library_requests_nothing_of_a_spawner),
        WASMOS_TEST_CASE(test_a_library_has_no_entry),
    };
    int failures = wasmos_test_run_all(cases, (int)(sizeof(cases) / sizeof(cases[0])));
    if (failures != 0) {
        return 1;
    }
    printf("test_wasmos_app_library: ok\n");
    return 0;
}
