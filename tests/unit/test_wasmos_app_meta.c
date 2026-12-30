/* Host unit test for the readers of a package's capability table outside the
 * parser (src/kernel/wasmos_app_meta.c): the device manager's DEVMGR_CAP_* mask
 * (wasmos_app_driver_cap_flags), the DMA budget the process manager reports
 * (wasmos_app_dma_budget_pages, pm_module_meta_fill), and the spawn-time checks
 * that every record can be granted (wasmos_app_caps_grant_check) and lies within
 * a spawner's limit (wasmos_app_caps_limit_check). Each reads every record of a
 * table longer than any fixed-size table of eight.
 *
 * wasmos_app.c and wasmos_app_meta.c are compiled in for real; the runtime
 * start hooks are stubbed (stubs_app_runtime.c), and so are the two per-name
 * decisions of capability.c the checks apply to each record (below), since
 * capability.c builds against a different header set. Blobs are built byte by
 * byte in the packer's section order. Each case returns 0 to pass or __LINE__
 * to fail (test_shuffle.h). */

#include "capability.h"
#include "wasmos_app.h"
#include "wasmos_app_meta.h"
#include "wasmos_cap_names.h"
#include "wasmos_driver_abi.h"

#include <stdint.h>
#include <stdio.h>
#include <string.h>

#include "test_shuffle.h"

static int is_basic(const uint8_t* name, uint32_t name_len) {
    return name_len == 9u && memcmp(name, "ipc.basic", 9) == 0;
}

/* capability_manifest_name_check for a system-signed image: ipc.basic is
 * granted, a name that is no kind is UNKNOWN, and a kind is granted when the
 * requester holds it or spawn.grant. */
int capability_manifest_name_check(const uint8_t* name, uint32_t name_len, uint32_t image_trust,
                                   uint32_t requester_mask) {
    (void)image_trust;
    if (is_basic(name, name_len)) {
        return CAPABILITY_GRANT_OK;
    }
    const int32_t kind = wasmos_cap_kind_from_name((const char*)name, name_len);
    if (kind < 0) {
        return CAPABILITY_GRANT_UNKNOWN;
    }
    return (requester_mask & ((1u << (uint32_t)kind) | (1u << WASMOS_CAP_SPAWN_GRANT))) != 0u
               ? CAPABILITY_GRANT_OK
               : CAPABILITY_GRANT_REQUESTER;
}

/* capability_manifest_name_limit_check, as capability.c decides it. */
int capability_manifest_name_limit_check(const uint8_t* name, uint32_t name_len, uint32_t limit) {
    if (is_basic(name, name_len)) {
        return CAPABILITY_GRANT_OK;
    }
    const int32_t kind = wasmos_cap_kind_from_name((const char*)name, name_len);
    if (kind < 0) {
        return CAPABILITY_GRANT_UNKNOWN;
    }
    return (limit & (1u << (uint32_t)kind)) != 0u ? CAPABILITY_GRANT_OK
                                                   : CAPABILITY_GRANT_OVER_LIMIT;
}

/* wasmos_app_meta.c matches names with this; the kernel's definition lives in
 * libc.c, which a host binary cannot link. 1 only when the lengths match. */
int str_eq_bytes(const uint8_t* bytes, size_t bytes_len, const char* lit) {
    size_t i = 0;
    if (!bytes || !lit) {
        return 0;
    }
    while (lit[i]) {
        if (i >= bytes_len || bytes[i] != (uint8_t)lit[i]) {
            return 0;
        }
        i++;
    }
    return i == bytes_len;
}

/* Twelve capability records; record i carries flags i, so the twelfth,
 * dma.buffer, declares a budget of 11 pages. */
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

/* An unsigned driver package "t" with entry "m" declaring the `n` capability
 * records `names` with flags `flags`, a stack and a heap hint, and the payload
 * "\0asm". Returns the blob length. */
static uint32_t build(const char* const* names, const uint32_t* flags, uint32_t n) {
    wasmos_app_header_t hdr;
    memset(&hdr, 0, sizeof(hdr));
    memcpy(hdr.magic, WASMOS_APP_MAGIC, WASMOS_APP_MAGIC_LEN);
    hdr.version = WASMOS_APP_VERSION;
    hdr.header_size = (uint16_t)sizeof(hdr);
    hdr.flags = WASMOS_APP_FLAG_DRIVER;
    hdr.name_len = 1;
    hdr.entry_len = 1;
    hdr.wasm_size = 4;
    hdr.cap_count = n;
    hdr.mem_hint_count = 2;
    memcpy(hdr.subsystem_tag, "WASM", 4);

    uint32_t off = put(0, &hdr, sizeof(hdr));
    off = put(off, "t", 1);
    off = put(off, "m", 1);
    for (uint32_t i = 0; i < n; ++i) {
        wasmos_cap_request_t rec = {(uint32_t)strlen(names[i]), flags[i]};
        off = put(off, &rec, sizeof(rec));
        off = put(off, names[i], rec.name_len);
    }
    uint32_t hints[6] = {WASMOS_APP_MEM_HINT_STACK, 3u, 0u, WASMOS_APP_MEM_HINT_HEAP, 5u, 0u};
    off = put(off, hints, sizeof(hints));
    return put(off, "\0asm", 4);
}

