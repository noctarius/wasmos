/* Host unit test for the native payload records of a library package
 * (wasmos_wap_format.h, WASMOS_APP_COMPILED_KIND_NATIVE): wasmos_app_parse()
 * admits them in a version 15 library package only, one per architecture next
 * to that architecture's AOT binary, and wasmos_app_native_select() hands a
 * kernel the payload of its own architecture and wasmos_native_lib.h version
 * when the package's signature is trusted. A version 14 package, whose
 * records have no kind, parses as before. A version 16 header carries
 * native_abi, which wasmos_app_native_privilege() turns into the loader that
 * runs a native package.
 *
 * wasmos_app.c is compiled in for real with the subsystem registry under it
 * (stubs_app_runtime.c). Blobs are built byte by byte in the packer's section
 * order. Each case returns 0 to pass or __LINE__ to fail (test_shuffle.h). */

#include "wasmos_app.h"
#include "../../abi/generated/c/wasmos_hostcall_ids.h"
#include "../../abi/generated/c/wasmos_syscall_ids.h"

#include <stdint.h>
#include <stdio.h>
#include <string.h>

#include "monocypher.h"
#include "monocypher-ed25519.h"
#include "test_shuffle.h"
#include "wasmos_native_lib.h"

#define EM_X86_64 62u
#define EM_AARCH64 183u
#define SIG_RECORD_LEN (WASMOS_APP_SIG_HEAD_LEN + WASMOS_APP_SIG_ED25519_LEN)

typedef struct {
    const char* bytes; /* the record's content; its length is the record's size */
    uint32_t abi;      /* 0 writes the kind's current tag */
    uint16_t machine;
    uint16_t kind;
} test_record_t;

static uint8_t g_blob[1024];

static uint32_t put(uint32_t off, const void* bytes, uint32_t len) {
    memcpy(&g_blob[off], bytes, len);
    return off + len;
}

/* Build a package of format `version` named "t" with the 4-byte payload
 * "\0asm" and `n` compiled records: a library (no entry) when `library`, else
 * an app with entry "m" and a stack and a heap hint. Returns the blob length. */
/* The header's native_abi in the next build() of version 16 or later, and the
 * header_size build() writes when not 0 (else the version's own). */
static uint32_t g_native_abi;
static uint16_t g_header_size;

static uint32_t build(uint16_t version, int library, const test_record_t* recs, uint32_t n) {
    wasmos_app_header_t hdr;
    memset(&hdr, 0, sizeof(hdr));
    memcpy(hdr.magic, "WASMOSAP", 8);
    hdr.version = version;
    uint32_t header_len = wasmos_app_header_size(version);
    if (header_len == 0u) {
        header_len = (uint32_t)sizeof(hdr);
    }
    if (g_header_size != 0u) {
        header_len = g_header_size;
    }
    hdr.header_size = (uint16_t)header_len;
    hdr.native_abi = g_native_abi;
    hdr.flags = library ? WASMOS_APP_FLAG_LIBRARY : WASMOS_APP_FLAG_APP;
    hdr.name_len = 1;
    hdr.entry_len = library ? 0u : 1u;
    hdr.wasm_size = 4;
    hdr.mem_hint_count = library ? 0u : 2u;
    hdr.compiled_count = n;
    memcpy(hdr.subsystem_tag, "WASM", 4);

    uint32_t off = put(0, &hdr, header_len);
    off = put(off, "t", 1);
    if (!library) {
        uint32_t hints[6] = {WASMOS_APP_MEM_HINT_STACK, 3u, 0u, WASMOS_APP_MEM_HINT_HEAP, 5u, 0u};
        off = put(off, "m", 1);
        off = put(off, hints, sizeof(hints));
    }
    off = put(off, "\0asm", 4);
    for (uint32_t i = 0; i < n; ++i) {
        uint16_t rec16[2] = {recs[i].machine, recs[i].kind};
        uint32_t size = (uint32_t)strlen(recs[i].bytes);
        uint32_t abi = recs[i].abi;
        if (abi == 0u) {
            abi = recs[i].kind == WASMOS_APP_COMPILED_KIND_NATIVE ? WASMOS_NLIB_ABI_VERSION
                                                                  : WASMOS_HOSTCALL_ABI_TAG;
        }
        off = put(off, rec16, sizeof(rec16));
        off = put(off, &size, sizeof(size));
        off = put(off, &abi, sizeof(abi));
        if (version >= 17u) {
            uint32_t cpu_features = 0u;
            off = put(off, &cpu_features, sizeof(cpu_features));
        }
    }
    for (uint32_t i = 0; i < n; ++i) {
        off = put(off, recs[i].bytes, (uint32_t)strlen(recs[i].bytes));
    }
    return off;
}

