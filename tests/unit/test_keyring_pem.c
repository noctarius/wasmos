/* test_keyring_pem.c - the keyring's pure helpers (src/services/keyring/
 * keyring_pem.c): reading a PEM public key, recognising its algorithm,
 * deriving its key id as the kernel and the packer do, picking key files out
 * of a directory listing, reading and writing the package allowlist, and
 * decoding the certificates of a PEM bundle.
 * Regression: 2026-11-28-keyring (the service that makes publisher keys
 * trusted); 2026-11-28-start-anyway (the allowlist); #1049 (the TLS CA roots
 * the keyring publishes). */

#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "keyring_pem.h"
#include "test_shuffle.h"

#define CHECK(cond, msg)                                                                           \
    do {                                                                                           \
        if (!(cond)) {                                                                             \
            fprintf(stderr, "FAIL %s:%d: %s\n", __FILE__, __LINE__, msg);                          \
            abort();                                                                               \
        }                                                                                          \
    } while (0)

/* make_wasmos_app --pubkey-pem of the test seed 00 01 ... 1f, the system key of
 * tests/unit/stubs_signing_pubkey.c, whose id the kernel stub also carries. */
static const char k_ed25519_pem[] = "-----BEGIN PUBLIC KEY-----\n"
                                    "MCowBQYDK2VwAyEAA6EHv/POEL4dcN0Y50vAmWfk1jCbpQ1fHdyGZBJVMbg=\n"
                                    "-----END PUBLIC KEY-----\n";
static const uint8_t k_ed25519_id[KEYRING_KEY_ID_LEN] = {
    0x40, 0x2d, 0x8a, 0xb0, 0x0f, 0xef, 0xe6, 0xc9, 0x01, 0x52, 0x29, 0x75, 0xbd, 0xd2, 0xfd, 0xda};

/* A 2048-bit RSA public key (openssl rsa -pubout), a throwaway test key. */
static const char k_rsa_pem[] = "-----BEGIN PUBLIC KEY-----\n"
                                "MIIBIjANBgkqhkiG9w0BAQEFAAOCAQ8AMIIBCgKCAQEAlY0mtYdWemasPCus4Hne\n"
                                "k27aWJhJ+oWy+2pemahbkr++9JYuPuzc6A5KV8fwnGZcHjcca13ZJpjyuyA7aTvW\n"
                                "6ms3q0vY9/p50ZW/VNdh4DSdIvON0DUDc29t3obWfQdNM/fhAvJxHqe9z7vu4w40\n"
                                "jwwWxseLJJmaNrt0wpu7tMaUc6ouekBRrBSji2RIHw5EonB+/rEYXl9AaQpRTlEV\n"
                                "WR0Lr15Mnw3dQ7H8IpeqNhvmrXfV/Kti+LKG20QbVhz3cgIZSccbJkJP8TjoksTw\n"
                                "N7YrFk99i6sunboaarmn+eKzPiSXLv7t96llNyms3hHIUSidGRfeQWDeRLHFfXuN\n"
                                "bwIDAQAB\n"
                                "-----END PUBLIC KEY-----\n";

static void test_an_ed25519_key_reads_as_the_packer_wrote_it(void) {
    uint8_t der[128];
    int32_t len =
        keyring_pem_to_der(k_ed25519_pem, (uint32_t)strlen(k_ed25519_pem), der, sizeof(der));
    CHECK(len == 44, "an Ed25519 SubjectPublicKeyInfo is 44 bytes");
    CHECK(keyring_der_kind(der, (uint32_t)len) == KEYRING_KEY_ED25519, "recognised as Ed25519");
    uint8_t id[KEYRING_KEY_ID_LEN];
    keyring_key_id(der, (uint32_t)len, id);
    CHECK(memcmp(id, k_ed25519_id, sizeof(id)) == 0, "the key id is the kernel's and the packer's");
}

