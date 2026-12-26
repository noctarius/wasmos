/* Host unit test for the .wap AOT table in wasmos_app_parse() and its
 * selection, wasmos_app_compiled_for() (src/kernel/wasmos_app.c): a package
 * carries up to WASMOS_APP_MAX_COMPILED WARP AOT binaries, each tagged with the
 * ELF e_machine of its code and the host-call table it was compiled against
 * (WASMOS_HOSTCALL_ABI_TAG), and (v17) the CPU features its code requires
 * (WASMOS_APP_CPU_*); a kernel takes only the one for its own architecture and
 * table, and only when its CPUs offer every feature the record names.
 *
 * Regression: 2026-11-28-wap-aot-untagged -- the AOT binary was untagged, so a
 * package built for x86_64 handed its x86_64 code to an aarch64 kernel, which
 * executed it at EL0 and panicked.
 *
 * wasmos_app.c is compiled in for real with the subsystem registry under it;
 * the runtime start hooks are stubbed (stubs_app_runtime.c). Blobs are built
 * byte by byte in the packer's section order. Each case returns 0 to pass or
 * __LINE__ to fail (test_shuffle.h). */

#include "wasmos_app.h"
#include "../../abi/generated/c/wasmos_hostcall_ids.h"

#include <stdint.h>
#include <stdio.h>
#include <string.h>

#include "monocypher.h"
#include "monocypher-ed25519.h"
#include "test_shuffle.h"

#define EM_X86_64 62u
#define EM_AARCH64 183u
#define SIG_RECORD_LEN (WASMOS_APP_SIG_HEAD_LEN + WASMOS_APP_SIG_ED25519_LEN)
/* One AOT table record: machine, kind, size, host-call table tag, CPU features. */
#define AOT_RECORD_LEN 16u
/* Offset of the host-call table tag and the CPU features in a record. */
#define AOT_RECORD_TAG_OFF 8u
#define AOT_RECORD_FEATURES_OFF 12u

/* The package header (wasmos_wap_format.h), shared with the packer. */
typedef wasmos_app_header_t test_header_t;

typedef struct {
    uint16_t machine;
    const char* bytes; /* the binary's content; its length is the record's size */
    uint32_t abi;      /* host-call table tag; 0 writes WASMOS_HOSTCALL_ABI_TAG */
    uint32_t features; /* the CPU features the record requires (v17) */
} test_aot_t;

/* The container version build() writes; a version before 17 writes 12-byte
 * records without CPU features. */
static uint16_t g_version = WASMOS_APP_VERSION;
/* The CPU features select_for offers (wasmos_app_aot_select's cpu_features). */
static uint32_t g_offer;

static uint8_t g_blob[1024];

static uint32_t put(uint32_t off, const void* bytes, uint32_t len) {
    memcpy(&g_blob[off], bytes, len);
    return off + len;
}

/* Build an app package: name "t", entry "m", no dependencies or capabilities,
 * a stack and a heap hint, the 4-byte payload "\0asm", then `naot` table
 * records with the binaries after them, then `sig` bytes of signature. The
 * header's compiled_count is `count_field`. Returns the blob length. */
static uint32_t build(uint32_t count_field, const test_aot_t* aot, uint32_t naot, uint32_t sig) {
    test_header_t hdr;
    memset(&hdr, 0, sizeof(hdr));
    memcpy(hdr.magic, "WASMOSAP", 8);
    hdr.version = g_version;
    hdr.header_size = (uint16_t)wasmos_app_header_size(g_version);
    hdr.flags = WASMOS_APP_FLAG_APP;
    hdr.name_len = 1;
    hdr.entry_len = 1;
    hdr.wasm_size = 4;
    hdr.mem_hint_count = 2;
    hdr.compiled_count = count_field;
    hdr.signature_size = sig;
    memcpy(hdr.subsystem_tag, "WASM", 4);

    uint32_t off = put(0, &hdr, hdr.header_size);
    off = put(off, "t", 1);
    off = put(off, "m", 1);
    uint32_t hints[6] = {WASMOS_APP_MEM_HINT_STACK, 3u, 0u, WASMOS_APP_MEM_HINT_HEAP, 5u, 0u};
    off = put(off, hints, sizeof(hints));
    off = put(off, "\0asm", 4);
    for (uint32_t i = 0; i < naot; ++i) {
        uint16_t rec16[2] = {aot[i].machine, 0u};
        uint32_t size = (uint32_t)strlen(aot[i].bytes);
        uint32_t abi = aot[i].abi != 0u ? aot[i].abi : WASMOS_HOSTCALL_ABI_TAG;
        off = put(off, rec16, sizeof(rec16));
        off = put(off, &size, sizeof(size));
        off = put(off, &abi, sizeof(abi));
        if (g_version >= 17u) {
            off = put(off, &aot[i].features, sizeof(aot[i].features));
        }
    }
    for (uint32_t i = 0; i < naot; ++i) {
        off = put(off, aot[i].bytes, (uint32_t)strlen(aot[i].bytes));
    }
    if (sig != 0u) {
        /* A well-formed Ed25519 record whose signature verifies nothing. */
        uint16_t head[2] = {WASMOS_APP_SIG_ALG_ED25519, (uint16_t)(sig - WASMOS_APP_SIG_HEAD_LEN)};
        off = put(off, head, sizeof(head));
        for (uint32_t i = 4u; i < sig; ++i) {
            g_blob[off++] = (uint8_t)0xA5u;
        }
    }
    return off;
}