/* The id of the build's system key, from seed 00 01 ... 1f
 * (stubs_signing_pubkey.c). */
static const uint8_t k_system_key_id[WASMOS_APP_SIG_KEY_ID_LEN] = {
    0x40, 0x2d, 0x8a, 0xb0, 0x0f, 0xef, 0xe6, 0xc9, 0x01, 0x52, 0x29, 0x75, 0xbd, 0xd2, 0xfd, 0xda};

/* Sign the package in g_blob with the system key as the packer does. Returns
 * the new length. */
static uint32_t sign_blob(uint32_t len) {
    uint8_t seed[32];
    uint8_t secret[64];
    uint8_t pub[32];
    for (uint32_t i = 0; i < 32; ++i) {
        seed[i] = (uint8_t)i;
    }
    crypto_ed25519_key_pair(secret, pub, seed);
    wasmos_app_header_t hdr;
    memcpy(&hdr, g_blob, sizeof(hdr));
    hdr.signature_size = SIG_RECORD_LEN;
    memcpy(g_blob, &hdr, sizeof(hdr));
    uint16_t head[2] = {WASMOS_APP_SIG_ALG_ED25519, WASMOS_APP_SIG_ED25519_LEN};
    memcpy(&g_blob[len], head, sizeof(head));
    memcpy(&g_blob[len + 4u], k_system_key_id, WASMOS_APP_SIG_KEY_ID_LEN);
    crypto_ed25519_sign(&g_blob[len + WASMOS_APP_SIG_HEAD_LEN], secret, g_blob, len);
    return len + SIG_RECORD_LEN;
}

/* wasmos_app_native_select's status for `machine`; 0xFF when a selection is
 * not `want`, 0xFE when a refusal leaves a payload behind. */
static uint32_t native_for(const wasmos_app_desc_t* desc, uint16_t machine, const char* want) {
    const uint8_t* bytes = (const uint8_t*)"x";
    uint32_t size = 7;
    uint32_t status =
        wasmos_app_native_select(desc, wasmos_app_trust(desc), machine, &bytes, &size);
    if (status == WASMOS_APP_NATIVE_SELECTED) {
        if (!want || size != strlen(want) || memcmp(bytes, want, size) != 0) {
            return 0xFFu;
        }
    } else if (bytes != 0 || size != 0) {
        return 0xFEu;
    }
    return status;
}

/* A signed fat library gives each architecture its payload and its AOT
 * binary, each from its own record. */
static int test_a_signed_library_gives_each_architecture_its_payload(void) {
    const test_record_t recs[] = {
        {.machine = EM_X86_64, .kind = WASMOS_APP_COMPILED_KIND_AOT, .bytes = "x86aot", .abi = 0u},
        {.machine = EM_X86_64,
         .kind = WASMOS_APP_COMPILED_KIND_NATIVE,
         .bytes = "x86native",
         .abi = 0u},
        {.machine = EM_AARCH64,
         .kind = WASMOS_APP_COMPILED_KIND_NATIVE,
         .bytes = "a64native",
         .abi = 0u},
        {.machine = EM_AARCH64, .kind = WASMOS_APP_COMPILED_KIND_AOT, .bytes = "a64aot", .abi = 0u},
    };
    uint32_t len = sign_blob(build(WASMOS_APP_VERSION, 1, recs, 4));
    wasmos_app_desc_t desc;
    const uint8_t* bytes = 0;
    uint32_t size = 0;
    if (wasmos_app_parse(g_blob, len, &desc) != 0 || desc.compiled_count != 4u) {
        return __LINE__;
    }
    if (native_for(&desc, EM_X86_64, "x86native") != WASMOS_APP_NATIVE_SELECTED ||
        native_for(&desc, EM_AARCH64, "a64native") != WASMOS_APP_NATIVE_SELECTED) {
        return __LINE__;
    }
    if (wasmos_app_aot_select(&desc, wasmos_app_trust(&desc), EM_AARCH64, 0u, &bytes, &size) !=
            WASMOS_APP_AOT_SELECTED ||
        size != 6u || memcmp(bytes, "a64aot", 6) != 0) {
        return __LINE__;
    }
    if (wasmos_app_compiled_for(&desc, EM_X86_64, &bytes, &size) != 0 || size != 6u ||
        memcmp(bytes, "x86aot", 6) != 0) {
        return __LINE__;
    }
    return 0;
}