static void test_an_rsa_key_is_recognised(void) {
    uint8_t der[1024];
    int32_t len = keyring_pem_to_der(k_rsa_pem, (uint32_t)strlen(k_rsa_pem), der, sizeof(der));
    CHECK(len == 294, "a 2048-bit RSA SubjectPublicKeyInfo is 294 bytes");
    CHECK(keyring_der_kind(der, (uint32_t)len) == KEYRING_KEY_RSA, "recognised as RSA");
}

static void test_malformed_pem_is_refused(void) {
    uint8_t der[128];
    static const char no_end[] = "-----BEGIN PUBLIC KEY-----\nMCowBQYDK2VwAyEA\n";
    static const char bad_char[] =
        "-----BEGIN PUBLIC KEY-----\nMCow*QYDK2VwAyEA\n-----END PUBLIC KEY-----\n";
    static const char after_pad[] =
        "-----BEGIN PUBLIC KEY-----\nMCo=wBQY\n-----END PUBLIC KEY-----\n";
    CHECK(keyring_pem_to_der(no_end, sizeof(no_end) - 1u, der, sizeof(der)) == -1, "no end line");
    CHECK(keyring_pem_to_der(bad_char, sizeof(bad_char) - 1u, der, sizeof(der)) == -1,
          "a character outside base64");
    CHECK(keyring_pem_to_der(after_pad, sizeof(after_pad) - 1u, der, sizeof(der)) == -1,
          "data after padding");
    CHECK(keyring_pem_to_der(k_ed25519_pem, (uint32_t)strlen(k_ed25519_pem), der, 43u) == -1,
          "a key larger than the buffer");
    uint8_t bogus[44] = {0x30, 0x2a};
    CHECK(keyring_der_kind(bogus, sizeof(bogus)) == KEYRING_KEY_UNKNOWN, "an unknown key");
}

static void test_only_pem_files_are_picked_from_a_listing(void) {
    static const char listing[] = "system.pem\nsub/\nREADME\napps.pem\r\nx.pem/\n.pem\nlast.pem";
    char name[16];
    uint32_t pos = 0;
    CHECK(keyring_listing_next(listing, sizeof(listing) - 1u, &pos, name, sizeof(name)) == 1 &&
              strcmp(name, "system.pem") == 0,
          "the first key file");
    CHECK(keyring_listing_next(listing, sizeof(listing) - 1u, &pos, name, sizeof(name)) == 1 &&
              strcmp(name, "apps.pem") == 0,
          "a directory and another file are skipped, a CR is trimmed");
    CHECK(keyring_listing_next(listing, sizeof(listing) - 1u, &pos, name, sizeof(name)) == 1 &&
              strcmp(name, "last.pem") == 0,
          "a directory named .pem and a bare .pem are skipped; no final newline needed");
    CHECK(keyring_listing_next(listing, sizeof(listing) - 1u, &pos, name, sizeof(name)) == 0,
          "the end");
    pos = 0;
    CHECK(keyring_listing_next(listing, sizeof(listing) - 1u, &pos, name, 6u) == 0,
          "a name that does not fit is skipped");
}

/* A line written for a digest reads back as that digest; the reader skips what
 * is not a digest line and says so for a malformed one. */
