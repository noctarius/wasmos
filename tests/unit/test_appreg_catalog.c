/* test_appreg_catalog.c - the app registry's reader of the build's app catalog
 * (src/services/appreg/appreg_catalog.c; the payload layout is
 * src/drivers/include/wasmos_signed_file_format.h).
 *
 * The payload has been verified by the time the registry parses it, but the
 * reader still bounds everything: a length that runs past the payload, a count
 * or prefix over the format's limits, paths out of order or outside the
 * directories, and trailing bytes are all refused as appreg.BAD_CATALOG, and
 * nothing is read past the payload: every case parses a heap copy of exactly
 * the payload's size. */

#include "appreg_catalog.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "test_shuffle.h"
#include "wasmos_driver_abi.h"
#include "wasmos_signed_file_format.h"

static uint8_t g_buf[4096];
static uint32_t g_len;

static void put(const void* p, uint32_t n) {
    memcpy(g_buf + g_len, p, n);
    g_len += n;
}

static void header(uint32_t dirs, uint32_t entries) {
    wasmos_app_catalog_header_t h = {WASMOS_APP_CATALOG_VERSION, dirs, entries, 0};
    g_len = 0;
    put(&h, sizeof(h));
}

static void dir(const char* d) {
    const uint16_t n = (uint16_t)strlen(d);
    put(&n, sizeof(n));
    put(d, n);
}

/* Offset of the entry record just written, for the cases that alter it. */
static uint32_t entry(const char* path, uint32_t trust, const char* prefix) {
    wasmos_app_catalog_entry_t e;
    memset(&e, 0, sizeof(e));
    e.path_len = (uint16_t)strlen(path);
    e.size = 1000u;
    e.trust = trust;
    memset(e.key_id, 0xAB, sizeof(e.key_id));
    e.prefix_len = (uint32_t)strlen(prefix);
    const uint32_t at = g_len;
    put(&e, sizeof(e));
    put(path, e.path_len);
    put(prefix, e.prefix_len);
    return at;
}

/* The catalog the cases start from: two directories, three entries. */
static void valid(void) {
    header(2, 3);
    dir("/wasmos/apps");
    dir("/wasmos/system/utils");
    entry("/wasmos/apps/a.wap", APP_TRUST_SYSTEM, "PREFIX-A");
    entry("/wasmos/apps/b.wap", APP_TRUST_UNSIGNED, "");
    entry("/wasmos/system/utils/c.wap", APP_TRUST_PUBLISHER, "C");
}

/* Parse g_buf's first `len` bytes from a heap copy of exactly that size. */
static int32_t parse_len(appreg_catalog_t* c, uint32_t len) {
    uint8_t* copy = (uint8_t*)malloc(len ? len : 1u);
    if (!copy)
        return WASMOS_NOMEM;
    memcpy(copy, g_buf, len);
    const int32_t rc = appreg_catalog_parse(c, copy, len);
    if (rc != WASMOS_ERR_NONE)
        free(copy);
    return rc;
}

static int32_t parse(appreg_catalog_t* c) {
    return parse_len(c, g_len);
}

static int test_a_valid_catalog_is_read_and_looked_up(void) {
    appreg_catalog_t c;
    valid();
    if (parse(&c) != WASMOS_ERR_NONE || c.dir_count != 2u || c.entry_count != 3u)
        return __LINE__;
    const appreg_catalog_entry_t* a = appreg_catalog_find(&c, "/wasmos/apps/a.wap");
    const appreg_catalog_entry_t* b = appreg_catalog_find(&c, "/wasmos/apps/b.wap");
    const appreg_catalog_entry_t* u = appreg_catalog_find(&c, "/wasmos/system/utils/c.wap");
    if (!a || a->trust != APP_TRUST_SYSTEM || a->size != 1000u || a->prefix_len != 8u ||
        memcmp(a->prefix, "PREFIX-A", 8) != 0 || a->key_id[0] != 0xABu)
        return __LINE__;
    if (!b || b->trust != APP_TRUST_UNSIGNED || b->prefix_len != 0u)
        return __LINE__;
    if (!u || u->trust != APP_TRUST_PUBLISHER || u->prefix_len != 1u)
        return __LINE__;
    /* Not in it: another name, a prefix of a name, a name it is a prefix of. */
    if (appreg_catalog_find(&c, "/wasmos/apps/z.wap") ||
        appreg_catalog_find(&c, "/wasmos/apps/a.wa") ||
        appreg_catalog_find(&c, "/wasmos/apps/a.wapx") ||
        appreg_catalog_find(&c, "/user/apps/a.wap"))
        return __LINE__;
    appreg_catalog_clear(&c);
    if (c.entry_count != 0u || appreg_catalog_find(&c, "/wasmos/apps/a.wap"))
        return __LINE__;
    return 0;
}