/* Parses the twelve-record package into *desc. */
static int parse_twelve(wasmos_app_desc_t* desc) {
    uint32_t flags[CAPS_N];
    for (uint32_t i = 0; i < CAPS_N; ++i) {
        flags[i] = i;
    }
    return wasmos_app_parse(g_blob, build(k_caps, flags, CAPS_N), desc);
}

static int refused_is(const wasmos_app_cap_request_t* cap, const char* name) {
    return cap->name_len == strlen(name) && memcmp(cap->name, name, cap->name_len) == 0;
}

/* The device manager's mask carries the twelfth record's dma.buffer. */
static int test_the_devmgr_mask_reads_the_twelfth_record(void) {
    wasmos_app_desc_t desc;
    if (parse_twelve(&desc) != 0) {
        return __LINE__;
    }
    return wasmos_app_driver_cap_flags(&desc) == DEVMGR_CAP_DMA ? 0 : __LINE__;
}

/* The DMA budget the process manager reports is the twelfth record's. */
static int test_the_dma_budget_reads_the_twelfth_record(void) {
    wasmos_app_desc_t desc;
    if (parse_twelve(&desc) != 0) {
        return __LINE__;
    }
    return wasmos_app_dma_budget_pages(&desc) == 11u ? 0 : __LINE__;
}

/* The DMA budget the process manager reports for a package that declares
 * dma.buffer twice is the one the kernel grants: the first record's
 * (capability_grant_name applies the first and leaves later records' alone;
 * test_capability.c). Regression: #1250 -- the process manager reported the
 * last record's budget, so the device manager's spawn profile carried a budget
 * the manifest-time grant never gave. */
static int test_the_reported_dma_budget_is_the_granted_first_record(void) {
    static const char* const names[] = {"ipc.basic", "dma.buffer", "io.port", "dma.buffer"};
    static const uint32_t flags[] = {0u, 4u, 0u, 16u};
    wasmos_app_desc_t desc;
    if (wasmos_app_parse(g_blob, build(names, flags, 4u), &desc) != 0) {
        return __LINE__;
    }
    return wasmos_app_dma_budget_pages(&desc) == 4u ? 0 : __LINE__;
}

/* A requester that holds every kind but spawn.grant cannot give the eleventh
 * record; one that holds every kind can give all twelve. */
static int test_the_grant_check_reaches_past_eight_records(void) {
    wasmos_app_desc_t desc;
    wasmos_app_cap_request_t refused;
    if (parse_twelve(&desc) != 0) {
        return __LINE__;
    }
    const uint32_t all = 0xFFFFFFFFu;
    const uint32_t no_spawn_grant = all & ~(1u << WASMOS_CAP_SPAWN_GRANT);
    if (wasmos_app_caps_grant_check(&desc, WASMOS_APP_TRUST_SYSTEM, no_spawn_grant, &refused) !=
            CAPABILITY_GRANT_REQUESTER ||
        !refused_is(&refused, "spawn.grant")) {
        return __LINE__;
    }
    if (wasmos_app_caps_grant_check(&desc, WASMOS_APP_TRUST_SYSTEM, all, &refused) !=
        CAPABILITY_GRANT_OK) {
        return __LINE__;
    }
    return 0;
}

/* A limit without dma.buffer refuses the twelfth record; a limit of every kind
 * admits all twelve. */
static int test_the_limit_check_reaches_past_eight_records(void) {
    wasmos_app_desc_t desc;
    wasmos_app_cap_request_t refused;
    if (parse_twelve(&desc) != 0) {
        return __LINE__;
    }
    const uint32_t all = 0xFFFFFFFFu;
    if (wasmos_app_caps_limit_check(&desc, all & ~(1u << WASMOS_CAP_DMA_BUFFER), &refused) !=
            CAPABILITY_GRANT_OVER_LIMIT ||
        !refused_is(&refused, "dma.buffer")) {
        return __LINE__;
    }
    return wasmos_app_caps_limit_check(&desc, all, &refused) == CAPABILITY_GRANT_OK ? 0 : __LINE__;
}

int main(void) {
    /* Randomized order: a case that leaks state must not be able to make its
     * neighbour pass. Replay a failure with WASMOS_TEST_SEED. */
    static const wasmos_test_case_t cases[] = {
        WASMOS_TEST_CASE(test_the_devmgr_mask_reads_the_twelfth_record),
        WASMOS_TEST_CASE(test_the_dma_budget_reads_the_twelfth_record),
        WASMOS_TEST_CASE(test_the_reported_dma_budget_is_the_granted_first_record),
        WASMOS_TEST_CASE(test_the_grant_check_reaches_past_eight_records),
        WASMOS_TEST_CASE(test_the_limit_check_reaches_past_eight_records),
    };
    const int groups = (int)(sizeof(cases) / sizeof(cases[0]));
    if (wasmos_test_run_all(cases, groups) != 0) {
        return 1;
    }
    printf("test_wasmos_app_meta: %d groups passed\n", groups);
    return 0;
}