static void test_an_allowlist_line_reads_back_as_its_digest(void) {
    uint8_t digest[KEYRING_DIGEST_LEN];
    for (uint32_t i = 0; i < KEYRING_DIGEST_LEN; ++i) {
        digest[i] = (uint8_t)(i * 7u + 3u);
    }
    char text[4 * KEYRING_ALLOW_LINE_MAX];
    uint32_t len = 0;
    static const char head[] = "# packages allowed to start anyway\n\n";
    memcpy(text, head, sizeof(head) - 1u);
    len += (uint32_t)sizeof(head) - 1u;
    static const char path[] = "/wasmos/apps/a\nb.wap";
    int32_t n = keyring_allow_line(
        digest, path, (uint32_t)sizeof(path) - 1u, text + len, (uint32_t)sizeof(text) - len);
    CHECK(n == (int32_t)(2u * KEYRING_DIGEST_LEN + 1u + sizeof(path) - 1u + 1u), "line length");
    CHECK(text[len + n - 1] == '\n', "a final newline");
    CHECK(memchr(text + len, '\n', (size_t)n - 1u) == NULL, "a newline in the path is not kept");
    len += (uint32_t)n;
    static const char bad[] = "not a digest\n";
    memcpy(text + len, bad, sizeof(bad) - 1u);
    len += (uint32_t)sizeof(bad) - 1u;
    /* A bare digest, upper case, without a final newline. */
    for (uint32_t i = 0; i < KEYRING_DIGEST_LEN; ++i) {
        static const char hex[] = "0123456789ABCDEF";
        text[len++] = hex[(uint8_t)(255u - i) >> 4];
        text[len++] = hex[(uint8_t)(255u - i) & 15u];
    }

    uint8_t got[KEYRING_DIGEST_LEN];
    char got_path[KEYRING_ALLOW_PATH_MAX + 1u];
    uint32_t pos = 0;
    CHECK(keyring_allow_next(text, len, &pos, got, got_path, sizeof(got_path)) == 1 &&
              memcmp(got, digest, sizeof(got)) == 0,
          "the written line reads back");
    CHECK(strcmp(got_path, "/wasmos/apps/a?b.wap") == 0, "with its path, the newline replaced");
    CHECK(keyring_allow_next(text, len, &pos, got, got_path, sizeof(got_path)) == -1,
          "a malformed line is reported");
    CHECK(keyring_allow_next(text, len, &pos, got, got_path, sizeof(got_path)) == 1 &&
              got[0] == 255u && got[63] == 192u && got_path[0] == '\0',
          "a bare upper-case digest at the end, without a path");
    CHECK(keyring_allow_next(text, len, &pos, got, got_path, sizeof(got_path)) == 0, "the end");
}

static void test_an_allowlist_line_must_fit(void) {
    uint8_t digest[KEYRING_DIGEST_LEN] = {0};
    char path[KEYRING_ALLOW_PATH_MAX + 1u];
    char out[KEYRING_ALLOW_LINE_MAX];
    memset(path, 'p', sizeof(path));
    CHECK(keyring_allow_line(digest, path, KEYRING_ALLOW_PATH_MAX, out, sizeof(out)) ==
              (int32_t)sizeof(out),
          "the longest path fits the longest line");
    CHECK(keyring_allow_line(digest, path, sizeof(path), out, sizeof(out)) == -1,
          "a longer path is refused");
    CHECK(keyring_allow_line(digest, path, 4u, out, 2u * KEYRING_DIGEST_LEN) == -1,
          "a line longer than the buffer is refused");
}

/* Regression: 2026-11-28-trust-withdraw -- a key or package is withdrawn by the
 * leading hex digits `trust list` shows. */
static void test_an_id_is_named_by_its_leading_hex_digits(void) {
    const uint8_t id[4] = {0xde, 0xad, 0x0b, 0xef};
    CHECK(keyring_hex_prefix_match("dead0bef", 8u, id, 4u) == 1, "the whole id");
    CHECK(keyring_hex_prefix_match("DEAD0BEF", 8u, id, 4u) == 1, "either case");
    CHECK(keyring_hex_prefix_match("dead0bee", 8u, id, 4u) == 0, "another id");
    CHECK(keyring_hex_prefix_match("dead0be", 7u, id, 4u) == -1, "fewer than 8 digits");
    CHECK(keyring_hex_prefix_match("dead0bef0", 9u, id, 4u) == -1, "longer than the id");
    CHECK(keyring_hex_prefix_match("dead0bez", 8u, id, 4u) == -1, "not hex");
    const uint8_t longer[8] = {0xde, 0xad, 0x0b, 0xef, 0x12, 0x34, 0x56, 0x78};
    CHECK(keyring_hex_prefix_match("dead0bef1", 9u, longer, 8u) == 1, "an odd digit count");
    CHECK(keyring_hex_prefix_match("dead0bef2", 9u, longer, 8u) == 0, "an odd digit differs");
}

