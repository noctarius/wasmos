/* Host unit test for the capability table of wasmos_app_parse() and its
 * readers (src/kernel/wasmos_app.c): the table holds as many records as the
 * header's cap_count says, bounded only by the package's bytes; the
 * descriptor keeps a view of them that wasmos_app_cap_next walks in order;
 * wasmos_app_start grants every one; and a cap_count or record the package
 * cannot hold is refused with WASMOS_ERR_PACKAGE_BAD_CAPS, a packed code.
 *
 * wasmos_app.c is compiled in for real with the subsystem registry under it;
 * the runtime start hooks are stubbed (stubs_app_runtime.c). Blobs are built
 * byte by byte in the packer's section order. Each case returns 0 to pass or
 * __LINE__ to fail (test_shuffle.h). */

#include "wasmos_app.h"
#include "wasmos_status.h"

#include <stdint.h>
#include <stdio.h>
#include <string.h>

#include "test_shuffle.h"

extern int stubs_app_wasm_start_rc;

/* Twelve distinct capability names: twelve records, more than any fixed-size
 * table of eight. */
static const char* const k_caps[] = {
    "ipc.basic",
    "console.owner",
    "system.control",
    "svc.control",
    "keyring.admin",
    "apps.install",
    "keymap.set",
    "fs.inspect",
    "sysfs.register",
    "svc.class",
    "spawn.grant",
    "dma.buffer",
};
#define CAPS_N ((uint32_t)(sizeof(k_caps) / sizeof(k_caps[0])))

static uint8_t g_blob[1024];

static uint32_t put(uint32_t off, const void* bytes, uint32_t len) {
    memcpy(&g_blob[off], bytes, len);
    return off + len;
}

/* An unsigned app package "t" with entry "m": the header claims `cap_count`
 * capability records and the first `ncaps` names of k_caps are written, record
 * i with flags i; then one I/O region [0x60, 0x64], a stack and a heap hint,
 * and the payload "\0asm" -- unless `truncate` is set, in which case the blob
 * ends right after the capability records. Returns the blob length. */
static uint32_t build(uint32_t cap_count, uint32_t ncaps, int truncate) {
    wasmos_app_header_t hdr;
    memset(&hdr, 0, sizeof(hdr));
    memcpy(hdr.magic, WASMOS_APP_MAGIC, WASMOS_APP_MAGIC_LEN);
    hdr.version = WASMOS_APP_VERSION;
    hdr.header_size = (uint16_t)sizeof(hdr);
    hdr.flags = WASMOS_APP_FLAG_APP;
    hdr.name_len = 1;
    hdr.entry_len = 1;
    hdr.wasm_size = 4;
    hdr.cap_count = cap_count;
    hdr.region_count = 1;
    hdr.mem_hint_count = 2;
    memcpy(hdr.subsystem_tag, "WASM", 4);

    uint32_t off = put(0, &hdr, sizeof(hdr));
    off = put(off, "t", 1);
    off = put(off, "m", 1);
    for (uint32_t i = 0; i < ncaps; ++i) {
        wasmos_cap_request_t rec = {(uint32_t)strlen(k_caps[i]), i};
        off = put(off, &rec, sizeof(rec));
        off = put(off, k_caps[i], rec.name_len);
    }
    if (truncate) {
        return off;
    }
    wasmos_app_region_t region = {WASMOS_APP_REGION_IO, 0, 0x60, 0x64};
    off = put(off, &region, sizeof(region));
    uint32_t hints[6] = {WASMOS_APP_MEM_HINT_STACK, 3u, 0u, WASMOS_APP_MEM_HINT_HEAP, 5u, 0u};
    off = put(off, hints, sizeof(hints));
    return put(off, "\0asm", 4);
}

static int cap_is(const wasmos_app_cap_request_t* cap, uint32_t i) {
    return cap->name_len == strlen(k_caps[i]) && memcmp(cap->name, k_caps[i], cap->name_len) == 0 &&
           cap->flags == i;
}

