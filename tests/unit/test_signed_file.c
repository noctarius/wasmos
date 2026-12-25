/* test_signed_file.c - the kernel's check of a signed file
 * (wasmos_signed_file_verify, src/kernel/wasmos_app.c;
 * src/drivers/include/wasmos_signed_file_format.h): the container it accepts,
 * and the trust it decides with the keys packages are checked with.
 *
 * The system key is the host tests' (stubs_signing_pubkey.c: the public key of
 * the seed 00 01 02 ... 1f), so a file signed with that seed is SYSTEM; a key
 * registered with wasmos_app_trust_register makes PUBLISHER; any other key, or
 * one altered byte, is INVALID. A file of another shape is refused outright. */

#include "wasmos_app.h"

#include <stdint.h>
#include <stdio.h>
#include <string.h>

#include "monocypher-ed25519.h"
#include "monocypher.h"
#include "test_shuffle.h"

static const uint8_t k_spki_prefix[12] = {
    0x30, 0x2a, 0x30, 0x05, 0x06, 0x03, 0x2b, 0x65, 0x70, 0x03, 0x21, 0x00};

static uint8_t g_file[512];

/* The Ed25519 key of `seed`: its secret, DER SubjectPublicKeyInfo and key id. */
static void key_of(const uint8_t seed_in[32], uint8_t secret[64], uint8_t der[44],
                   uint8_t id[WASMOS_APP_SIG_KEY_ID_LEN]) {
    uint8_t seed[32];
    uint8_t pub[32];
    uint8_t hash[32];
    memcpy(seed, seed_in, sizeof(seed));
    crypto_ed25519_key_pair(secret, pub, seed);
    memcpy(der, k_spki_prefix, sizeof(k_spki_prefix));
    memcpy(der + sizeof(k_spki_prefix), pub, sizeof(pub));
    crypto_blake2b(hash, sizeof(hash), der, 44u);
    memcpy(id, hash, WASMOS_APP_SIG_KEY_ID_LEN);
}

static void system_seed(uint8_t seed[32]) {
    for (uint32_t i = 0; i < 32u; ++i)
        seed[i] = (uint8_t)i;
}

static void filled_seed(uint8_t seed[32], uint8_t byte) {
    memset(seed, byte, 32);
}

/* A signed file of `kind` around `payload` (`len` bytes), declaring an Ed25519
 * record when `signed_file`. Returns the length before any record. */
static uint32_t build(uint32_t kind, const char* payload, uint32_t len, int signed_file) {
    wasmos_signed_file_header_t hdr;
    memset(&hdr, 0, sizeof(hdr));
    memcpy(hdr.magic, WASMOS_SIGNED_FILE_MAGIC, WASMOS_SIGNED_FILE_MAGIC_LEN);
    hdr.version = WASMOS_SIGNED_FILE_VERSION;
    hdr.header_size = (uint16_t)sizeof(hdr);
    hdr.kind = kind;
    hdr.payload_size = len;
    hdr.signature_size = signed_file ? WASMOS_APP_SIG_HEAD_LEN + 64u : 0u;
    memcpy(g_file, &hdr, sizeof(hdr));
    memcpy(g_file + sizeof(hdr), payload, len);
    return (uint32_t)sizeof(hdr) + len;
}

/* Append the Ed25519 record of `seed` over the first `len` bytes; returns the
 * file's length. */
static uint32_t sign(uint32_t len, const uint8_t seed[32]) {
    uint8_t secret[64];
    uint8_t der[44];
    uint8_t id[WASMOS_APP_SIG_KEY_ID_LEN];
    key_of(seed, secret, der, id);
    const uint16_t head[2] = {WASMOS_APP_SIG_ALG_ED25519, 64u};
    memcpy(&g_file[len], head, sizeof(head));
    memcpy(&g_file[len + 4u], id, WASMOS_APP_SIG_KEY_ID_LEN);
    crypto_ed25519_sign(&g_file[len + WASMOS_APP_SIG_HEAD_LEN], secret, g_file, len);
    return len + WASMOS_APP_SIG_HEAD_LEN + 64u;
}

static uint32_t system_signed(const char* payload, uint32_t len) {
    uint8_t seed[32];
    system_seed(seed);
    return sign(build(WASMOS_SIGNED_FILE_KIND_APP_CATALOG, payload, len, 1), seed);
}

static int test_a_system_signed_file_is_system_and_hands_over_its_payload(void) {
    wasmos_signed_file_view_t v;
    const uint32_t len = system_signed("catalog", 7u);
    uint8_t seed[32], secret[64], der[44], id[WASMOS_APP_SIG_KEY_ID_LEN];
    system_seed(seed);
    key_of(seed, secret, der, id);
    if (wasmos_signed_file_verify(g_file, len, WASMOS_SIGNED_FILE_KIND_APP_CATALOG, &v) != 0 ||
        v.trust != WASMOS_APP_TRUST_SYSTEM || v.payload_size != 7u ||
        v.payload != g_file + sizeof(wasmos_signed_file_header_t) ||
        memcmp(v.payload, "catalog", 7u) != 0 || memcmp(v.key_id, id, sizeof(id)) != 0)
        return __LINE__;
    return 0;
}