static void test_a_key_file_is_named_by_its_id(void) {
    const uint8_t id[KEYRING_KEY_ID_LEN] = {0xde, 0xad, 0x0b, 0xef, 1, 2, 3};
    char name[13];
    keyring_key_file_name(id, 0u, name);
    CHECK(strcmp(name, "dead0bef.pem") == 0, "8 hex digits and .pem");
    /* Regression: PR #104 review -- a second key whose id began with the same 8
     * hex digits replaced the first key's file. A variant differs in its eighth
     * character, which is then no hex digit, so it is no other key's first name. */
    keyring_key_file_name(id, 1u, name);
    CHECK(strcmp(name, "dead0beg.pem") == 0, "the first variant");
    keyring_key_file_name(id, KEYRING_KEY_FILE_VARIANTS - 1u, name);
    CHECK(strcmp(name, "dead0bez.pem") == 0, "the last variant");
}

/* Regression: PR #104 review -- rewriting allow.lst from the keyring's table
 * dropped every line the table did not hold: an administrator's comments, and
 * lines the keyring could not read. */
static void test_a_rewrite_keeps_the_lines_the_keyring_does_not_own(void) {
    char digest_line[2u * KEYRING_DIGEST_LEN + 8u];
    memset(digest_line, 'a', 2u * KEYRING_DIGEST_LEN);
    memcpy(digest_line + 2u * KEYRING_DIGEST_LEN, " /x.wap\n", 8u);
    char text[512];
    uint32_t len = 0;
    static const char comment[] = "# allowed by the operator\n";
    static const char junk[] = "not a digest\n";
    memcpy(text + len, comment, sizeof(comment) - 1u);
    len += (uint32_t)sizeof(comment) - 1u;
    memcpy(text + len, digest_line, sizeof(digest_line));
    len += (uint32_t)sizeof(digest_line);
    text[len++] = '\n'; /* a blank line */
    memcpy(text + len, junk, sizeof(junk) - 1u);
    len += (uint32_t)sizeof(junk) - 1u;
    static const char tail[] = "# no final newline";
    memcpy(text + len, tail, sizeof(tail) - 1u);
    len += (uint32_t)sizeof(tail) - 1u;
    char out[256];
    uint32_t n = keyring_allow_kept(text, len, out, sizeof(out));
    static const char want[] = "# allowed by the operator\nnot a digest\n# no final newline\n";
    CHECK(n == sizeof(want) - 1u && memcmp(out, want, n) == 0,
          "comments and unreadable lines are kept, digests and blank lines are not");
    CHECK(keyring_allow_kept(text, len, out, 10u) == 0u, "a line that does not fit is dropped");
}

/* Regression: PR #102 review -- a listing longer than the keyring's buffer was
 * cut silently, and a name cut in mid-word could still end in ".pem". */
static void test_a_cut_listing_drops_its_partial_entry(void) {
    static const char listing[] = "a.pem\nvendor.pem";
    CHECK(keyring_listing_usable(listing, sizeof(listing) - 1u, 0) == sizeof(listing) - 1u,
          "a whole listing is read whole");
    CHECK(keyring_listing_usable(listing, sizeof(listing) - 1u, 1) == 6u,
          "a cut listing ends at its last newline");
    CHECK(keyring_listing_usable("vendor.pem", 10u, 1) == 0u,
          "a cut listing without a newline has no whole entry");
}

/* A listing longer than the keyring's buffer is cut where the backend refuses
 * the chunk that takes not even the next line (FS_SPAN_TOO_SMALL), keeping the
 * lines already read; a buffer that takes no line at all lists nothing. */