/* A payload is native code: an unsigned package's is never handed out. */
static int test_an_unsigned_library_runs_no_payload(void) {
    const test_record_t recs[] = {{.machine = EM_AARCH64,
                                   .kind = WASMOS_APP_COMPILED_KIND_NATIVE,
                                   .bytes = "a64native",
                                   .abi = 0u}};
    uint32_t len = build(WASMOS_APP_VERSION, 1, recs, 1);
    wasmos_app_desc_t desc;
    if (wasmos_app_parse(g_blob, len, &desc) != 0) {
        return __LINE__;
    }
    if (native_for(&desc, EM_AARCH64, 0) != WASMOS_APP_NATIVE_UNTRUSTED) {
        return __LINE__;
    }
    return 0;
}

/* Absent, for another architecture, and built against another
 * wasmos_native_lib.h version are told apart. */
static int test_the_refusals_are_told_apart(void) {
    const test_record_t aot_only[] = {{.machine = EM_AARCH64,
                                       .kind = WASMOS_APP_COMPILED_KIND_AOT,
                                       .bytes = "a64aot",
                                       .abi = 0u}};
    const test_record_t other[] = {{.machine = EM_X86_64,
                                    .kind = WASMOS_APP_COMPILED_KIND_NATIVE,
                                    .bytes = "x86native",
                                    .abi = 0u}};
    const test_record_t stale[] = {{.machine = EM_AARCH64,
                                    .kind = WASMOS_APP_COMPILED_KIND_NATIVE,
                                    .bytes = "a64native",
                                    .abi = WASMOS_NLIB_ABI_VERSION + 1u}};
    wasmos_app_desc_t desc;
    const uint8_t* bytes = 0;
    uint32_t size = 0;
    uint32_t len = sign_blob(build(WASMOS_APP_VERSION, 1, aot_only, 1));
    if (wasmos_app_parse(g_blob, len, &desc) != 0 ||
        native_for(&desc, EM_AARCH64, 0) != WASMOS_APP_NATIVE_ABSENT) {
        return __LINE__;
    }
    len = sign_blob(build(WASMOS_APP_VERSION, 1, other, 1));
    if (wasmos_app_parse(g_blob, len, &desc) != 0 ||
        native_for(&desc, EM_AARCH64, 0) != WASMOS_APP_NATIVE_OTHER_ARCH) {
        return __LINE__;
    }
    /* A package with payloads only has no AOT binary to select or to miss. */
    if (wasmos_app_aot_select(&desc, wasmos_app_trust(&desc), EM_X86_64, 0u, &bytes, &size) !=
            WASMOS_APP_AOT_ABSENT ||
        wasmos_app_compiled_for(&desc, EM_X86_64, &bytes, &size) != -1) {
        return __LINE__;
    }
    len = sign_blob(build(WASMOS_APP_VERSION, 1, stale, 1));
    if (wasmos_app_parse(g_blob, len, &desc) != 0 ||
        native_for(&desc, EM_AARCH64, 0) != WASMOS_APP_NATIVE_STALE_ABI) {
        return __LINE__;
    }
    return 0;
}