static int test_an_empty_catalog_is_valid(void) {
    appreg_catalog_t c;
    header(0, 0);
    if (parse(&c) != WASMOS_ERR_NONE || c.entry_count != 0u)
        return __LINE__;
    appreg_catalog_clear(&c);
    return 0;
}

static int test_every_truncation_is_refused(void) {
    appreg_catalog_t c;
    valid();
    for (uint32_t len = 0; len < g_len; ++len)
        if (parse_len(&c, len) != WASMOS_ERR_APPREG_BAD_CATALOG)
            return __LINE__;
    return 0;
}

static int test_bytes_after_the_last_entry_are_refused(void) {
    appreg_catalog_t c;
    valid();
    g_buf[g_len++] = 0;
    return parse(&c) == WASMOS_ERR_APPREG_BAD_CATALOG ? 0 : __LINE__;
}

static int test_counts_past_the_limits_are_refused(void) {
    appreg_catalog_t c;
    valid();
    wasmos_app_catalog_header_t h;
    memcpy(&h, g_buf, sizeof(h));
    h.dir_count = WASMOS_APP_CATALOG_MAX_DIRS + 1u;
    memcpy(g_buf, &h, sizeof(h));
    if (parse(&c) != WASMOS_ERR_APPREG_BAD_CATALOG)
        return __LINE__;
    h.dir_count = 2u;
    h.entry_count = WASMOS_APP_CATALOG_MAX_ENTRIES + 1u;
    memcpy(g_buf, &h, sizeof(h));
    if (parse(&c) != WASMOS_ERR_APPREG_BAD_CATALOG)
        return __LINE__;
    /* A count within the limits that the bytes do not hold. */
    h.entry_count = 4u;
    memcpy(g_buf, &h, sizeof(h));
    if (parse(&c) != WASMOS_ERR_APPREG_BAD_CATALOG)
        return __LINE__;
    h.entry_count = 3u;
    h.version = 2u;
    memcpy(g_buf, &h, sizeof(h));
    if (parse(&c) != WASMOS_ERR_APPREG_BAD_CATALOG)
        return __LINE__;
    h.version = WASMOS_APP_CATALOG_VERSION;
    h.reserved0 = 1u;
    memcpy(g_buf, &h, sizeof(h));
    return parse(&c) == WASMOS_ERR_APPREG_BAD_CATALOG ? 0 : __LINE__;
}

static int test_lengths_past_the_payload_are_refused(void) {
    appreg_catalog_t c;
    header(1, 1);
    dir("/wasmos/apps");
    const uint32_t at = entry("/wasmos/apps/a.wap", APP_TRUST_SYSTEM, "P");
    wasmos_app_catalog_entry_t e;
    memcpy(&e, g_buf + at, sizeof(e));
    e.prefix_len = 0x7FFFFFF0u; /* within no payload, and past the prefix limit */
    memcpy(g_buf + at, &e, sizeof(e));
    if (parse(&c) != WASMOS_ERR_APPREG_BAD_CATALOG)
        return __LINE__;
    e.prefix_len = 2u; /* one byte more than there is */
    memcpy(g_buf + at, &e, sizeof(e));
    if (parse(&c) != WASMOS_ERR_APPREG_BAD_CATALOG)
        return __LINE__;
    e.prefix_len = 1u;
    e.path_len = 0xFFFFu;
    memcpy(g_buf + at, &e, sizeof(e));
    if (parse(&c) != WASMOS_ERR_APPREG_BAD_CATALOG)
        return __LINE__;
    /* A directory length past the payload. */
    header(1, 0);
    const uint16_t n = 200;
    put(&n, sizeof(n));
    put("/boot", 5);
    return parse(&c) == WASMOS_ERR_APPREG_BAD_CATALOG ? 0 : __LINE__;
}