static void test_a_listing_refused_for_room_is_cut_not_failed(void) {
    uint32_t held = 0;
    CHECK(keyring_listing_chunk(0, 100, 7, 128u, &held) == KEYRING_LISTING_MORE && held == 100u,
          "a chunk that goes on asks for the next");
    CHECK(keyring_listing_chunk(1, 0, 0, 128u, &held) == KEYRING_LISTING_CUT && held == 100u,
          "a refusal for room after lines were read cuts the listing");
    held = 0;
    CHECK(keyring_listing_chunk(1, 0, 0, 128u, &held) == KEYRING_LISTING_BAD,
          "a refusal for room with no line read lists nothing");
    held = 0;
    CHECK(keyring_listing_chunk(0, 128, 9, 128u, &held) == KEYRING_LISTING_CUT,
          "a chunk that fills the buffer cuts the listing");
    held = 0;
    CHECK(keyring_listing_chunk(0, 40, 0, 128u, &held) == KEYRING_LISTING_WHOLE && held == 40u,
          "a chunk with no cursor completes it");
    held = 100;
    CHECK(keyring_listing_chunk(0, 29, 9, 128u, &held) == KEYRING_LISTING_BAD,
          "a chunk larger than the room left is out of range");
    held = 0;
    CHECK(keyring_listing_chunk(0, 0, 3, 128u, &held) == KEYRING_LISTING_CUT,
          "a chunk that brings nothing would never end, so it cuts");
}

/* A bundle as a CA bundle file may hold it: certificates between blocks of
 * other labels, a certificate whose base64 is broken, and a BEGIN line with
 * no END line. */
static const char k_bundle[] = "Some CA\n"
                               "-----BEGIN CERTIFICATE-----\n"
                               "AAEC\r\nAw==\n"
                               "-----END CERTIFICATE-----\n"
                               "-----BEGIN PRIVATE KEY-----\n"
                               "BQYH\n"
                               "-----END PRIVATE KEY-----\n"
                               "-----BEGIN TRUSTED CERTIFICATE-----\n"
                               "CAkK\n"
                               "-----END TRUSTED CERTIFICATE-----\n"
                               "-----BEGIN CERTIFICATE-----\n"
                               "A*AA\n"
                               "-----END CERTIFICATE-----\n"
                               "-----BEGIN CERTIFICATE-----\n"
                               "BAUG\n"
                               "BwgJ\n"
                               "-----END CERTIFICATE-----\n"
                               "-----BEGIN CERTIFICATE-----\n"
                               "CgsM\n";

static void test_a_bundle_yields_its_certificate_blocks_only(void) {
    const uint32_t len = (uint32_t)strlen(k_bundle);
    static const uint8_t first[] = {0, 1, 2, 3};
    static const uint8_t second[] = {4, 5, 6, 7, 8, 9};
    uint8_t der[16];
    uint32_t pos = 0;
    CHECK(keyring_pem_next_cert(k_bundle, len, &pos, der, sizeof(der)) == 4,
          "the first certificate decodes to its 4 bytes");
    CHECK(memcmp(der, first, sizeof(first)) == 0, "with its bytes");
    CHECK(keyring_pem_next_cert(k_bundle, len, &pos, der, sizeof(der)) == -1,
          "a certificate whose base64 is broken is reported, the private key and the "
          "TRUSTED CERTIFICATE passed over");
    CHECK(keyring_pem_next_cert(k_bundle, len, &pos, der, sizeof(der)) == 6,
          "the certificate after it decodes across its lines");
    CHECK(memcmp(der, second, sizeof(second)) == 0, "with its bytes");
    CHECK(keyring_pem_next_cert(k_bundle, len, &pos, der, sizeof(der)) == -1,
          "a BEGIN line with no END line is a malformed block");
    CHECK(keyring_pem_next_cert(k_bundle, len, &pos, der, sizeof(der)) == 0, "the bundle ends");
    CHECK(keyring_pem_next_cert(k_bundle, len, &pos, der, sizeof(der)) == 0, "and stays ended");
}