static int test_one_altered_payload_byte_makes_it_invalid(void) {
    wasmos_signed_file_view_t v;
    const uint32_t len = system_signed("catalog", 7u);
    g_file[sizeof(wasmos_signed_file_header_t) + 3u] ^= 0x01u;
    if (wasmos_signed_file_verify(g_file, len, WASMOS_SIGNED_FILE_KIND_APP_CATALOG, &v) != 0 ||
        v.trust != WASMOS_APP_TRUST_INVALID)
        return __LINE__;
    return 0;
}

static int test_an_altered_signature_makes_it_invalid(void) {
    wasmos_signed_file_view_t v;
    const uint32_t len = system_signed("catalog", 7u);
    g_file[len - 1u] ^= 0x80u;
    if (wasmos_signed_file_verify(g_file, len, WASMOS_SIGNED_FILE_KIND_APP_CATALOG, &v) != 0 ||
        v.trust != WASMOS_APP_TRUST_INVALID)
        return __LINE__;
    return 0;
}

static int test_an_unknown_key_is_invalid_and_a_registered_one_publisher(void) {
    wasmos_signed_file_view_t v;
    uint8_t seed[32], secret[64], der[44], id[WASMOS_APP_SIG_KEY_ID_LEN];
    filled_seed(seed, 0x51u);
    key_of(seed, secret, der, id);
    const uint32_t len = sign(build(WASMOS_SIGNED_FILE_KIND_APP_CATALOG, "abc", 3u, 1), seed);
    if (wasmos_signed_file_verify(g_file, len, WASMOS_SIGNED_FILE_KIND_APP_CATALOG, &v) != 0 ||
        v.trust != WASMOS_APP_TRUST_INVALID || memcmp(v.key_id, id, sizeof(id)) != 0)
        return __LINE__;
    if (wasmos_app_trust_register(der, sizeof(der)) != WASMOS_OK ||
        wasmos_signed_file_verify(g_file, len, WASMOS_SIGNED_FILE_KIND_APP_CATALOG, &v) != 0 ||
        v.trust != WASMOS_APP_TRUST_PUBLISHER)
        return __LINE__;
    return 0;
}

static int test_an_unsigned_file_is_unsigned(void) {
    wasmos_signed_file_view_t v;
    static const uint8_t zero[WASMOS_APP_SIG_KEY_ID_LEN] = {0};
    const uint32_t len = build(WASMOS_SIGNED_FILE_KIND_APP_CATALOG, "abc", 3u, 0);
    if (wasmos_signed_file_verify(g_file, len, WASMOS_SIGNED_FILE_KIND_APP_CATALOG, &v) != 0 ||
        v.trust != WASMOS_APP_TRUST_UNSIGNED || v.payload_size != 3u ||
        memcmp(v.key_id, zero, sizeof(zero)) != 0)
        return __LINE__;
    return 0;
}

static int test_another_kind_or_magic_is_refused(void) {
    wasmos_signed_file_view_t v;
    const uint32_t len = system_signed("catalog", 7u);
    if (wasmos_signed_file_verify(g_file, len, 2u, &v) != WASMOS_ERR_PROC_PM_SIGNED_FILE_BAD_FORMAT)
        return __LINE__;
    g_file[0] = 'X';
    if (wasmos_signed_file_verify(g_file, len, WASMOS_SIGNED_FILE_KIND_APP_CATALOG, &v) !=
        WASMOS_ERR_PROC_PM_SIGNED_FILE_BAD_FORMAT)
        return __LINE__;
    /* A version or header size of another layout. */
    (void)system_signed("catalog", 7u);
    wasmos_signed_file_header_t hdr;
    memcpy(&hdr, g_file, sizeof(hdr));
    hdr.version = 2u;
    memcpy(g_file, &hdr, sizeof(hdr));
    if (wasmos_signed_file_verify(g_file, len, WASMOS_SIGNED_FILE_KIND_APP_CATALOG, &v) !=
        WASMOS_ERR_PROC_PM_SIGNED_FILE_BAD_FORMAT)
        return __LINE__;
    hdr.version = WASMOS_SIGNED_FILE_VERSION;
    hdr.header_size = (uint16_t)(sizeof(hdr) + 4u);
    memcpy(g_file, &hdr, sizeof(hdr));
    if (wasmos_signed_file_verify(g_file, len, WASMOS_SIGNED_FILE_KIND_APP_CATALOG, &v) !=
        WASMOS_ERR_PROC_PM_SIGNED_FILE_BAD_FORMAT)
        return __LINE__;
    return 0;
}