/* Only a library has a facade for a payload to back. */
static int test_a_payload_outside_a_library_is_refused(void) {
    const test_record_t recs[] = {{.machine = EM_AARCH64,
                                   .kind = WASMOS_APP_COMPILED_KIND_NATIVE,
                                   .bytes = "a64native",
                                   .abi = 0u}};
    wasmos_app_desc_t desc;
    if (wasmos_app_parse(g_blob, build(WASMOS_APP_VERSION, 0, recs, 1), &desc) == 0) {
        return __LINE__;
    }
    if (wasmos_app_parse(g_blob, build(WASMOS_APP_VERSION, 1, recs, 1), &desc) != 0) {
        return __LINE__;
    }
    return 0;
}

static int test_two_payloads_for_one_architecture_are_refused(void) {
    const test_record_t recs[] = {
        {.machine = EM_AARCH64,
         .kind = WASMOS_APP_COMPILED_KIND_NATIVE,
         .bytes = "first",
         .abi = 0u},
        {.machine = EM_AARCH64,
         .kind = WASMOS_APP_COMPILED_KIND_NATIVE,
         .bytes = "second",
         .abi = 0u},
    };
    wasmos_app_desc_t desc;
    if (wasmos_app_parse(g_blob, build(WASMOS_APP_VERSION, 1, recs, 2), &desc) == 0) {
        return __LINE__;
    }
    return 0;
}

static int test_an_unknown_kind_or_an_untagged_payload_is_refused(void) {
    const test_record_t unknown[] = {
        {.machine = EM_AARCH64, .kind = 2u, .bytes = "a64", .abi = 0u}};
    wasmos_app_desc_t desc;
    if (wasmos_app_parse(g_blob, build(WASMOS_APP_VERSION, 1, unknown, 1), &desc) == 0) {
        return __LINE__;
    }
    /* A record with no version tag: build() writes the kind's tag for abi 0,
     * so the tag is cleared in the blob. */
    const test_record_t recs[] = {{.machine = EM_AARCH64,
                                   .kind = WASMOS_APP_COMPILED_KIND_NATIVE,
                                   .bytes = "a64native",
                                   .abi = 0u}};
    uint32_t len = build(WASMOS_APP_VERSION, 1, recs, 1);
    uint32_t table = (uint32_t)sizeof(wasmos_app_header_t) + 1u + 4u;
    memset(&g_blob[table + 8u], 0, 4);
    if (wasmos_app_parse(g_blob, len, &desc) == 0) {
        return __LINE__;
    }
    return 0;
}

/* A version 14 record has two reserved bytes where version 15 has the kind:
 * whatever they hold, the record is an AOT binary. */
static int test_a_version_14_package_has_aot_records_only(void) {
    const test_record_t recs[] = {
        {.machine = EM_AARCH64, .kind = 1u, .bytes = "a64aot", .abi = WASMOS_HOSTCALL_ABI_TAG}};
    wasmos_app_desc_t desc;
    const uint8_t* bytes = 0;
    uint32_t size = 0;
    /* An app: version 15 would refuse the record as a payload outside a
     * library. */
    uint32_t len = sign_blob(build(WASMOS_APP_VERSION_MIN, 0, recs, 1));
    if (wasmos_app_parse(g_blob, len, &desc) != 0) {
        return __LINE__;
    }
    if (desc.compiled[0].kind != WASMOS_APP_COMPILED_KIND_AOT ||
        native_for(&desc, EM_AARCH64, 0) != WASMOS_APP_NATIVE_ABSENT) {
        return __LINE__;
    }
    if (wasmos_app_aot_select(&desc, wasmos_app_trust(&desc), EM_AARCH64, 0u, &bytes, &size) !=
            WASMOS_APP_AOT_SELECTED ||
        size != 6u) {
        return __LINE__;
    }
    return 0;
}

static int test_versions_outside_the_supported_range_are_refused(void) {
    wasmos_app_desc_t desc;
    if (wasmos_app_parse(g_blob, build(WASMOS_APP_VERSION_MIN - 1u, 1, 0, 0), &desc) == 0 ||
        wasmos_app_parse(g_blob, build(WASMOS_APP_VERSION + 1u, 1, 0, 0), &desc) == 0) {
        return __LINE__;
    }
    if (wasmos_app_parse(g_blob, build(WASMOS_APP_VERSION_MIN, 1, 0, 0), &desc) != 0 ||
        wasmos_app_parse(g_blob, build(WASMOS_APP_VERSION, 1, 0, 0), &desc) != 0) {
        return __LINE__;
    }
    return 0;
}