static int selects(const wasmos_app_desc_t* desc, uint16_t machine, const char* want) {
    const uint8_t* bytes = (const uint8_t*)"x";
    uint32_t size = 7;
    if (!want) {
        return wasmos_app_compiled_for(desc, machine, &bytes, &size) == -1 && bytes == 0 &&
               size == 0;
    }
    return wasmos_app_compiled_for(desc, machine, &bytes, &size) == 0 && size == strlen(want) &&
           memcmp(bytes, want, size) == 0;
}

/* A fat package gives each architecture its own binary. */
static int test_each_architecture_gets_its_own_binary(void) {
    const test_aot_t aot[] = {{EM_X86_64, "x86code", 0u, 0u}, {EM_AARCH64, "a64", 0u, 0u}};
    uint32_t len = build(2, aot, 2, 0);
    wasmos_app_desc_t desc;
    if (wasmos_app_parse(g_blob, len, &desc) != 0 || desc.compiled_count != 2) {
        return __LINE__;
    }
    if (!selects(&desc, EM_X86_64, "x86code") || !selects(&desc, EM_AARCH64, "a64")) {
        return __LINE__;
    }
    if (desc.wasm_size != 4 || memcmp(desc.wasm_bytes, "\0asm", 4) != 0) {
        return __LINE__;
    }
    return 0;
}

/* A package with a binary for another architecture only yields none for this
 * one: the binary is never handed over, the bytecode still is. */
static int test_a_binary_for_another_architecture_is_not_selected(void) {
    const test_aot_t aot[] = {{EM_X86_64, "x86code", 0u, 0u}};
    uint32_t len = build(1, aot, 1, 0);
    wasmos_app_desc_t desc;
    if (wasmos_app_parse(g_blob, len, &desc) != 0 || desc.compiled_count != 1) {
        return __LINE__;
    }
    if (!selects(&desc, EM_AARCH64, 0) || !selects(&desc, EM_X86_64, "x86code")) {
        return __LINE__;
    }
    if (desc.wasm_size != 4) {
        return __LINE__;
    }
    return 0;
}

static int test_no_binaries(void) {
    uint32_t len = build(0, 0, 0, 0);
    wasmos_app_desc_t desc;
    if (wasmos_app_parse(g_blob, len, &desc) != 0 || desc.compiled_count != 0 ||
        !selects(&desc, EM_X86_64, 0) || !selects(&desc, EM_AARCH64, 0)) {
        return __LINE__;
    }
    return 0;
}

/* The signature follows the last binary and ends the package. */
static int test_the_signature_follows_the_binaries(void) {
    const test_aot_t aot[] = {{EM_X86_64, "x86code", 0u, 0u}, {EM_AARCH64, "a64", 0u, 0u}};
    uint32_t len = build(2, aot, 2, SIG_RECORD_LEN);
    wasmos_app_desc_t desc;
    if (wasmos_app_parse(g_blob, len, &desc) != 0) {
        return __LINE__;
    }
    if (desc.signature != g_blob + len - WASMOS_APP_SIG_ED25519_LEN ||
        desc.signature_len != WASMOS_APP_SIG_ED25519_LEN ||
        desc.signature_alg != WASMOS_APP_SIG_ALG_ED25519 ||
        desc.signed_size != len - SIG_RECORD_LEN) {
        return __LINE__;
    }
    return 0;
}

static int test_two_binaries_for_one_architecture_are_refused(void) {
    const test_aot_t aot[] = {{EM_AARCH64, "one", 0u, 0u}, {EM_AARCH64, "two", 0u, 0u}};
    uint32_t len = build(2, aot, 2, 0);
    wasmos_app_desc_t desc;
    if (wasmos_app_parse(g_blob, len, &desc) == 0) {
        return __LINE__;
    }
    return 0;
}

static int test_an_untagged_or_empty_record_is_refused(void) {
    const test_aot_t untagged[] = {{0u, "code", 0u, 0u}};
    wasmos_app_desc_t desc;
    uint32_t len = build(1, untagged, 1, 0);
    if (wasmos_app_parse(g_blob, len, &desc) == 0) {
        return __LINE__;
    }
    const test_aot_t empty[] = {{EM_X86_64, "", 0u, 0u}};
    len = build(1, empty, 1, 0);
    if (wasmos_app_parse(g_blob, len, &desc) == 0) {
        return __LINE__;
    }
    return 0;
}