/* Twelve records parse, each is read back in order with its name and flags,
 * and the sections after the table land at the right offsets. */
static int test_twelve_records_parse_and_read_back_in_order(void) {
    wasmos_app_desc_t desc;
    if (wasmos_app_parse(g_blob, build(CAPS_N, CAPS_N, 0), &desc) != 0 ||
        desc.cap_count != CAPS_N) {
        return __LINE__;
    }
    uint32_t at = 0;
    wasmos_app_cap_request_t cap;
    for (uint32_t i = 0; i < CAPS_N; ++i) {
        if (!wasmos_app_cap_next(&desc, &at, &cap) || !cap_is(&cap, i)) {
            return __LINE__;
        }
    }
    if (wasmos_app_cap_next(&desc, &at, &cap) || at != desc.cap_records_size) {
        return __LINE__;
    }
    if (desc.region_count != 1 || desc.regions[0].first != 0x60 || desc.regions[0].last != 0x64 ||
        desc.stack_pages_hint != 3 || desc.heap_pages_hint != 5 || desc.wasm_size != 4 ||
        memcmp(desc.wasm_bytes, "\0asm", 4) != 0) {
        return __LINE__;
    }
    return 0;
}

/* A struct copy of a descriptor is another view of the same blob: it reads
 * the same records, and nothing needs releasing. */
static int test_a_descriptor_copy_reads_the_same_records(void) {
    wasmos_app_desc_t desc;
    if (wasmos_app_parse(g_blob, build(CAPS_N, CAPS_N, 0), &desc) != 0) {
        return __LINE__;
    }
    const wasmos_app_desc_t copy = desc;
    uint32_t at = 0;
    uint32_t n = 0;
    wasmos_app_cap_request_t cap;
    while (wasmos_app_cap_next(&copy, &at, &cap)) {
        if (!cap_is(&cap, n++)) {
            return __LINE__;
        }
    }
    return n == CAPS_N ? 0 : __LINE__;
}

/* A package without capabilities has an empty table. */
static int test_no_records_reads_nothing(void) {
    wasmos_app_desc_t desc;
    if (wasmos_app_parse(g_blob, build(0, 0, 0), &desc) != 0 || desc.cap_count != 0 ||
        desc.cap_records != 0 || desc.cap_records_size != 0) {
        return __LINE__;
    }
    uint32_t at = 0;
    wasmos_app_cap_request_t cap;
    return wasmos_app_cap_next(&desc, &at, &cap) ? __LINE__ : 0;
}

/* A cursor whose record would run past the table reads nothing: one 4 bytes
 * before its end, and one far beyond it. */
static int test_a_cursor_past_the_table_reads_nothing(void) {
    wasmos_app_desc_t desc;
    if (wasmos_app_parse(g_blob, build(CAPS_N, CAPS_N, 0), &desc) != 0) {
        return __LINE__;
    }
    uint32_t at = desc.cap_records_size - 4u;
    wasmos_app_cap_request_t cap;
    if (wasmos_app_cap_next(&desc, &at, &cap)) {
        return __LINE__;
    }
    at = 0xFFFFFFF0u;
    return wasmos_app_cap_next(&desc, &at, &cap) ? __LINE__ : 0;
}

/* A cap_count larger than the records the package carries is refused with
 * the packed BAD_CAPS code: one too many where the package ends after the
 * records, one too many where the sections after them would be read as a
 * record (whose name length then runs past the package), and a count no
 * package could hold. */