/* The header carries native_abi from version 16 on, and each version is bound
 * to its own header length. */
static int test_native_abi_is_read_from_a_version_16_header(void) {
    wasmos_app_desc_t desc;
    g_native_abi = WASMOS_NATIVE_SYSCALL_ABI_TAG;
    uint32_t len = build(WASMOS_APP_VERSION, 0, 0, 0);
    int rc = wasmos_app_parse(g_blob, len, &desc);
    g_native_abi = 0u;
    if (rc != 0 || desc.native_abi != WASMOS_NATIVE_SYSCALL_ABI_TAG) {
        return __LINE__;
    }
    /* A version 15 header ends before native_abi: what follows it is the
     * name, never read as a tag. */
    g_native_abi = WASMOS_NATIVE_SYSCALL_ABI_TAG;
    len = build(15u, 0, 0, 0);
    rc = wasmos_app_parse(g_blob, len, &desc);
    g_native_abi = 0u;
    if (rc != 0 || desc.native_abi != 0u) {
        return __LINE__;
    }
    /* A header length that is not its version's own is refused both ways. */
    g_header_size = (uint16_t)wasmos_app_header_size(15u);
    len = build(WASMOS_APP_VERSION, 0, 0, 0);
    rc = wasmos_app_parse(g_blob, len, &desc);
    g_header_size = 0u;
    if (rc == 0) {
        return __LINE__;
    }
    g_header_size = (uint16_t)sizeof(wasmos_app_header_t);
    len = build(15u, 0, 0, 0);
    rc = wasmos_app_parse(g_blob, len, &desc);
    g_header_size = 0u;
    if (rc == 0) {
        return __LINE__;
    }
    return 0;
}

/* The tag picks the loader: none runs in ring 0, this kernel's system-call
 * table runs in ring 3, any other is refused as an ABI mismatch. */
static int test_native_abi_selects_the_loader(void) {
    if (wasmos_app_native_privilege(0u) != WASMOS_APP_NATIVE_RING0 ||
        wasmos_app_native_privilege(WASMOS_NATIVE_SYSCALL_ABI_TAG) != WASMOS_APP_NATIVE_RING3 ||
        wasmos_app_native_privilege(WASMOS_NATIVE_SYSCALL_ABI_TAG ^ 1u) !=
            WASMOS_ERR_DRIVER_ABI_MISMATCH ||
        wasmos_app_native_privilege(WASMOS_HOSTCALL_ABI_TAG) != WASMOS_ERR_DRIVER_ABI_MISMATCH) {
        return __LINE__;
    }
    return 0;
}

int main(void) {
    static const wasmos_test_case_t cases[] = {
        WASMOS_TEST_CASE(test_a_signed_library_gives_each_architecture_its_payload),
        WASMOS_TEST_CASE(test_an_unsigned_library_runs_no_payload),
        WASMOS_TEST_CASE(test_the_refusals_are_told_apart),
        WASMOS_TEST_CASE(test_a_payload_outside_a_library_is_refused),
        WASMOS_TEST_CASE(test_two_payloads_for_one_architecture_are_refused),
        WASMOS_TEST_CASE(test_an_unknown_kind_or_an_untagged_payload_is_refused),
        WASMOS_TEST_CASE(test_a_version_14_package_has_aot_records_only),
        WASMOS_TEST_CASE(test_versions_outside_the_supported_range_are_refused),
        WASMOS_TEST_CASE(test_native_abi_is_read_from_a_version_16_header),
        WASMOS_TEST_CASE(test_native_abi_selects_the_loader),
    };
    const int groups = (int)(sizeof(cases) / sizeof(cases[0]));
    if (wasmos_test_run_all(cases, groups) != 0) {
        return 1;
    }
    printf("test_wasmos_app_native: %d groups passed\n", groups);
    return 0;
}