static int test_count_above_capacity_is_refused(void) {
    const test_aot_t aot[] = {{1u, "a", 0u, 0u},
                              {2u, "b", 0u, 0u},
                              {3u, "c", 0u, 0u},
                              {4u, "d", 0u, 0u},
                              {5u, "e", 0u, 0u}};
    wasmos_app_desc_t desc;
    uint32_t len = build(WASMOS_APP_MAX_COMPILED, aot, WASMOS_APP_MAX_COMPILED, 0);
    if (wasmos_app_parse(g_blob, len, &desc) != 0 ||
        desc.compiled_count != WASMOS_APP_MAX_COMPILED) {
        return __LINE__;
    }
    len = build(WASMOS_APP_MAX_COMPILED + 1, aot, WASMOS_APP_MAX_COMPILED + 1, 0);
    if (wasmos_app_parse(g_blob, len, &desc) == 0) {
        return __LINE__;
    }
    return 0;
}

/* A blob cut anywhere inside the table or a binary is refused. */
static int test_truncated_table_or_binary_is_refused(void) {
    const test_aot_t aot[] = {{EM_X86_64, "x86code", 0u, 0u}, {EM_AARCH64, "a64", 0u, 0u}};
    uint32_t len = build(2, aot, 2, 0);
    uint32_t payload_end = len - 2u * AOT_RECORD_LEN - 7u - 3u;
    wasmos_app_desc_t desc;
    for (uint32_t cut = payload_end; cut < len; ++cut) {
        if (wasmos_app_parse(g_blob, cut, &desc) == 0) {
            return __LINE__;
        }
    }
    if (wasmos_app_parse(g_blob, len, &desc) != 0) {
        return __LINE__;
    }
    return 0;
}

/* The test keys (tests/unit/stubs_signing_pubkey.c): the seed's first byte, and
 * the id the record names. */
#define SYSTEM_SEED 0x00u
#define APP_SEED 0x20u
#define STRANGER_SEED 0x80u
/* The system key's id for the test seed 00 01 ... 1f (stubs_signing_pubkey.c), as
 * make_wasmos_app --pubkey-c reported it; the kernel derives it from the public
 * key (wasmos_app_system_key_id). */
static const uint8_t k_system_key_id[WASMOS_APP_SIG_KEY_ID_LEN] = {
    0x40, 0x2d, 0x8a, 0xb0, 0x0f, 0xef, 0xe6, 0xc9, 0x01, 0x52, 0x29, 0x75, 0xbd, 0xd2, 0xfd, 0xda};
/* The id of the key from seed 20 21 22 ... 3f: a valid key the kernel does not
 * compile in (as the build's app key, which only the keyring registers). */
static const uint8_t k_app_key_id[WASMOS_APP_SIG_KEY_ID_LEN] = {
    0xc1, 0xbb, 0x02, 0xc0, 0xdb, 0x0b, 0x56, 0xb7, 0x57, 0x23, 0x21, 0x4c, 0x0c, 0xc6, 0x13, 0x02};

/* Sign the package build() left in g_blob as the packer does -- declare the
 * record in the header, sign every byte before it, append the record -- with the
 * key from seed `first`, first+1, ... and naming `key_id`. Returns the new
 * length. */
static uint32_t sign_blob_with(uint32_t len, uint8_t first, const uint8_t* key_id) {
    uint8_t seed[32];
    uint8_t secret[64];
    uint8_t pub[32];
    for (uint32_t i = 0; i < 32; ++i) {
        seed[i] = (uint8_t)(first + i);
    }
    crypto_ed25519_key_pair(secret, pub, seed);
    test_header_t hdr;
    memcpy(&hdr, g_blob, sizeof(hdr));
    hdr.signature_size = SIG_RECORD_LEN;
    memcpy(g_blob, &hdr, sizeof(hdr));
    uint16_t head[2] = {WASMOS_APP_SIG_ALG_ED25519, WASMOS_APP_SIG_ED25519_LEN};
    memcpy(&g_blob[len], head, sizeof(head));
    memcpy(&g_blob[len + 4u], key_id, WASMOS_APP_SIG_KEY_ID_LEN);
    crypto_ed25519_sign(&g_blob[len + WASMOS_APP_SIG_HEAD_LEN], secret, g_blob, len);
    return len + SIG_RECORD_LEN;
}

static uint32_t sign_blob(uint32_t len) {
    return sign_blob_with(len, SYSTEM_SEED, k_system_key_id);
}

static uint32_t select_for(const wasmos_app_desc_t* desc, uint16_t machine, const char* want) {
    const uint8_t* bytes = (const uint8_t*)"x";
    uint32_t size = 7;
    uint32_t status =
        wasmos_app_aot_select(desc, wasmos_app_trust(desc), machine, g_offer, &bytes, &size);
    if (status == WASMOS_APP_AOT_SELECTED) {
        if (!want || size != strlen(want) || memcmp(bytes, want, size) != 0) {
            return 0xFFu;
        }
    } else if (bytes != 0 || size != 0) {
        return 0xFEu;
    }
    return status;
}