static int test_a_prefix_past_the_limit_is_refused(void) {
    appreg_catalog_t c;
    header(1, 1);
    dir("/wasmos/apps");
    const uint32_t at = entry("/wasmos/apps/a.wap", APP_TRUST_SYSTEM, "");
    wasmos_app_catalog_entry_t e;
    memcpy(&e, g_buf + at, sizeof(e));
    e.prefix_len = WASMOS_APP_CATALOG_MAX_PREFIX + 1u;
    memcpy(g_buf + at, &e, sizeof(e));
    return parse_len(&c, g_len) == WASMOS_ERR_APPREG_BAD_CATALOG ? 0 : __LINE__;
}

static int test_paths_out_of_order_or_outside_the_directories_are_refused(void) {
    appreg_catalog_t c;
    header(1, 2);
    dir("/wasmos/apps");
    entry("/wasmos/apps/b.wap", APP_TRUST_SYSTEM, "");
    entry("/wasmos/apps/a.wap", APP_TRUST_SYSTEM, "");
    if (parse(&c) != WASMOS_ERR_APPREG_BAD_CATALOG)
        return __LINE__;
    header(1, 2);
    dir("/wasmos/apps");
    entry("/wasmos/apps/a.wap", APP_TRUST_SYSTEM, "");
    entry("/wasmos/apps/a.wap", APP_TRUST_SYSTEM, "");
    if (parse(&c) != WASMOS_ERR_APPREG_BAD_CATALOG)
        return __LINE__;
    static const char* const outside[] = {
        "/wasmos/examples/a.wap",
        "/wasmos/apps/sub/a.wap",
        "/wasmos/apps/",
        "/wasmos/appsx/a.wap",
        "boot/apps/a.wap",
    };
    for (uint32_t i = 0; i < sizeof(outside) / sizeof(outside[0]); ++i) {
        header(1, 1);
        dir("/wasmos/apps");
        entry(outside[i], APP_TRUST_SYSTEM, "");
        if (parse(&c) != WASMOS_ERR_APPREG_BAD_CATALOG)
            return __LINE__;
    }
    /* A directory that is not absolute or ends in '/'. */
    static const char* const bad_dirs[] = {"wasmos/apps", "/wasmos/apps/", "/"};
    for (uint32_t i = 0; i < sizeof(bad_dirs) / sizeof(bad_dirs[0]); ++i) {
        header(1, 0);
        dir(bad_dirs[i]);
        if (parse(&c) != WASMOS_ERR_APPREG_BAD_CATALOG)
            return __LINE__;
    }
    return 0;
}

static int test_an_unknown_trust_or_reserved_bits_are_refused(void) {
    appreg_catalog_t c;
    header(1, 1);
    dir("/wasmos/apps");
    entry("/wasmos/apps/a.wap", APP_TRUST_ALLOWED, "");
    if (parse(&c) != WASMOS_ERR_APPREG_BAD_CATALOG)
        return __LINE__;
    header(1, 1);
    dir("/wasmos/apps");
    const uint32_t at = entry("/wasmos/apps/a.wap", APP_TRUST_SYSTEM, "");
    wasmos_app_catalog_entry_t e;
    memcpy(&e, g_buf + at, sizeof(e));
    e.reserved0 = 1u;
    memcpy(g_buf + at, &e, sizeof(e));
    return parse(&c) == WASMOS_ERR_APPREG_BAD_CATALOG ? 0 : __LINE__;
}

int main(void) {
    static const wasmos_test_case_t cases[] = {
        WASMOS_TEST_CASE(test_a_valid_catalog_is_read_and_looked_up),
        WASMOS_TEST_CASE(test_an_empty_catalog_is_valid),
        WASMOS_TEST_CASE(test_every_truncation_is_refused),
        WASMOS_TEST_CASE(test_bytes_after_the_last_entry_are_refused),
        WASMOS_TEST_CASE(test_counts_past_the_limits_are_refused),
        WASMOS_TEST_CASE(test_lengths_past_the_payload_are_refused),
        WASMOS_TEST_CASE(test_a_prefix_past_the_limit_is_refused),
        WASMOS_TEST_CASE(test_paths_out_of_order_or_outside_the_directories_are_refused),
        WASMOS_TEST_CASE(test_an_unknown_trust_or_reserved_bits_are_refused),
    };
    const int groups = (int)(sizeof(cases) / sizeof(cases[0]));
    if (wasmos_test_run_all(cases, groups) != 0)
        return 1;
    printf("test_appreg_catalog: %d groups passed\n", groups);
    return 0;
}