static int test_a_truncated_or_padded_file_is_refused(void) {
    wasmos_signed_file_view_t v;
    const uint32_t len = system_signed("catalog", 7u);
    for (uint32_t cut = 1; cut <= len; ++cut)
        if (wasmos_signed_file_verify(g_file, len - cut, WASMOS_SIGNED_FILE_KIND_APP_CATALOG, &v) !=
            WASMOS_ERR_PROC_PM_SIGNED_FILE_BAD_FORMAT)
            return __LINE__;
    if (wasmos_signed_file_verify(g_file, len + 1u, WASMOS_SIGNED_FILE_KIND_APP_CATALOG, &v) !=
        WASMOS_ERR_PROC_PM_SIGNED_FILE_BAD_FORMAT)
        return __LINE__;
    return 0;
}

static int test_a_signature_size_that_disagrees_is_refused(void) {
    wasmos_signed_file_view_t v;
    wasmos_signed_file_header_t hdr;
    /* The record's own length field and the header's signature_size disagree:
     * the header says a longer record than the bytes hold, then a shorter one
     * with the payload taking up the difference. */
    uint32_t len = system_signed("catalog", 7u);
    memcpy(&hdr, g_file, sizeof(hdr));
    hdr.signature_size += 4u;
    memcpy(g_file, &hdr, sizeof(hdr));
    if (wasmos_signed_file_verify(g_file, len + 4u, WASMOS_SIGNED_FILE_KIND_APP_CATALOG, &v) !=
        WASMOS_ERR_PROC_PM_SIGNED_FILE_BAD_FORMAT)
        return __LINE__;
    len = system_signed("catalog", 7u);
    memcpy(&hdr, g_file, sizeof(hdr));
    hdr.signature_size -= 4u;
    hdr.payload_size += 4u;
    memcpy(g_file, &hdr, sizeof(hdr));
    if (wasmos_signed_file_verify(g_file, len, WASMOS_SIGNED_FILE_KIND_APP_CATALOG, &v) !=
        WASMOS_ERR_PROC_PM_SIGNED_FILE_BAD_FORMAT)
        return __LINE__;
    /* A record too short to hold its head. */
    len = build(WASMOS_SIGNED_FILE_KIND_APP_CATALOG, "abc", 3u, 0);
    memcpy(&hdr, g_file, sizeof(hdr));
    hdr.signature_size = 8u;
    memcpy(g_file, &hdr, sizeof(hdr));
    memset(g_file + len, 0, 8u);
    if (wasmos_signed_file_verify(g_file, len + 8u, WASMOS_SIGNED_FILE_KIND_APP_CATALOG, &v) !=
        WASMOS_ERR_PROC_PM_SIGNED_FILE_BAD_FORMAT)
        return __LINE__;
    return 0;
}

static int test_a_payload_past_the_limit_is_refused(void) {
    wasmos_signed_file_view_t v;
    wasmos_signed_file_header_t hdr;
    (void)build(WASMOS_SIGNED_FILE_KIND_APP_CATALOG, "abc", 3u, 0);
    memcpy(&hdr, g_file, sizeof(hdr));
    hdr.payload_size = WASMOS_SIGNED_FILE_MAX_PAYLOAD + 1u;
    memcpy(g_file, &hdr, sizeof(hdr));
    /* The sizes add up to the size given; the limit alone refuses it, before
     * any payload byte is read. */
    if (wasmos_signed_file_verify(g_file,
                                  (uint32_t)sizeof(hdr) + hdr.payload_size,
                                  WASMOS_SIGNED_FILE_KIND_APP_CATALOG,
                                  &v) != WASMOS_ERR_PROC_PM_SIGNED_FILE_BAD_FORMAT)
        return __LINE__;
    /* Sizes whose 32-bit sum wraps to the file's size are not taken for it. */
    hdr.payload_size = 3u;
    hdr.signature_size = 0u - (uint32_t)sizeof(hdr) - 3u;
    memcpy(g_file, &hdr, sizeof(hdr));
    if (wasmos_signed_file_verify(g_file, 0u, WASMOS_SIGNED_FILE_KIND_APP_CATALOG, &v) !=
        WASMOS_ERR_PROC_PM_SIGNED_FILE_BAD_FORMAT)
        return __LINE__;
    return 0;
}

int main(void) {
    static const wasmos_test_case_t cases[] = {
        WASMOS_TEST_CASE(test_a_system_signed_file_is_system_and_hands_over_its_payload),
        WASMOS_TEST_CASE(test_one_altered_payload_byte_makes_it_invalid),
        WASMOS_TEST_CASE(test_an_altered_signature_makes_it_invalid),
        WASMOS_TEST_CASE(test_an_unknown_key_is_invalid_and_a_registered_one_publisher),
        WASMOS_TEST_CASE(test_an_unsigned_file_is_unsigned),
        WASMOS_TEST_CASE(test_another_kind_or_magic_is_refused),
        WASMOS_TEST_CASE(test_a_truncated_or_padded_file_is_refused),
        WASMOS_TEST_CASE(test_a_signature_size_that_disagrees_is_refused),
        WASMOS_TEST_CASE(test_a_payload_past_the_limit_is_refused),
    };
    const int groups = (int)(sizeof(cases) / sizeof(cases[0]));
    if (wasmos_test_run_all(cases, groups) != 0)
        return 1;
    printf("test_signed_file: %d groups passed\n", groups);
    return 0;
}