/* Regression: 2026-11-28-aot-unsigned -- the kernel ran any package's AOT
 * binary as native code. AOT code is trusted like a native image (it skips every
 * check WARP's compiler would emit), but an unsigned package could carry a
 * hand-made one tagged for this machine. Only a package whose signature the
 * kernel trusts has its binary used; any other runs from its bytecode. */
static int test_an_unsigned_package_runs_no_aot_binary(void) {
    const test_aot_t aot[] = {{EM_X86_64, "x86code", 0u, 0u}, {EM_AARCH64, "a64", 0u, 0u}};
    uint32_t len = build(2, aot, 2, 0);
    wasmos_app_desc_t desc;
    if (wasmos_app_parse(g_blob, len, &desc) != 0) {
        return __LINE__;
    }
    if (select_for(&desc, EM_X86_64, 0) != WASMOS_APP_AOT_UNTRUSTED ||
        select_for(&desc, EM_AARCH64, 0) != WASMOS_APP_AOT_UNTRUSTED) {
        return __LINE__;
    }
    return 0;
}

static int test_a_package_altered_after_signing_runs_no_aot_binary(void) {
    const test_aot_t aot[] = {{EM_X86_64, "x86code", 0u, 0u}};
    uint32_t len = sign_blob(build(1, aot, 1, 0));
    g_blob[len - SIG_RECORD_LEN - 1u] ^= 0x01u; /* the binary's last byte */
    wasmos_app_desc_t desc;
    if (wasmos_app_parse(g_blob, len, &desc) != 0) {
        return __LINE__;
    }
    if (select_for(&desc, EM_X86_64, 0) != WASMOS_APP_AOT_UNTRUSTED) {
        return __LINE__;
    }
    return 0;
}

static int test_a_signed_package_runs_its_own_binary_only(void) {
    const test_aot_t aot[] = {{EM_X86_64, "x86code", 0u, 0u}, {EM_AARCH64, "a64", 0u, 0u}};
    uint32_t len = sign_blob(build(2, aot, 2, 0));
    wasmos_app_desc_t desc;
    if (wasmos_app_parse(g_blob, len, &desc) != 0) {
        return __LINE__;
    }
    if (select_for(&desc, EM_X86_64, "x86code") != WASMOS_APP_AOT_SELECTED ||
        select_for(&desc, EM_AARCH64, "a64") != WASMOS_APP_AOT_SELECTED ||
        select_for(&desc, 0x1234u, 0) != WASMOS_APP_AOT_OTHER_ARCH) {
        return __LINE__;
    }
    uint32_t plain = build(0, 0, 0, 0);
    if (wasmos_app_parse(g_blob, sign_blob(plain), &desc) != 0 ||
        select_for(&desc, EM_X86_64, 0) != WASMOS_APP_AOT_ABSENT) {
        return __LINE__;
    }
    return 0;
}

/* Which key signed a package decides what it may do; a signature no trusted key
 * verifies refuses the start. Regression: 2026-11-28-signed-invalid-starts -- a
 * package that carried a signature which did not verify (altered, or signed with
 * a key this kernel does not know) still started, merely unprivileged. */
static int test_the_signing_key_decides_the_trust(void) {
    const test_aot_t aot[] = {{EM_X86_64, "x86code", 0u, 0u}};
    static const uint8_t unknown_id[WASMOS_APP_SIG_KEY_ID_LEN] = {0xEE};
    wasmos_app_desc_t desc;
    const struct {
        uint8_t seed;
        const uint8_t* key_id;
        uint32_t trust;
        int admitted;
        int system;
        uint32_t aot;
    } cases[] = {
        {SYSTEM_SEED, k_system_key_id, WASMOS_APP_TRUST_SYSTEM, 1, 1, WASMOS_APP_AOT_SELECTED},
        /* A correctly signed package by a key the kernel was not given is
         * unknown, so invalid: only the keyring can vouch for it. */
        {APP_SEED, k_app_key_id, WASMOS_APP_TRUST_INVALID, 0, 0, WASMOS_APP_AOT_UNTRUSTED},
        {STRANGER_SEED, unknown_id, WASMOS_APP_TRUST_INVALID, 0, 0, WASMOS_APP_AOT_UNTRUSTED},
        /* A stranger naming a trusted key's id is checked against that key. */
        {STRANGER_SEED, k_system_key_id, WASMOS_APP_TRUST_INVALID, 0, 0, WASMOS_APP_AOT_UNTRUSTED},
        {APP_SEED, k_system_key_id, WASMOS_APP_TRUST_INVALID, 0, 0, WASMOS_APP_AOT_UNTRUSTED},
    };
    for (uint32_t i = 0; i < sizeof(cases) / sizeof(cases[0]); ++i) {
        uint32_t len = sign_blob_with(build(1, aot, 1, 0), cases[i].seed, cases[i].key_id);
        if (wasmos_app_parse(g_blob, len, &desc) != 0) {
            return __LINE__;
        }
        if (wasmos_app_trust(&desc) != cases[i].trust ||
            (wasmos_app_admit(&desc, NULL) == 0) != cases[i].admitted ||
            wasmos_app_signature_valid(&desc) != cases[i].system ||
            select_for(&desc, EM_X86_64, "x86code") != cases[i].aot) {
            return __LINE__;
        }
    }
    return 0;
}