static int test_a_count_the_package_cannot_hold_is_bad_caps(void) {
    wasmos_app_desc_t desc;
    if (wasmos_app_parse(g_blob, build(CAPS_N + 1u, CAPS_N, 1), &desc) !=
        WASMOS_ERR_PACKAGE_BAD_CAPS) {
        return __LINE__;
    }
    if (wasmos_app_parse(g_blob, build(CAPS_N + 1u, CAPS_N, 0), &desc) !=
        WASMOS_ERR_PACKAGE_BAD_CAPS) {
        return __LINE__;
    }
    if (wasmos_app_parse(g_blob, build(0xFFFFFFFFu, CAPS_N, 0), &desc) !=
        WASMOS_ERR_PACKAGE_BAD_CAPS) {
        return __LINE__;
    }
    return 0;
}

/* A record whose name runs past the package is refused with BAD_CAPS. */
static int test_a_record_name_past_the_package_is_bad_caps(void) {
    uint32_t len = build(CAPS_N, CAPS_N, 1);
    /* The last record's name ends the blob; cut its last byte off. */
    wasmos_app_desc_t desc;
    return wasmos_app_parse(g_blob, len - 1u, &desc) == WASMOS_ERR_PACKAGE_BAD_CAPS ? 0 : __LINE__;
}

/* The granter wasmos_app_start calls: it records the names it is asked for. */
static uint32_t g_granted;
static int g_granted_in_order;

static int record_grant(uint32_t owner_context_id, const uint8_t* name, uint32_t name_len,
                        uint32_t flags, const wasmos_app_grant_ctx_t* ctx) {
    (void)ctx;
    if (owner_context_id != 7u || g_granted >= CAPS_N || name_len != strlen(k_caps[g_granted]) ||
        memcmp(name, k_caps[g_granted], name_len) != 0 || flags != g_granted) {
        g_granted_in_order = 0;
    }
    g_granted++;
    return 0;
}

/* The start grants every one of the twelve records, in package order. */
static int test_the_start_grants_every_record(void) {
    wasmos_app_desc_t desc;
    wasmos_app_instance_t app;
    if (wasmos_app_parse(g_blob, build(CAPS_N, CAPS_N, 0), &desc) != 0) {
        return __LINE__;
    }
    g_granted = 0;
    g_granted_in_order = 1;
    wasmos_app_set_policy_hooks(record_grant);
    stubs_app_wasm_start_rc = 0;
    memset(&app, 0, sizeof(app));
    int rc = wasmos_app_start(&app, &desc, 7u, 0u, WASMOS_APP_TRUST_UNSIGNED, 0, 0u, 0, 0u);
    stubs_app_wasm_start_rc = WASMOS_ERR_APP_START_COMPILE;
    wasmos_app_set_policy_hooks(0);
    if (rc != 0 || !app.active) {
        return __LINE__;
    }
    wasmos_app_stop(&app);
    return g_granted == CAPS_N && g_granted_in_order ? 0 : __LINE__;
}

int main(void) {
    if (wasmos_app_init_subsystems() != 0) {
        printf("test_wasmos_app_caps: subsystem registry did not initialize\n");
        return 1;
    }
    /* Randomized order: a case that leaks state must not be able to make its
     * neighbour pass. Replay a failure with WASMOS_TEST_SEED. */
    static const wasmos_test_case_t cases[] = {
        WASMOS_TEST_CASE(test_twelve_records_parse_and_read_back_in_order),
        WASMOS_TEST_CASE(test_a_descriptor_copy_reads_the_same_records),
        WASMOS_TEST_CASE(test_no_records_reads_nothing),
        WASMOS_TEST_CASE(test_a_cursor_past_the_table_reads_nothing),
        WASMOS_TEST_CASE(test_a_count_the_package_cannot_hold_is_bad_caps),
        WASMOS_TEST_CASE(test_a_record_name_past_the_package_is_bad_caps),
        WASMOS_TEST_CASE(test_the_start_grants_every_record),
    };
    const int groups = (int)(sizeof(cases) / sizeof(cases[0]));
    if (wasmos_test_run_all(cases, groups) != 0) {
        return 1;
    }
    printf("test_wasmos_app_caps: %d groups passed\n", groups);
    return 0;
}