static void test_a_bundle_measures_as_it_decodes(void) {
    const uint32_t len = (uint32_t)strlen(k_bundle);
    uint32_t pos = 0;
    CHECK(keyring_pem_next_cert(k_bundle, len, &pos, NULL, 0) == 4, "measured without a buffer");
    CHECK(keyring_pem_next_cert(k_bundle, len, &pos, NULL, 0) == -1, "the broken one too");
    CHECK(keyring_pem_next_cert(k_bundle, len, &pos, NULL, 0) == 6, "and the last whole one");
    CHECK(keyring_pem_next_cert(k_bundle, len, &pos, NULL, 0) == -1, "the unterminated one");
    CHECK(keyring_pem_next_cert(k_bundle, len, &pos, NULL, 0) == 0, "then the end");
    uint8_t small[5];
    pos = 0;
    CHECK(keyring_pem_next_cert(k_bundle, len, &pos, small, sizeof(small)) == 4, "4 bytes fit 5");
    (void)keyring_pem_next_cert(k_bundle, len, &pos, small, sizeof(small));
    CHECK(keyring_pem_next_cert(k_bundle, len, &pos, small, sizeof(small)) == -1,
          "6 bytes do not fit 5");
    pos = 0;
    CHECK(keyring_pem_next_cert("no PEM here", 11u, &pos, NULL, 0) == 0, "no block at all");
}

/* A CERTIFICATE BEGIN with no END, then a whole certificate: the unterminated
 * block ends at the next BEGIN, and the certificate after it is kept.
 * Regression: #1061 -- the block ran to the next certificate's END line and
 * took that certificate with it. */
static void test_an_unterminated_block_does_not_hide_the_next(void) {
    static const char bundle[] = "-----BEGIN CERTIFICATE-----\n"
                                 "AAEC\n"
                                 "-----BEGIN CERTIFICATE-----\n"
                                 "BAUG\n"
                                 "-----END CERTIFICATE-----\n";
    uint8_t der[16];
    uint32_t pos = 0;
    const uint32_t len = (uint32_t)strlen(bundle);
    CHECK(keyring_pem_next_cert(bundle, len, &pos, der, sizeof(der)) == -1,
          "the unterminated block is reported");
    CHECK(keyring_pem_next_cert(bundle, len, &pos, der, sizeof(der)) == 3,
          "the certificate after it is whole");
    CHECK(der[0] == 4 && der[1] == 5 && der[2] == 6, "with its bytes");
    CHECK(keyring_pem_next_cert(bundle, len, &pos, der, sizeof(der)) == 0, "then the end");
}

/* A CERTIFICATE block closed by another label's END line is malformed, and the
 * walk goes on after that line rather than searching on for a matching END. */
static void test_a_mismatched_end_label_is_malformed(void) {
    static const char bundle[] = "-----BEGIN CERTIFICATE-----\n"
                                 "AAEC\n"
                                 "-----END PRIVATE KEY-----\n"
                                 "-----END CERTIFICATE-----\n"
                                 "-----BEGIN CERTIFICATE-----\n"
                                 "BAUG\n"
                                 "-----END CERTIFICATE-----\n";
    uint8_t der[16];
    uint32_t pos = 0;
    const uint32_t len = (uint32_t)strlen(bundle);
    CHECK(keyring_pem_next_cert(bundle, len, &pos, der, sizeof(der)) == -1,
          "the block closed by PRIVATE KEY is reported");
    CHECK(keyring_pem_next_cert(bundle, len, &pos, der, sizeof(der)) == 3,
          "the stray END line is no block, and the next certificate is whole");
    CHECK(keyring_pem_next_cert(bundle, len, &pos, der, sizeof(der)) == 0, "then the end");
}