static int test_an_unsigned_package_is_admitted_untrusted(void) {
    const test_aot_t aot[] = {{EM_X86_64, "x86code", 0u, 0u}};
    wasmos_app_desc_t desc;
    uint32_t len = build(1, aot, 1, 0);
    if (wasmos_app_parse(g_blob, len, &desc) != 0 ||
        wasmos_app_trust(&desc) != WASMOS_APP_TRUST_UNSIGNED ||
        wasmos_app_admit(&desc, NULL) != 0 || wasmos_app_signature_valid(&desc) != 0) {
        return __LINE__;
    }
    return 0;
}

static int test_an_altered_signed_package_is_refused(void) {
    const test_aot_t aot[] = {{EM_X86_64, "x86code", 0u, 0u}};
    wasmos_app_desc_t desc;
    uint32_t len = sign_blob(build(1, aot, 1, 0));
    g_blob[len - SIG_RECORD_LEN - 1u] ^= 0x01u;
    if (wasmos_app_parse(g_blob, len, &desc) != 0 ||
        wasmos_app_trust(&desc) != WASMOS_APP_TRUST_INVALID || wasmos_app_admit(&desc, NULL) == 0) {
        return __LINE__;
    }
    return 0;
}

/* The record's head must describe what follows it. An RSA-PSS record parses
 * (its signature is the keyring's to check), and is invalid until one does. */
static int test_signature_records_are_checked(void) {
    const test_aot_t aot[] = {{EM_X86_64, "x86code", 0u, 0u}};
    wasmos_app_desc_t desc;
    uint32_t len = sign_blob(build(1, aot, 1, 0));
    uint32_t rec = len - SIG_RECORD_LEN;
    uint16_t alg = 7u;
    memcpy(&g_blob[rec], &alg, sizeof(alg));
    if (wasmos_app_parse(g_blob, len, &desc) == 0) {
        return __LINE__; /* unknown algorithm */
    }
    len = sign_blob(build(1, aot, 1, 0));
    uint16_t short_len = 32u;
    memcpy(&g_blob[rec + 2u], &short_len, sizeof(short_len));
    if (wasmos_app_parse(g_blob, len, &desc) == 0) {
        return __LINE__; /* length disagrees with the header */
    }
    uint32_t base = build(1, aot, 1, 0);
    test_header_t hdr;
    memcpy(&hdr, g_blob, sizeof(hdr));
    hdr.signature_size = WASMOS_APP_SIG_HEAD_LEN + 256u;
    memcpy(g_blob, &hdr, sizeof(hdr));
    uint16_t head[2] = {WASMOS_APP_SIG_ALG_RSA_PSS_SHA512, 256u};
    memcpy(&g_blob[base], head, sizeof(head));
    memset(&g_blob[base + 4u], 0x11, WASMOS_APP_SIG_KEY_ID_LEN + 256u);
    if (wasmos_app_parse(g_blob, base + WASMOS_APP_SIG_HEAD_LEN + 256u, &desc) != 0 ||
        desc.signature_alg != WASMOS_APP_SIG_ALG_RSA_PSS_SHA512 || desc.signature_len != 256u ||
        wasmos_app_trust(&desc) != WASMOS_APP_TRUST_INVALID) {
        return __LINE__;
    }
    return 0;
}

/* DER SubjectPublicKeyInfo of the Ed25519 key from seed first, first+1, ... */
static void key_der(uint8_t first, uint8_t der[44]) {
    static const uint8_t prefix[12] = {
        0x30, 0x2a, 0x30, 0x05, 0x06, 0x03, 0x2b, 0x65, 0x70, 0x03, 0x21, 0x00};
    uint8_t seed[32];
    uint8_t secret[64];
    for (uint32_t i = 0; i < 32; ++i) {
        seed[i] = (uint8_t)(first + i);
    }
    memcpy(der, prefix, sizeof(prefix));
    crypto_ed25519_key_pair(secret, der + sizeof(prefix), seed);
}

/* The key id a DER key has (BLAKE2b-256, first 16 bytes), as the packer derives it. */
static void key_id_of(const uint8_t der[44], uint8_t id[WASMOS_APP_SIG_KEY_ID_LEN]) {
    uint8_t hash[32];
    crypto_blake2b(hash, sizeof(hash), der, 44);
    memcpy(id, hash, WASMOS_APP_SIG_KEY_ID_LEN);
}

/* A key the keyring registers makes its packages a publisher's: they start and
 * run AOT code, and are not the system's. The table is global, so every
 * registration check is in this one case, on seeds no other case uses. */
static int test_a_registered_key_makes_a_publisher(void) {
    const test_aot_t aot[] = {{EM_X86_64, "x86code", 0u, 0u}};
    const uint8_t publisher = 0x40u;
    uint8_t der[44];
    uint8_t id[WASMOS_APP_SIG_KEY_ID_LEN];
    wasmos_app_desc_t desc;
    key_der(publisher, der);
    key_id_of(der, id);

    uint32_t len = sign_blob_with(build(1, aot, 1, 0), publisher, id);
    if (wasmos_app_parse(g_blob, len, &desc) != 0 ||
        wasmos_app_trust(&desc) != WASMOS_APP_TRUST_INVALID) {
        return __LINE__; /* unknown until registered */
    }
    if (wasmos_app_trust_register(der, sizeof(der)) != WASMOS_OK ||
        wasmos_app_trust(&desc) != WASMOS_APP_TRUST_PUBLISHER ||
        wasmos_app_admit(&desc, NULL) != 0 || wasmos_app_signature_valid(&desc) != 0 ||
        select_for(&desc, EM_X86_64, "x86code") != WASMOS_APP_AOT_SELECTED) {
        return __LINE__;
    }
    if (wasmos_app_trust_register(der, sizeof(der)) != WASMOS_OK) {
        return __LINE__; /* again: a no-op */
    }
    /* Altered after signing: still refused. */
    g_blob[len - SIG_RECORD_LEN - 1u] ^= 0x01u;
    if (wasmos_app_parse(g_blob, len, &desc) != 0 ||
        wasmos_app_trust(&desc) != WASMOS_APP_TRUST_INVALID) {
        return __LINE__;
    }
    /* The system key is compiled in: registering it is answered SYSTEM_KEY and
     * changes nothing -- it still grants privilege and takes no table slot.
     * Regression: PR #102 review -- it was answered OK, so the keyring counted
     * it as a registered key the kernel never held. */
    uint8_t system_der[44];
    key_der(SYSTEM_SEED, system_der);
    len = sign_blob(build(1, aot, 1, 0));
    if (wasmos_app_trust_register(system_der, sizeof(system_der)) != WASMOS_ERR_KERNEL_SYSTEM_KEY ||
        wasmos_app_parse(g_blob, len, &desc) != 0 ||
        wasmos_app_trust(&desc) != WASMOS_APP_TRUST_SYSTEM) {
        return __LINE__;
    }
    /* Only an Ed25519 SubjectPublicKeyInfo is accepted. */
    uint8_t bad[44];
    memcpy(bad, der, sizeof(bad));
    bad[8] ^= 0x01u;
    if (wasmos_app_trust_register(bad, sizeof(bad)) != WASMOS_ERR_KERNEL_KEY_UNSUPPORTED ||
        wasmos_app_trust_register(der, 43u) != WASMOS_ERR_KERNEL_KEY_UNSUPPORTED) {
        return __LINE__;
    }
    /* The table holds a bounded number of keys. */
    int full = 0;
    for (uint32_t i = 0; i < 64u && !full; ++i) {
        uint8_t more[44];
        key_der((uint8_t)(0x41u + i), more);
        int rc = wasmos_app_trust_register(more, sizeof(more));
        if (rc == WASMOS_ERR_KERNEL_KEYRING_FULL) {
            full = 1;
        } else if (rc != WASMOS_OK) {
            return __LINE__;
        }
    }
    if (!full || wasmos_app_trust_register(der, sizeof(der)) != WASMOS_OK) {
        return __LINE__; /* full, and a registered key still is */
    }
    /* The host call's way in needs keyring.register (stubs_app_runtime.c). */
    extern uint32_t stubs_app_keyring_context;
    stubs_app_keyring_context = 7u;
    /* Authorization comes first: an unauthorized caller learns nothing about its
     * arguments. Regression: PR #102 review -- the wrappers checked the length
     * first and answered KEY_UNSUPPORTED to any caller. */
    if (wasmos_app_keyring_authorized(8u) || !wasmos_app_keyring_authorized(7u)) {
        return __LINE__;
    }
    if (wasmos_app_trust_register_as(8u, der, sizeof(der)) != WASMOS_ERR_KERNEL_NOT_AUTHORIZED ||
        wasmos_app_trust_register_as(8u, der, 43u) != WASMOS_ERR_KERNEL_NOT_AUTHORIZED ||
        wasmos_app_trust_register_as(7u, der, sizeof(der)) != WASMOS_OK ||
        wasmos_app_trust_register_as(7u, der, 43u) != WASMOS_ERR_KERNEL_KEY_UNSUPPORTED) {
        return __LINE__;
    }
    return 0;
}