/* The byte comparisons the scan made (keyring_pem.c, KEYRING_PEM_COUNT_WORK). */
extern uint64_t keyring_pem_work;

/* Walks `bundle` to its end: the blocks found and the comparisons made. */
static uint32_t walk(const char* bundle, uint32_t len, uint64_t* work) {
    uint32_t pos = 0;
    uint32_t blocks = 0;
    keyring_pem_work = 0;
    while (keyring_pem_next_cert(bundle, len, &pos, NULL, 0) != 0 && blocks <= len) {
        ++blocks;
    }
    *work = keyring_pem_work;
    return blocks;
}

/* Crafted bundles cost work linear in their length: each byte is compared a
 * bounded number of times however the markers are arranged. Regression:
 * #1061 -- a BEGIN without its END restarted the scan just after itself and
 * searched to the end of the bundle for an END, so BEGIN lines alone, or a
 * BEGIN followed by END lines of other labels, cost quadratic work at the
 * keyring's start. */
static void test_a_crafted_bundle_costs_linear_work(void) {
    static char bundle[4096u * 28u + 64u];
    const uint32_t blocks = 4096u;
    uint32_t len = 0;
    uint64_t work = 0;
    for (uint32_t i = 0; i < blocks; ++i) {
        memcpy(bundle + len, "-----BEGIN CERTIFICATE-----\n", 28u);
        len += 28u;
    }
    const uint32_t found = walk(bundle, len, &work);
    CHECK(work <= 64u * (uint64_t)len, "BEGIN lines alone: linear work");
    CHECK(found == blocks, "BEGIN lines alone: one malformed block each");

    len = 0;
    memcpy(bundle, "-----BEGIN CERTIFICATE-----\n", 28u);
    len = 28u;
    while (len + 26u <= sizeof(bundle) - 1u) {
        memcpy(bundle + len, "-----END PRIVATE KEY-----\n", 26u);
        len += 26u;
    }
    (void)walk(bundle, len, &work);
    CHECK(work <= 64u * (uint64_t)len, "END lines of another label: linear work");
}

int main(void) {
    static const wasmos_test_void_case_t cases[] = {
        WASMOS_TEST_CASE(test_an_ed25519_key_reads_as_the_packer_wrote_it),
        WASMOS_TEST_CASE(test_an_rsa_key_is_recognised),
        WASMOS_TEST_CASE(test_malformed_pem_is_refused),
        WASMOS_TEST_CASE(test_only_pem_files_are_picked_from_a_listing),
        WASMOS_TEST_CASE(test_an_allowlist_line_reads_back_as_its_digest),
        WASMOS_TEST_CASE(test_an_allowlist_line_must_fit),
        WASMOS_TEST_CASE(test_a_key_file_is_named_by_its_id),
        WASMOS_TEST_CASE(test_an_id_is_named_by_its_leading_hex_digits),

        WASMOS_TEST_CASE(test_a_cut_listing_drops_its_partial_entry),
        WASMOS_TEST_CASE(test_a_listing_refused_for_room_is_cut_not_failed),
        WASMOS_TEST_CASE(test_a_rewrite_keeps_the_lines_the_keyring_does_not_own),
        WASMOS_TEST_CASE(test_a_bundle_yields_its_certificate_blocks_only),
        WASMOS_TEST_CASE(test_a_bundle_measures_as_it_decodes),
        WASMOS_TEST_CASE(test_an_unterminated_block_does_not_hide_the_next),
        WASMOS_TEST_CASE(test_a_mismatched_end_label_is_malformed),
        WASMOS_TEST_CASE(test_a_crafted_bundle_costs_linear_work),
    };
    (void)wasmos_test_run_all_void(cases, (int)(sizeof(cases) / sizeof(cases[0])));
    printf("test_keyring_pem: ok\n");
    return 0;
}