/* Regression: 2026-12-06-aot-stale-hostcall-table -- an AOT binary rebinds its
 * imports by POSITION in the host-call table, and the package recorded no
 * identity of the table it was compiled against: a binary built before a host
 * call was added, removed or re-signatured bound its imports to the wrong
 * kernel functions, in code trusted like a native image. A binary whose tag is
 * not this kernel's table runs from the bytecode instead. */
static int test_a_binary_for_another_hostcall_table_runs_from_bytecode(void) {
    const test_aot_t aot[] = {{EM_X86_64, "x86code", WASMOS_HOSTCALL_ABI_TAG ^ 0x1u, 0u},
                              {EM_AARCH64, "a64", 0u, 0u}};
    uint32_t len = sign_blob(build(2, aot, 2, 0));
    wasmos_app_desc_t desc;
    if (wasmos_app_parse(g_blob, len, &desc) != 0) {
        return __LINE__;
    }
    if (select_for(&desc, EM_X86_64, 0) != WASMOS_APP_AOT_STALE_ABI) {
        return __LINE__;
    }
    if (select_for(&desc, EM_AARCH64, "a64") != WASMOS_APP_AOT_SELECTED) {
        return __LINE__;
    }
    return 0;
}

/* A record without a table tag is malformed, like one without a machine. */
static int test_a_record_without_a_hostcall_table_tag_is_refused(void) {
    const test_aot_t aot[] = {{EM_X86_64, "x86code", 0u, 0u}};
    uint32_t len = build(1, aot, 1, 0);
    /* The record follows the header, "t", "m", the two hints and the payload;
     * its tag is its last four bytes. */
    uint32_t tag_off = (uint32_t)sizeof(test_header_t) + 1u + 1u + 24u + 4u + AOT_RECORD_TAG_OFF;
    memset(&g_blob[tag_off], 0, 4);
    wasmos_app_desc_t desc;
    if (wasmos_app_parse(g_blob, len, &desc) == 0) {
        return __LINE__;
    }
    return 0;
}

/* A record names the CPU features its code requires, and the kernel hands the
 * binary over only when the system offers every one of them: an aarch64 binary
 * that requires LSE is SELECTED on an LSE system and CPU_FEATURES (compiled at
 * load) on one without, as is one requiring a feature this kernel does not
 * know. A baseline binary runs everywhere. */
static int test_a_record_requiring_a_missing_cpu_feature_runs_from_bytecode(void) {
    const test_aot_t aot[] = {{EM_X86_64, "x86code", 0u, 0u},
                              {EM_AARCH64, "a64lse", 0u, WASMOS_APP_CPU_AARCH64_LSE}};
    uint32_t len = sign_blob(build(2, aot, 2, 0));
    wasmos_app_desc_t desc;
    int rc = 0;
    if (wasmos_app_parse(g_blob, len, &desc) != 0 ||
        desc.compiled[1].cpu_features != WASMOS_APP_CPU_AARCH64_LSE ||
        desc.compiled[0].cpu_features != 0u) {
        rc = __LINE__;
    }
    g_offer = 0u;
    if (rc == 0 && (select_for(&desc, EM_AARCH64, 0) != WASMOS_APP_AOT_CPU_FEATURES ||
                    select_for(&desc, EM_X86_64, "x86code") != WASMOS_APP_AOT_SELECTED)) {
        rc = __LINE__;
    }
    g_offer = WASMOS_APP_CPU_AARCH64_LSE;
    if (rc == 0 && select_for(&desc, EM_AARCH64, "a64lse") != WASMOS_APP_AOT_SELECTED) {
        rc = __LINE__;
    }
    g_offer = WASMOS_APP_CPU_AARCH64_LSE | 0x40u;
    if (rc == 0 && select_for(&desc, EM_AARCH64, "a64lse") != WASMOS_APP_AOT_SELECTED) {
        rc = __LINE__;
    }
    const test_aot_t unknown[] = {{EM_AARCH64, "a64", 0u, WASMOS_APP_CPU_AARCH64_LSE | 0x80u}};
    len = sign_blob(build(1, unknown, 1, 0));
    g_offer = WASMOS_APP_CPU_AARCH64_LSE;
    if (rc == 0 && (wasmos_app_parse(g_blob, len, &desc) != 0 ||
                    select_for(&desc, EM_AARCH64, 0) != WASMOS_APP_AOT_CPU_FEATURES)) {
        rc = __LINE__;
    }
    /* A stale table outranks the features: the binary is unusable either way. */
    const test_aot_t stale[] = {{EM_AARCH64, "a64", 0x0BADAB10u, WASMOS_APP_CPU_AARCH64_LSE}};
    len = sign_blob(build(1, stale, 1, 0));
    g_offer = 0u;
    if (rc == 0 && (wasmos_app_parse(g_blob, len, &desc) != 0 ||
                    select_for(&desc, EM_AARCH64, 0) != WASMOS_APP_AOT_STALE_ABI)) {
        rc = __LINE__;
    }
    g_offer = 0u;
    return rc;
}

/* The CPU features are part of the signed bytes: clearing a record's LSE
 * requirement after signing, which would hand LSE code to a CPU without it,
 * makes the signature fail and the package untrusted, so its binary is not
 * used. */
static int test_the_cpu_feature_tag_is_signed(void) {
    const test_aot_t aot[] = {{EM_AARCH64, "a64lse", 0u, WASMOS_APP_CPU_AARCH64_LSE}};
    uint32_t len = sign_blob(build(1, aot, 1, 0));
    wasmos_app_desc_t desc;
    if (wasmos_app_parse(g_blob, len, &desc) != 0 ||
        wasmos_app_trust(&desc) != WASMOS_APP_TRUST_SYSTEM) {
        return __LINE__;
    }
    uint32_t features_off =
        (uint32_t)sizeof(test_header_t) + 1u + 1u + 24u + 4u + AOT_RECORD_FEATURES_OFF;
    uint32_t zero = 0u;
    memcpy(&g_blob[features_off], &zero, sizeof(zero));
    if (wasmos_app_parse(g_blob, len, &desc) != 0 || desc.compiled[0].cpu_features != 0u ||
        wasmos_app_trust(&desc) != WASMOS_APP_TRUST_INVALID ||
        select_for(&desc, EM_AARCH64, 0) != WASMOS_APP_AOT_UNTRUSTED) {
        return __LINE__;
    }
    return 0;
}

/* A version 16 package's records end at the host-call table tag; its binaries
 * require no CPU feature and run on every CPU of their architecture. */
static int test_a_version_16_record_is_the_baseline(void) {
    const test_aot_t aot[] = {{EM_X86_64, "x86code", 0u, 0u}, {EM_AARCH64, "a64", 0u, 0u}};
    g_version = 16u;
    uint32_t len = sign_blob(build(2, aot, 2, 0));
    g_version = WASMOS_APP_VERSION;
    wasmos_app_desc_t desc;
    g_offer = 0u;
    if (wasmos_app_parse(g_blob, len, &desc) != 0 || desc.compiled_count != 2u ||
        desc.compiled[0].cpu_features != 0u || desc.compiled[1].cpu_features != 0u ||
        select_for(&desc, EM_X86_64, "x86code") != WASMOS_APP_AOT_SELECTED ||
        select_for(&desc, EM_AARCH64, "a64") != WASMOS_APP_AOT_SELECTED) {
        return __LINE__;
    }
    return 0;
}

int main(void) {
    /* Randomized order: a case that leaks state must not be able to make its
     * neighbour pass. Replay a failure with WASMOS_TEST_SEED. */
    static const wasmos_test_case_t cases[] = {
        WASMOS_TEST_CASE(test_each_architecture_gets_its_own_binary),
        WASMOS_TEST_CASE(test_a_binary_for_another_architecture_is_not_selected),
        WASMOS_TEST_CASE(test_no_binaries),
        WASMOS_TEST_CASE(test_the_signature_follows_the_binaries),
        WASMOS_TEST_CASE(test_two_binaries_for_one_architecture_are_refused),
        WASMOS_TEST_CASE(test_an_untagged_or_empty_record_is_refused),
        WASMOS_TEST_CASE(test_count_above_capacity_is_refused),
        WASMOS_TEST_CASE(test_truncated_table_or_binary_is_refused),
        WASMOS_TEST_CASE(test_an_unsigned_package_runs_no_aot_binary),
        WASMOS_TEST_CASE(test_a_package_altered_after_signing_runs_no_aot_binary),
        WASMOS_TEST_CASE(test_a_signed_package_runs_its_own_binary_only),
        WASMOS_TEST_CASE(test_a_binary_for_another_hostcall_table_runs_from_bytecode),
        WASMOS_TEST_CASE(test_a_record_without_a_hostcall_table_tag_is_refused),
        WASMOS_TEST_CASE(test_the_signing_key_decides_the_trust),
        WASMOS_TEST_CASE(test_an_unsigned_package_is_admitted_untrusted),
        WASMOS_TEST_CASE(test_an_altered_signed_package_is_refused),
        WASMOS_TEST_CASE(test_signature_records_are_checked),
        WASMOS_TEST_CASE(test_a_registered_key_makes_a_publisher),
        WASMOS_TEST_CASE(test_a_record_requiring_a_missing_cpu_feature_runs_from_bytecode),
        WASMOS_TEST_CASE(test_the_cpu_feature_tag_is_signed),
        WASMOS_TEST_CASE(test_a_version_16_record_is_the_baseline),
    };
    const int groups = (int)(sizeof(cases) / sizeof(cases[0]));
    if (wasmos_test_run_all(cases, groups) != 0) {
        return 1;
    }
    printf("test_wasmos_app_aot: %d groups passed\n", groups);
    return 0;
}
