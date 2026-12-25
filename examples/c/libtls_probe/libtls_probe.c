/* libtls_probe - known-answer tests of libtls.wlp's crypto API
 * (wasmos/crypto.h; docs/architecture/41-dynamic-libraries.md,
 * "Native-Backed Libraries"): a position-independent main module whose
 * crypto runs in the library's native payload.
 *
 * Prints "libtls_probe: <name> ok" for each check that matched its expected
 * answer, "libtls_probe: <name> FAIL rc <code> <hex>" with what it got for one
 * that did not, and then "libtls_probe: <passed> passed <failed> failed". The
 * vectors are the ones the standards publish where they exist, cited at each,
 * and otherwise computed independently, as each says; the RSA signatures were
 * made once with OpenSSL from the keys below. The first line, "libtls_probe:
 * entropy available|unavailable", says whether the checks that draw
 * randomness ran or expected WASMOS_ERR_CRYPTO_NO_ENTROPY; such a check that
 * got it prints "ok no-entropy". */
#include <stdint.h>
#include <stdio.h>
#include <string.h>

#include "wasmos/crypto.h"
#include "wasmos/api.h"

static int g_passed;
static int g_failed;
/* Printed after "ok": " no-entropy" for a check that passed by answering
 * WASMOS_ERR_CRYPTO_NO_ENTROPY (check_ent), else empty. */
static const char* g_ok_suffix = "";

/* Decodes the hex string `hex` into `out`; returns the byte count. */
static uint32_t unhex(const char* hex, uint8_t* out) {
    uint32_t n = 0;
    for (; hex[0] && hex[1]; hex += 2) {
        uint8_t v = 0;
        for (int i = 0; i < 2; ++i) {
            char c = hex[i];
            v = (uint8_t)(v << 4 | (c <= '9' ? c - '0' : (c | 0x20) - 'a' + 10));
        }
        out[n++] = v;
    }
    return n;
}

/* Records check `name`: passed when `rc` is `want_rc` and, for `want_hex`, the
 * `len` bytes at `got` are those it names. */
static void check(const char* name, int32_t rc, int32_t want_rc, const uint8_t* got, uint32_t len,
                  const char* want_hex) {
    uint8_t want[512];
    int ok = rc == want_rc;
    if (ok && want_hex) {
        ok = unhex(want_hex, want) == len && memcmp(got, want, len) == 0;
    }
    if (ok) {
        ++g_passed;
        printf("libtls_probe: %s ok%s\n", name, g_ok_suffix);
        return;
    }
    ++g_failed;
    printf("libtls_probe: %s FAIL rc %d ", name, (int)rc);
    for (uint32_t i = 0; got && i < len && i < 80u; ++i) {
        printf("%02x", got[i]);
    }
    printf("\n");
}

/* Whether the kernel serves random_get (it fails on a CPU without a
 * random-number instruction, such as an aarch64 host CPU under HVF). Without
 * it every check that draws randomness -- key generation, and the blinding
 * mbedTLS applies to every elliptic-curve scalar multiplication -- expects
 * WASMOS_ERR_CRYPTO_NO_ENTROPY instead of its answer. */
static int g_entropy;

/* check() for a check that draws randomness. */
static void check_ent(const char* name, int32_t rc, int32_t want_rc, const uint8_t* got,
                      uint32_t len, const char* want_hex) {
    if (g_entropy) {
        check(name, rc, want_rc, got, len, want_hex);
    } else {
        g_ok_suffix = " no-entropy";
        check(name, rc, WASMOS_ERR_CRYPTO_NO_ENTROPY, NULL, 0u, NULL);
        g_ok_suffix = "";
    }
}

static const char k_abc[] = "abc";

/* FIPS 180-4 and FIPS 202 examples: the digests of "abc" (NIST, "Examples
 * with Intermediate Values", SHA-2 and SHA-3), and a refused short buffer. */
static void check_hashes(void) {
    static const struct {
        const char* name;
        uint32_t alg;
        const char* digest;
    } k[] = {
        {"sha256",
         WASMOS_CRYPTO_SHA256,
         "ba7816bf8f01cfea414140de5dae2223b00361a396177a9cb410ff61f20015ad"},
        {"sha384",
         WASMOS_CRYPTO_SHA384,
         "cb00753f45a35e8bb5a03d699ac65007272c32ab0eded1631a8b605a43ff5bed"
         "8086072ba1e7cc2358baeca134c825a7"},
        {"sha512",
         WASMOS_CRYPTO_SHA512,
         "ddaf35a193617abacc417349ae20413112e6fa4e89a97ea20a9eeee64b55d39a"
         "2192992a274fc1a836ba3c23a3feebbd454d4423643ce80e2a9ac94fa54ca49f"},
        {"sha3-256",
         WASMOS_CRYPTO_SHA3_256,
         "3a985da74fe225b2045c172d6bd390bd855f086e3e9d525b46bfe24511431532"},
        {"sha3-384",
         WASMOS_CRYPTO_SHA3_384,
         "ec01498288516fc926459f58e2c6ad8df9b473cb0fc08c2596da7cf0e49be4b2"
         "98d88cea927ac7f539f1edf228376d25"},
        {"sha3-512",
         WASMOS_CRYPTO_SHA3_512,
         "b751850b1a57168a5693cd924b6b096e08f621827444f70d884f5d0240d2712e"
         "10e116e9192af3c91a7ec57647e3934057340b4cf408d5a56592f8274eec53f0"},
    };
    uint8_t out[WASMOS_CRYPTO_MAX_DIGEST];
    for (uint32_t i = 0; i < sizeof(k) / sizeof(k[0]); ++i) {
        int32_t rc = wasmos_crypto_hash(k[i].alg, k_abc, 3u, out, sizeof(out));
        uint32_t len = (uint32_t)strlen(k[i].digest) / 2u;
        check(k[i].name, rc, (int32_t)len, out, rc > 0 ? (uint32_t)rc : 0u, k[i].digest);
    }
    check("hash-short",
          wasmos_crypto_hash(WASMOS_CRYPTO_SHA256, k_abc, 3u, out, 31u),
          WASMOS_ERR_CRYPTO_BUFFER_TOO_SMALL,
          NULL,
          0u,
          NULL);
    check("hash-alg",
          wasmos_crypto_hash(99u, k_abc, 3u, out, sizeof(out)),
          WASMOS_ERR_CRYPTO_BAD_ARGS,
          NULL,
          0u,
          NULL);
}

/* An 8200-byte HMAC key, longer than PSA imports as is (PSA_MAX_KEY_BITS):
 * byte i is (7 i + 3) mod 256. */
static uint8_t g_big_key[8200];

/* RFC 4231, 4.3 (test case 2) under SHA-256, SHA-384 and SHA-512, and test
 * cases 6 and 7 (keys longer than the block); HMAC-SHA-256 of the empty
 * message under the empty key. HMAC-SHA3-256 of test case 2's inputs and
 * HMAC-SHA-256 and HMAC-SHA3-512 of "abc" under g_big_key are computed with
 * Python's hmac and hashlib, no published vector covering them. Then
 * hmac_verify. */
static void check_hmac(void) {
    static const char key[] = "Jefe";
    static const char data[] = "what do ya want for nothing?";
    uint8_t out[WASMOS_CRYPTO_MAX_DIGEST];
    int32_t rc = wasmos_crypto_hmac(
        WASMOS_CRYPTO_SHA256, key, 4u, data, (uint32_t)strlen(data), out, sizeof(out));
    check("hmac-sha256",
          rc,
          32,
          out,
          32u,
          "5bdcc146bf60754e6a042426089575c75a003f089d2739839dec58b964ec3843");
    rc = wasmos_crypto_hmac(
        WASMOS_CRYPTO_SHA512, key, 4u, data, (uint32_t)strlen(data), out, sizeof(out));
    check("hmac-sha512",
          rc,
          64,
          out,
          64u,
          "164b7a7bfcf819e2e395fbe73b56e0a387bd64222e831fd610270cd7ea250554"
          "9758bf75c05a994a6d034f65f8f0e6fdcaeab1a34d4a6b4b636e070a38bce737");
    rc = wasmos_crypto_hmac(WASMOS_CRYPTO_SHA256, NULL, 0u, NULL, 0u, out, sizeof(out));
    check("hmac-empty",
          rc,
          32,
          out,
          32u,
          "b613679a0814d9ec772f95d778c35fc5ff1697c493715653c6c712144292c5ad");
    rc = wasmos_crypto_hmac(
        WASMOS_CRYPTO_SHA384, key, 4u, data, (uint32_t)strlen(data), out, sizeof(out));
    check("hmac-sha384",
          rc,
          48,
          out,
          48u,
          "af45d2e376484031617f78d2b58a6b1b9c7ef464f5a01b47e42ec3736322445e"
          "8e2240ca5e69e2c78b3239ecfab21649");
    rc = wasmos_crypto_hmac(
        WASMOS_CRYPTO_SHA3_256, key, 4u, data, (uint32_t)strlen(data), out, sizeof(out));
    check("hmac-sha3-256",
          rc,
          32,
          out,
          32u,
          "c7d4072e788877ae3596bbb0da73b887c9171f93095b294ae857fbe2645e1ba5");

    static const char tc6[] = "Test Using Larger Than Block-Size Key - Hash Key First";
    static const char tc7[] =
        "This is a test using a larger than block-size key and a larger than block-size data. "
        "The key needs to be hashed before being used by the HMAC algorithm.";
    uint8_t long_key[131];
    memset(long_key, 0xaa, sizeof(long_key));
    rc = wasmos_crypto_hmac(WASMOS_CRYPTO_SHA256,
                            long_key,
                            sizeof(long_key),
                            tc6,
                            (uint32_t)strlen(tc6),
                            out,
                            sizeof(out));
    check("hmac-longkey",
          rc,
          32,
          out,
          32u,
          "60e431591ee0b67f0d8a26aacbf5b77f8e0bc6213728c5140546040f0ee37f54");
    rc = wasmos_crypto_hmac(WASMOS_CRYPTO_SHA512,
                            long_key,
                            sizeof(long_key),
                            tc7,
                            (uint32_t)strlen(tc7),
                            out,
                            sizeof(out));
    check("hmac-longkey-sha512",
          rc,
          64,
          out,
          64u,
          "e37b6a775dc87dbaa4dfa9f96e5e3ffddebd71f8867289865df5a32d20cdc944"
          "b6022cac3c4982b10d5eeb55c3e4de15134676fb6de0446065c97440fa8c6a58");
    for (uint32_t i = 0; i < sizeof(g_big_key); ++i) {
        g_big_key[i] = (uint8_t)(i * 7u + 3u);
    }
    rc = wasmos_crypto_hmac(
        WASMOS_CRYPTO_SHA256, g_big_key, sizeof(g_big_key), k_abc, 3u, out, sizeof(out));
    check("hmac-8k",
          rc,
          32,
          out,
          32u,
          "79dc7581d12328d7ae897e5e58b37a9c499cf9dec18d1cbebec5f2f6a07299ab");
    rc = wasmos_crypto_hmac(
        WASMOS_CRYPTO_SHA3_512, g_big_key, sizeof(g_big_key), k_abc, 3u, out, sizeof(out));
    check("hmac-8k-sha3-512",
          rc,
          64,
          out,
          64u,
          "bd7241cc9d695520c7d4c193dff86b05210dc3d9afe97c1918765d4c3845714e"
          "00a3491868d9915be7ba74ef7ca445616a8bef1de088af0070d90732dc642f36");

    uint8_t tag[32];
    (void)unhex("5bdcc146bf60754e6a042426089575c75a003f089d2739839dec58b964ec3843", tag);
    check("hmac-verify",
          wasmos_crypto_hmac_verify(
              WASMOS_CRYPTO_SHA256, key, 4u, data, (uint32_t)strlen(data), tag, sizeof(tag)),
          0,
          NULL,
          0u,
          NULL);
    check("hmac-verify-short",
          wasmos_crypto_hmac_verify(
              WASMOS_CRYPTO_SHA256, key, 4u, data, (uint32_t)strlen(data), tag, 31u),
          WASMOS_ERR_CRYPTO_BAD_ARGS,
          NULL,
          0u,
          NULL);
    uint8_t other[32];
    memcpy(other, tag, sizeof(tag));
    other[31] ^= 0x80u;
    check("hmac-verify-forged",
          wasmos_crypto_hmac_verify(
              WASMOS_CRYPTO_SHA256, key, 4u, data, (uint32_t)strlen(data), other, sizeof(other)),
          WASMOS_ERR_CRYPTO_AUTH,
          NULL,
          0u,
          NULL);
    (void)unhex("79dc7581d12328d7ae897e5e58b37a9c499cf9dec18d1cbebec5f2f6a07299ab", other);
    check("hmac-verify-8k",
          wasmos_crypto_hmac_verify(
              WASMOS_CRYPTO_SHA256, g_big_key, sizeof(g_big_key), k_abc, 3u, other, sizeof(other)),
          0,
          NULL,
          0u,
          NULL);
}

/* RFC 5869, A.1 (test case 1) step by step, and A.3 (test case 3: empty salt
 * and info) in one call; test case 1's inputs under SHA-384 and SHA3-256,
 * computed with Python's cryptography package (RFC 5869 publishes SHA-256
 * and SHA-1 vectors only). */
static void check_hkdf(void) {
    uint8_t ikm[22];
    uint8_t salt[13];
    uint8_t info[10];
    uint8_t prk[WASMOS_CRYPTO_MAX_DIGEST];
    uint8_t okm[42];
    memset(ikm, 0x0b, sizeof(ikm));
    for (uint32_t i = 0; i < sizeof(salt); ++i) {
        salt[i] = (uint8_t)i;
    }
    for (uint32_t i = 0; i < sizeof(info); ++i) {
        info[i] = (uint8_t)(0xf0 + i);
    }
    int32_t rc = wasmos_crypto_hkdf_extract(
        WASMOS_CRYPTO_SHA256, salt, sizeof(salt), ikm, sizeof(ikm), prk, sizeof(prk));
    check("hkdf-extract",
          rc,
          32,
          prk,
          32u,
          "077709362c2e32df0ddc3f0dc47bba6390b6c73bb50f9c3122ec844ad7c2b3e5");
    rc = wasmos_crypto_hkdf_expand(
        WASMOS_CRYPTO_SHA256, prk, 32u, info, sizeof(info), okm, sizeof(okm));
    check("hkdf-expand",
          rc,
          0,
          okm,
          sizeof(okm),
          "3cb25f25faacd57a90434f64d0362f2a2d2d0a90cf1a5a4c5db02d56ecc4c5bf"
          "34007208d5b887185865");
    rc = wasmos_crypto_hkdf(
        WASMOS_CRYPTO_SHA256, NULL, 0u, ikm, sizeof(ikm), NULL, 0u, okm, sizeof(okm));
    check("hkdf-empty",
          rc,
          0,
          okm,
          sizeof(okm),
          "8da4e775a563c18f715f802a063c5a31b8a11f5c5ee1879ec3454e5f3c738d2d"
          "9d201395faa4b61a96c8");
    rc = wasmos_crypto_hkdf(WASMOS_CRYPTO_SHA384,
                            salt,
                            sizeof(salt),
                            ikm,
                            sizeof(ikm),
                            info,
                            sizeof(info),
                            okm,
                            sizeof(okm));
    check("hkdf-sha384",
          rc,
          0,
          okm,
          sizeof(okm),
          "9b5097a86038b805309076a44b3a9f38063e25b516dcbf369f394cfab43685f7"
          "48b6457763e4f0204fc5");
    rc = wasmos_crypto_hkdf(WASMOS_CRYPTO_SHA3_256,
                            salt,
                            sizeof(salt),
                            ikm,
                            sizeof(ikm),
                            info,
                            sizeof(info),
                            okm,
                            sizeof(okm));
    check("hkdf-sha3-256",
          rc,
          0,
          okm,
          sizeof(okm),
          "0c5160501d65021deaf2c14f5abce04c5bd2635abceeba61c2edb6e8ed726749"
          "00557728f2c9f2c4c179");
}

/* One AEAD vector: seals `pt` and compares ciphertext and tag with `want`,
 * opens that again, and opens it with the last tag byte flipped, which must
 * fail with AUTH and release nothing. */
static void check_aead(const char* name, uint32_t alg, const char* key_hex, const char* nonce_hex,
                       const char* aad_hex, const uint8_t* pt, uint32_t pt_len, const char* want) {
    uint8_t key[32];
    uint8_t nonce[12];
    uint8_t aad[32];
    uint8_t sealed[160];
    uint8_t opened[160];
    char label[48];
    (void)unhex(key_hex, key);
    (void)unhex(nonce_hex, nonce);
    uint32_t aad_len = unhex(aad_hex, aad);
    int32_t rc = wasmos_crypto_aead_seal(alg, key, nonce, aad, aad_len, pt, pt_len, sealed);
    check(name, rc, (int32_t)(pt_len + 16u), sealed, pt_len + 16u, want);
    rc = wasmos_crypto_aead_open(alg, key, nonce, aad, aad_len, sealed, pt_len + 16u, opened);
    snprintf(label, sizeof(label), "%s-open", name);
    check(label,
          rc == (int32_t)pt_len && memcmp(opened, pt, pt_len) == 0 ? 0 : rc,
          0,
          NULL,
          0u,
          NULL);
    /* The forged open releases nothing: the output, filled beforehand, is
     * all zero afterwards. */
    sealed[pt_len + 15u] ^= 1u;
    memset(opened, 0xa5, sizeof(opened));
    rc = wasmos_crypto_aead_open(alg, key, nonce, aad, aad_len, sealed, pt_len + 16u, opened);
    int zero = 1;
    for (uint32_t i = 0; i < pt_len; ++i) {
        zero &= opened[i] == 0u;
    }
    snprintf(label, sizeof(label), "%s-forged", name);
    check(label,
          rc == WASMOS_ERR_CRYPTO_AUTH && !zero ? 1 : rc,
          WASMOS_ERR_CRYPTO_AUTH,
          opened,
          zero ? 0u : pt_len,
          NULL);
}

/* "The Galois/Counter Mode of Operation (GCM)", McGrew and Viega, test cases
 * 4 (AES-128) and 16 (AES-256); RFC 8439, 2.8.2 (ChaCha20-Poly1305). */
static void check_aeads(void) {
    static const char gcm_key[] = "feffe9928665731c6d6a8f9467308308";
    static const char gcm_key256[] =
        "feffe9928665731c6d6a8f9467308308feffe9928665731c6d6a8f9467308308";
    static const char gcm_iv[] = "cafebabefacedbaddecaf888";
    static const char gcm_aad[] = "feedfacedeadbeeffeedfacedeadbeefabaddad2";
    static const char chacha_pt[] =
        "Ladies and Gentlemen of the class of '99: If I could offer you only one tip for "
        "the future, sunscreen would be it.";
    uint8_t gcm_pt[60];
    (void)unhex("d9313225f88406e5a55909c5aff5269a86a7a9531534f7da2e4c303d8a318a72"
                "1c3c0c95956809532fcf0e2449a6b525b16aedf5aa0de657ba637b39",
                gcm_pt);
    check_aead("aes128-gcm",
               WASMOS_CRYPTO_AES_128_GCM,
               gcm_key,
               gcm_iv,
               gcm_aad,
               gcm_pt,
               sizeof(gcm_pt),
               "42831ec2217774244b7221b784d0d49ce3aa212f2c02a4e035c17e2329aca12e"
               "21d514b25466931c7d8f6a5aac84aa051ba30b396a0aac973d58e091"
               "5bc94fbc3221a5db94fae95ae7121a47");
    check_aead("aes256-gcm",
               WASMOS_CRYPTO_AES_256_GCM,
               gcm_key256,
               gcm_iv,
               gcm_aad,
               gcm_pt,
               sizeof(gcm_pt),
               "522dc1f099567d07f47f37a32a84427d643a8cdcbfe5c0c97598a2bd2555d1aa"
               "8cb08e48590dbb3da7b08b1056828838c5f61e6393ba7a0abcc9f662"
               "76fc6ece0f4e1768cddf8853bb2d551b");
    check_aead("chacha20-poly1305",
               WASMOS_CRYPTO_CHACHA20_POLY1305,
               "808182838485868788898a8b8c8d8e8f909192939495969798999a9b9c9d9e9f",
               "070000004041424344454647",
               "50515253c0c1c2c3c4c5c6c7",
               (const uint8_t*)chacha_pt,
               (uint32_t)strlen(chacha_pt),
               "d31a8d34648e60db7b86afbc53ef7ec2a4aded51296e08fea9e2b5a736ee62d6"
               "3dbea45e8ca9671282fafb69da92728b1a71de0a9e060b2905d6a5b67ecd3b36"
               "92ddbd7f2d778b8c9803aee328091b58fab324e4fad675945585808b4831d7bc"
               "3ff4def08e4b7a9de576d26586cec64b6116"
               "1ae10b594f09e26a7e902ecbd0600691");
}

/* RFC 7748, 6.1 (X25519) and RFC 5903, 8.1 (P-256 ECDH): both public keys
 * from their private keys, and the shared secret from each side. */
static void check_ecdh(void) {
    static const struct {
        const char* name;
        uint32_t curve;
        const char* a_priv;
        const char* a_pub;
        const char* b_priv;
        const char* b_pub;
        const char* shared;
    } k[] = {
        {"x25519",
         WASMOS_CRYPTO_X25519,
         "77076d0a7318a57d3c16c17251b26645df4c2f87ebc0992ab177fba51db92c2a",
         "8520f0098930a754748b7ddcb43ef75a0dbf3a0d26381af4eba4a98eaa9b4e6a",
         "5dab087e624a8a4b79e17f8b83800ee66f3bb1292618b6fd1c2f8b27ff88e0eb",
         "de9edb7d7b7dc1b4d35b61c2ece435373f8343c85b78674dadfc7e146f882b4f",
         "4a5d9d5ba4ce2de1728e3bf480350f25e07e21c947d19e3376f09b3c1e161742"},
        {"p256-ecdh",
         WASMOS_CRYPTO_P256,
         "c88f01f510d9ac3f70a292daa2316de544e9aab8afe84049c62a9c57862d1433",
         "04dad0b65394221cf9b051e1feca5787d098dfe637fc90b9ef945d0c37725811"
         "805271a0461cdb8252d61f1c456fa3e59ab1f45b33accf5f58389e0577b8990bb3",
         "c6ef9c5d78ae012a011164acb397ce2088685d8f06bf9be0b283ab46476bee53",
         "04d12dfb5289c8d4f81208b70270398c342296970a0bccb74c736fc7554494bf"
         "6356fbf3ca366cc23e8157854c13c58d6aac23f046ada30f8353e74f33039872ab",
         "d6840f6b42f6edafd13116e0e12565202fef8e9ece7dce03812464d04b9442de"},
    };
    for (uint32_t i = 0; i < sizeof(k) / sizeof(k[0]); ++i) {
        uint8_t a_priv[32];
        uint8_t b_priv[32];
        uint8_t a_pub[65];
        uint8_t b_pub[65];
        uint8_t pub[65];
        uint8_t shared[32];
        char label[48];
        uint32_t pub_len = k[i].curve == WASMOS_CRYPTO_X25519 ? WASMOS_CRYPTO_X25519_PUBLIC
                                                              : WASMOS_CRYPTO_P256_PUBLIC;
        (void)unhex(k[i].a_priv, a_priv);
        (void)unhex(k[i].b_priv, b_priv);
        (void)unhex(k[i].a_pub, a_pub);
        (void)unhex(k[i].b_pub, b_pub);
        snprintf(label, sizeof(label), "%s-public", k[i].name);
        int32_t rc = wasmos_crypto_ec_public(k[i].curve, a_priv, pub);
        check_ent(label, rc, 0, pub, pub_len, k[i].a_pub);
        rc = wasmos_crypto_ec_public(k[i].curve, b_priv, pub);
        check_ent(label, rc, 0, pub, pub_len, k[i].b_pub);
        rc = wasmos_crypto_ecdh(k[i].curve, a_priv, b_pub, shared);
        check_ent(k[i].name, rc, 0, shared, sizeof(shared), k[i].shared);
        rc = wasmos_crypto_ecdh(k[i].curve, b_priv, a_pub, shared);
        check_ent(k[i].name, rc, 0, shared, sizeof(shared), k[i].shared);
    }
    /* A P-256 public key that is not a point of the curve. */
    uint8_t priv[32];
    uint8_t bad[65];
    uint8_t shared[32];
    (void)unhex(k[1].a_priv, priv);
    (void)unhex(k[1].b_pub, bad);
    bad[64] ^= 1u;
    check("p256-ecdh-offcurve",
          wasmos_crypto_ecdh(WASMOS_CRYPTO_P256, priv, bad, shared),
          WASMOS_ERR_CRYPTO_BAD_KEY,
          NULL,
          0u,
          NULL);
    /* X25519 peer keys of low order, u = 0 and u = 1: the shared secret is
     * zero, which RFC 7748 (6.1) and RFC 8446 (7.4.2) refuse. The refusal
     * needs no randomness. */
    uint8_t low[32];
    (void)unhex(k[0].a_priv, priv);
    memset(low, 0, sizeof(low));
    check("x25519-low-order-0",
          wasmos_crypto_ecdh(WASMOS_CRYPTO_X25519, priv, low, shared),
          WASMOS_ERR_CRYPTO_BAD_KEY,
          NULL,
          0u,
          NULL);
    low[0] = 1u;
    check("x25519-low-order-1",
          wasmos_crypto_ecdh(WASMOS_CRYPTO_X25519, priv, low, shared),
          WASMOS_ERR_CRYPTO_BAD_KEY,
          NULL,
          0u,
          NULL);
}

/* RFC 6979, A.2.5: ECDSA P-256 with SHA-256 over "sample", the signature
 * deterministic; the published signature verifies, and fails for another
 * message. */
static void check_ecdsa(void) {
    static const char msg[] = "sample";
    static const char want[] = "efd48b2aacb6a8fd1140dd9cd45e81d69d2c877b56aaf991c34d0ea84eaf3716"
                               "f7cb1c942d657c41d436c7a1b6e29f65f3e900dbb9aff4064dc4ab2f843acda8";
    uint8_t priv[32];
    uint8_t pub[65];
    uint8_t sig[64];
    (void)unhex("c9afa9d845ba75166b5c215767b1d6934e50c3db36e89b127b8a622b120f6721", priv);
    (void)unhex("0460fed4ba255a9d31c961eb74c6356d68c049b8923b61fa6ce669622e60f29fb6"
                "7903fe1008b8bc99a41ae9e95628bc64f2f1b20c2d7e9f5177a3c294d4462299",
                pub);
    int32_t rc = wasmos_crypto_ecdsa_sign(WASMOS_CRYPTO_SHA256, priv, msg, 6u, sig);
    check_ent("ecdsa-sign", rc, 0, sig, sizeof(sig), want);
    (void)unhex(want, sig);
    check("ecdsa-verify",
          wasmos_crypto_ecdsa_verify(WASMOS_CRYPTO_SHA256, pub, msg, 6u, sig),
          0,
          NULL,
          0u,
          NULL);
    check("ecdsa-verify-other",
          wasmos_crypto_ecdsa_verify(WASMOS_CRYPTO_SHA256, pub, "samplf", 6u, sig),
          WASMOS_ERR_CRYPTO_SIGNATURE,
          NULL,
          0u,
          NULL);
    /* Altered signatures: a bit of r, a bit of s, r = 0, and s = n, the
     * group order (FIPS 186-4, 6.4.2: r and s must lie in [1, n - 1]). */
    static const char n_hex[] = "ffffffff00000000ffffffffffffffffbce6faada7179e84f3b9cac2fc632551";
    static const char* const tamper[] = {
        "ecdsa-tampered-r", "ecdsa-tampered-s", "ecdsa-r-zero", "ecdsa-s-order"};
    for (uint32_t i = 0; i < sizeof(tamper) / sizeof(tamper[0]); ++i) {
        uint8_t bad[64];
        (void)unhex(want, bad);
        if (i == 0u) {
            bad[5] ^= 0x01u;
        } else if (i == 1u) {
            bad[40] ^= 0x01u;
        } else if (i == 2u) {
            memset(bad, 0, 32);
        } else {
            (void)unhex(n_hex, bad + 32);
        }
        check(tamper[i],
              wasmos_crypto_ecdsa_verify(WASMOS_CRYPTO_SHA256, pub, msg, 6u, bad),
              WASMOS_ERR_CRYPTO_SIGNATURE,
              NULL,
              0u,
              NULL);
    }
}

/* RFC 8032, 7.1: Ed25519 TEST 1 (the empty message), TEST 2, TEST 3 and
 * TEST SHA(abc) (the message is SHA-512 of "abc"). Each private key gives the
 * published public key, signs its message into the published signature, and
 * that signature verifies. */
static const struct {
    const char* priv;
    const char* pub;
    const char* msg;
    const char* sig;
} k_ed25519[] = {
    {"9d61b19deffd5a60ba844af492ec2cc44449c5697b326919703bac031cae7f60",
     "d75a980182b10ab7d54bfed3c964073a0ee172f3daa62325af021a68f707511a",
     "",
     "e5564300c360ac729086e2cc806e828a84877f1eb8e5d974d873e06522490155"
     "5fb8821590a33bacc61e39701cf9b46bd25bf5f0595bbe24655141438e7a100b"},
    {"4ccd089b28ff96da9db6c346ec114e0f5b8a319f35aba624da8cf6ed4fb8a6fb",
     "3d4017c3e843895a92b70aa74d1b7ebc9c982ccf2ec4968cc0cd55f12af4660c",
     "72",
     "92a009a9f0d4cab8720e820b5f642540a2b27b5416503f8fb3762223ebdb69da"
     "085ac1e43e15996e458f3613d0f11d8c387b2eaeb4302aeeb00d291612bb0c00"},
    {"c5aa8df43f9f837bedb7442f31dcb7b166d38535076f094b85ce3a2e0b4458f7",
     "fc51cd8e6218a1a38da47ed00230f0580816ed13ba3303ac5deb911548908025",
     "af82",
     "6291d657deec24024827e69c3abe01a30ce548a284743a445e3680d7db5ac3ac"
     "18ff9b538d16f290ae67f760984dc6594a7c15e9716ed28dc027beceea1ec40a"},
    {"833fe62409237b9d62ec77587520911e9a759cec1d19755b7da901b96dca3d42",
     "ec172b93ad5e563bf4932c70e1245034c35467ef2efd4d64ebf819683467e2bf",
     "ddaf35a193617abacc417349ae20413112e6fa4e89a97ea20a9eeee64b55d39a"
     "2192992a274fc1a836ba3c23a3feebbd454d4423643ce80e2a9ac94fa54ca49f",
     "dc2a4459e7369633a52b1bf277839a00201009a3efbf3ecb69bea2186c26b589"
     "09351fc9ac90b3ecfdfbc7c66431e0303dca179c138ac17ad9bef1177331a704"},
};

/* The RFC 8032 vectors, then the refusals of TEST 3's signature altered: its
 * message with a bit flipped, a bit of R, a bit of S, S + L (the group order,
 * RFC 8032, 5.1.7: S must be below it, or every signature had a twin), the
 * signature under TEST 2's public key, and under a public key that decodes to
 * no point (y = 2: (y^2 - 1) / (d y^2 + 1) has no square root mod p, RFC
 * 8032, 5.1.3), which is SIGNATURE too; and NULL buffers (BAD_ARGS). None
 * draws randomness. TEST 1's empty message is passed as NULL. */
static void check_ed25519(void) {
    /* L = 2^252 + 27742317777372353535851937790883648493, little-endian. */
    static const uint8_t order[32] = {0xed, 0xd3, 0xf5, 0x5c, 0x1a, 0x63, 0x12, 0x58,
                                      0xd6, 0x9c, 0xf7, 0xa2, 0xde, 0xf9, 0xde, 0x14,
                                      0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00,
                                      0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x10};
    uint8_t priv[32];
    uint8_t pub[32];
    uint8_t msg[64];
    uint8_t sig[64];
    uint32_t msg_len = 0;
    for (uint32_t i = 0; i < sizeof(k_ed25519) / sizeof(k_ed25519[0]); ++i) {
        (void)unhex(k_ed25519[i].priv, priv);
        msg_len = unhex(k_ed25519[i].msg, msg);
        const uint8_t* m = msg_len ? msg : NULL;
        check("ed25519-public",
              wasmos_crypto_ed25519_public(priv, pub),
              0,
              pub,
              sizeof(pub),
              k_ed25519[i].pub);
        check("ed25519-sign",
              wasmos_crypto_ed25519_sign(priv, m, msg_len, sig),
              0,
              sig,
              sizeof(sig),
              k_ed25519[i].sig);
        (void)unhex(k_ed25519[i].pub, pub);
        (void)unhex(k_ed25519[i].sig, sig);
        check("ed25519-verify",
              wasmos_crypto_ed25519_verify(pub, m, msg_len, sig),
              0,
              NULL,
              0u,
              NULL);
    }
    static const char* const tamper[] = {"ed25519-tampered-msg",
                                         "ed25519-tampered-r",
                                         "ed25519-tampered-s",
                                         "ed25519-s-plus-order",
                                         "ed25519-other-key",
                                         "ed25519-pub-not-on-curve"};
    for (uint32_t i = 0; i < sizeof(tamper) / sizeof(tamper[0]); ++i) {
        (void)unhex(k_ed25519[2].pub, pub);
        msg_len = unhex(k_ed25519[2].msg, msg);
        (void)unhex(k_ed25519[2].sig, sig);
        if (i == 0u) {
            msg[1] ^= 0x01u;
        } else if (i == 1u) {
            sig[5] ^= 0x01u;
        } else if (i == 2u) {
            sig[40] ^= 0x01u;
        } else if (i == 3u) {
            /* S < L < 2^253, so S + L fits the 32 bytes. */
            uint32_t carry = 0;
            for (uint32_t j = 0; j < 32u; ++j) {
                carry += (uint32_t)sig[32u + j] + order[j];
                sig[32u + j] = (uint8_t)carry;
                carry >>= 8;
            }
        } else if (i == 4u) {
            (void)unhex(k_ed25519[1].pub, pub);
        } else {
            memset(pub, 0, sizeof(pub));
            pub[0] = 2u;
        }
        check(tamper[i],
              wasmos_crypto_ed25519_verify(pub, msg, msg_len, sig),
              WASMOS_ERR_CRYPTO_SIGNATURE,
              NULL,
              0u,
              NULL);
    }
    (void)unhex(k_ed25519[2].pub, pub);
    (void)unhex(k_ed25519[2].sig, sig);
    const struct {
        const char* name;
        int32_t rc;
    } null_args[] = {
        {"ed25519-null-sig", wasmos_crypto_ed25519_sign(priv, msg, msg_len, NULL)},
        {"ed25519-verify-null-pub", wasmos_crypto_ed25519_verify(NULL, msg, msg_len, sig)},
        {"ed25519-verify-null-sig", wasmos_crypto_ed25519_verify(pub, msg, msg_len, NULL)},
        {"ed25519-public-null-priv", wasmos_crypto_ed25519_public(NULL, pub)},
        {"ed25519-public-null-pub", wasmos_crypto_ed25519_public(priv, NULL)},
    };
    for (uint32_t i = 0; i < sizeof(null_args) / sizeof(null_args[0]); ++i) {
        check(null_args[i].name, null_args[i].rc, WASMOS_ERR_CRYPTO_BAD_ARGS, NULL, 0u, NULL);
    }
}

/* An RSA-2048 key (SubjectPublicKeyInfo; its PKCS#1 RSAPublicKey starts at
 * byte 24) and its signatures of "wasmos libtls rsa" under SHA-256: PKCS#1
 * v1.5, and PSS with a 32-byte salt. */
static const char k_rsa_spki[] = "30820122300d06092a864886f70d01010105000382010f003082010a02820101"
                                 "00904bcc4c8f3366237a49608811d95aedc25848b989a1eace30acafd2260d2c"
                                 "a8a8b2fc979400fe75d6c900edc9a4889f054013f537cbe6b9b8f989a48d11aa"
                                 "b69483488da9c6eeb80796f07f9eb2bc86f72166ff00b0c84c85f8d0873aaa54"
                                 "57cb1df62d6b5387058eee5108d5647384f29220f2331924ae656cf6f45575d2"
                                 "242a85d6bd064b7e89ac0d129a96e7b4fa6180223e4bb49a33b412f9c904ef48"
                                 "edce7db14f0a6319329fd824ce2c9dbf7ee60f287f961112a472dd4a9a9c4011"
                                 "b92d3d7dfa769ea0fde9e5fb2f986f1f8d21dab61bd60680bbd23ea6e3b52a9a"
                                 "a75f75c00ab7b3b043979639a74ea0eebb29412180891e65faf485fea66d9e89"
                                 "830203010001";
static const char k_rsa_v15[] = "27985b997c241a16133afd8e04bc7f70bdf3b006666b30614dd2b31a2bfca01c"
                                "40cb85c78f37ea8969749d8e276f53f07fefb6a35c49e308b6a397a7cd62dacb"
                                "9417abcb3e8a2903e13cea98432a334702d35406d58b5c3c49541e46db3b5f15"
                                "5eb18f350d28f3a7f2c5de82a30c5a0dadd3c18191c267d48584648983b1eb23"
                                "4523898f586580d7cf31289c503952558b5526a0379ab194b1e20e3d65dc0dd1"
                                "260da6269c0366e85aec77e45ce2594f4f1169e40249a958c741a77d50f56a82"
                                "5244aba89af33796f84be7228a1f9ecc42ab44e31d25a1874361cc12ea33be14"
                                "6adf04a22a6064ac16c910a1a63db639b3d5dd771280f706f4d74fc0be622ac2";
static const char k_rsa_pss[] = "515a45553149aff6cd1da1521ac1646779cff9faf9f1087204baae63f24e7511"
                                "92a518552fcbdb16869b89f933e2751720525f7e4bc8d40d99d5df17df31e9a1"
                                "677566eb0782adafe083d131b97225ea8c4136c2530bfa8a3328613b0bcdf897"
                                "4cd2ada1d6294db4e6a1cecc7303d6edcdabd71c1cb394213e6b81263cb91d77"
                                "7a260096312e5cc8b6bc05b86d8d44ea01c0cd85c675ca8e9050ce27eb455c3d"
                                "b4bf9c61f16165476f5fa3cc51e1c3788b73f3bc37bfabd7d44b768b3371c27c"
                                "933a3a5f18d94206ed4d4679e077eeb15986cbd5daf84a51792f64cb158cd9f8"
                                "c5cc9390e90ab34d40c2e5bca84ff4464448bee9e9edcf778f871655e43dfc4c";

static const char k_rsa_pss20[] =
    "832435898af9c0e16c589497e68639c6f42b44c7ea5d75acbe3ac815ac1cd71c"
    "d86a4a733d9db9e51a31e7588f696fd0d1cbcd17a5c4a6ab13f8d0c628a56feb"
    "131578d7b8af18338164ce542c213254ee86f7ffb8d5407d5b3ac1f89de5ff06"
    "8bdb1b6ba718272d0d7d4a6a34a006afdca5142a7a704ca4576d9f820b9811f9"
    "943b33fc1b9ea224bba16c4cf22dd45d9efa2c4a037e84e47521737fdb00bdb5"
    "8614f1e003ff887d60d4703b0905b593107636b2da338c283866b055f4297a9f"
    "0f9c6255b2af42cee3af248b228f2aabc633c0991371775d246ac58ed952e7eb"
    "164f2a9adf489bb7479f00dd5cdb550293104b4d08b587737c2103813afb555f";
static const char k_rsa1024_spki[] =
    "30819f300d06092a864886f70d010101050003818d0030818902818100ce87a9"
    "02cf1f3ff07643d1a745d02e12dc033cd89a4fd2905e9f5ba5f854389cb62414"
    "82618fc5b2a2842b22fb984cc1db63ee08239cabdea8dc43d7d2e00c23da6514"
    "a379103b676dc50d36884c9289b2b4ddb03b47b9019a0da0a9da9e0a3d4777bc"
    "71f5c225c357aca0d0b2eb36fccd85046a0e0f42618c45757e21ee642d020301"
    "0001";
static const char k_rsa8192_spki[] =
    "30820422300d06092a864886f70d01010105000382040f003082040a02820401"
    "00829dca4bd048cf8d0f1af3d2faea331b54de5ddcc26db3cbb4b6b41e6ccc90"
    "646336ab97ba0b929b33456fbe3b004f12739e40e1dc6295dbe0cb66818cc508"
    "cf32a5b3cc518fc85185b4dfeeebe877cdaedab3b94c294da873fafa9aec6647"
    "11479146e6a5305d23b4dc99073b9c8f875ba637d490dc4316d65d3068cd8939"
    "8a2ae0165ab33dfdb5a5becfe5e5f6d5966a65e6d98478700520c27e69a19eda"
    "9c124ad1d3213772c22e36d1bbb55089078fd696aad33b9ad217fdd4be12deae"
    "88a73d54b5324f724d0fd424661dd8d398797e80a4f7c29eb57299d6bfd654a4"
    "ceb8ca173df39eba913de4b3b14abee13339bbf6810558b932114c81cdb4ed3a"
    "a5b86de291497f0a7639f113128b4c8d64c68e417bb48d7723f3f2691e97a013"
    "65a240a0c7f299447e3ea39c3cde3e8f13e0f93862ab7d22c15597eec4035633"
    "e43d6a83312e56a38da8fa5a63cb423e98f678aaa9ec9940839917d63551e416"
    "b7a52ce87c4769e0b6b3d20b9b049a363727466fca09b1383d2c8b5f3437b3ba"
    "d40e995b15f0a70a0a6437880860e67da9b4f170e591b480739bbfb87aa4a5fe"
    "f1c75277ee7881e7daa3539eefa2532f3fdf6bc468d66c41e6aead2a107c368c"
    "b1219663341d2cd1022f58f77431a64fbb1d5baf8c1c2d231085dceaf4af51e7"
    "52da559e5209094148edfdf67561333e9fa5e49a16132a551b4dbd3ff36c0941"
    "9189548de7eb8f09c29d30b1e03584410c6740272b13deda79e8b10d2e886749"
    "1829ecd13baa67a611650373dbde87a2a6ad9d443532ca9e2fe0c7f283f12b77"
    "3f6831602dda0dfd975240d77facb1f3574e35deca070a1dabfcec50cdd4aa8f"
    "9d46d239691d9754a485a005b9c1af73ceb5729e43838413a01dc7827756d1df"
    "9b22c550ab541bb054199955b9d6ab4c8bd7e5b33c458cb71d51d8daeb0e8688"
    "49ec9d1db1e244e09dd5e5a0f88aa56a4ac1e5afd008b92cf720aea63aff1812"
    "21b8f7a1ea6bba523f0c0d99a30b3e6618a972d25210023e9e974860873b19de"
    "21fc6e02f6ff2474b348b09cfda1bc69703945386ea1dc8841a967d0ae705366"
    "020fa11243263a63d2f13751986175203dc63397ecbe4b2c2ea3454b0b040d83"
    "5f43852ef60495f287c717b7727f78ed003d4a41ebb52ad796724a90f27db9ff"
    "2a70fbf6b826e82f3fee7811d6be7233d056b00270d4c316ec85254bbbffc566"
    "d85ddba91f20b1ba371a0de9515b278d57f64cf2465dea4474ed0c5f3269c525"
    "119f0ec1f487605e01dfe4cb7ac7a260d19c039626e9cae7278a638f936775c9"
    "c959004de0c94c418b74610ebeb8a234971d5d3ea5c91370772e019968c3a428"
    "3a8505a52421706419cfd81e8f46b9a052b7f057fc92e36029ef26735d987d7b"
    "8b6d2b4cebccb1004820cb51fec4fc02d4ca4a7992838fb503d7e9230606f4b8"
    "250203010001";

/* rsa_verify of "wasmos libtls rsa" under `scheme`, SHA-256, `key` and
 * `sig`. */
static int32_t rsa(uint32_t scheme, const uint8_t* key, uint32_t key_len, const uint8_t* sig,
                   uint32_t sig_len) {
    static const char msg[] = "wasmos libtls rsa";
    return wasmos_crypto_rsa_verify(
        scheme, WASMOS_CRYPTO_SHA256, key, key_len, msg, (uint32_t)strlen(msg), sig, sig_len);
}

/* The strict PSS scheme, a forged PKCS#1 v1.5 signature, and the moduli the
 * API refuses: 1024 bits (WEAK_KEY) and 8192 bits (UNSUPPORTED). k_rsa_pss20
 * is a PSS signature with a 20-byte salt, made with OpenSSL like the others,
 * which only the any-salt scheme accepts. */
static void check_rsa_policy(void) {
    static uint8_t big[1062];
    uint8_t key[294];
    uint8_t sig[256];
    uint8_t weak[162];
    uint32_t key_len = unhex(k_rsa_spki, key);
    (void)unhex(k_rsa_pss, sig);
    check("rsa-pss-strict",
          rsa(WASMOS_CRYPTO_RSA_PSS_STRICT, key, key_len, sig, 256u),
          0,
          NULL,
          0u,
          NULL);
    (void)unhex(k_rsa_pss20, sig);
    check("rsa-pss-salt20", rsa(WASMOS_CRYPTO_RSA_PSS, key, key_len, sig, 256u), 0, NULL, 0u, NULL);
    check("rsa-pss-strict-salt20",
          rsa(WASMOS_CRYPTO_RSA_PSS_STRICT, key, key_len, sig, 256u),
          WASMOS_ERR_CRYPTO_SIGNATURE,
          NULL,
          0u,
          NULL);
    (void)unhex(k_rsa_v15, sig);
    sig[200] ^= 0x04u;
    check("rsa-pkcs1v15-forged",
          rsa(WASMOS_CRYPTO_RSA_PKCS1_V15, key, key_len, sig, 256u),
          WASMOS_ERR_CRYPTO_SIGNATURE,
          NULL,
          0u,
          NULL);
    uint32_t weak_len = unhex(k_rsa1024_spki, weak);
    check("rsa-weak",
          rsa(WASMOS_CRYPTO_RSA_PKCS1_V15, weak, weak_len, sig, 128u),
          WASMOS_ERR_CRYPTO_WEAK_KEY,
          NULL,
          0u,
          NULL);
    /* The same key as a PKCS#1 RSAPublicKey: the SPKI's BIT STRING content,
     * after its 22-byte prefix (SEQUENCE, AlgorithmIdentifier, BIT STRING
     * header and unused-bits byte). The size policy precedes the scheme. */
    check("rsa-weak-pkcs1-pss-strict",
          rsa(WASMOS_CRYPTO_RSA_PSS_STRICT, weak + 22, weak_len - 22u, sig, 128u),
          WASMOS_ERR_CRYPTO_WEAK_KEY,
          NULL,
          0u,
          NULL);
    uint32_t big_len = unhex(k_rsa8192_spki, big);
    check("rsa-too-large",
          rsa(WASMOS_CRYPTO_RSA_PKCS1_V15, big, big_len, sig, 256u),
          WASMOS_ERR_CRYPTO_UNSUPPORTED,
          NULL,
          0u,
          NULL);
}

static void check_rsa(void) {
    static const char msg[] = "wasmos libtls rsa";
    uint8_t key[294];
    uint8_t v15[256];
    uint8_t pss[256];
    uint32_t key_len = unhex(k_rsa_spki, key);
    uint32_t msg_len = (uint32_t)strlen(msg);
    (void)unhex(k_rsa_v15, v15);
    (void)unhex(k_rsa_pss, pss);
    check("rsa-pkcs1v15",
          wasmos_crypto_rsa_verify(WASMOS_CRYPTO_RSA_PKCS1_V15,
                                   WASMOS_CRYPTO_SHA256,
                                   key,
                                   key_len,
                                   msg,
                                   msg_len,
                                   v15,
                                   sizeof(v15)),
          0,
          NULL,
          0u,
          NULL);
    check("rsa-pkcs1v15-rsapublickey",
          wasmos_crypto_rsa_verify(WASMOS_CRYPTO_RSA_PKCS1_V15,
                                   WASMOS_CRYPTO_SHA256,
                                   key + 24,
                                   key_len - 24u,
                                   msg,
                                   msg_len,
                                   v15,
                                   sizeof(v15)),
          0,
          NULL,
          0u,
          NULL);
    check("rsa-pss",
          wasmos_crypto_rsa_verify(WASMOS_CRYPTO_RSA_PSS,
                                   WASMOS_CRYPTO_SHA256,
                                   key,
                                   key_len,
                                   msg,
                                   msg_len,
                                   pss,
                                   sizeof(pss)),
          0,
          NULL,
          0u,
          NULL);
    pss[100] ^= 0x10u;
    check("rsa-pss-forged",
          wasmos_crypto_rsa_verify(WASMOS_CRYPTO_RSA_PSS,
                                   WASMOS_CRYPTO_SHA256,
                                   key,
                                   key_len,
                                   msg,
                                   msg_len,
                                   pss,
                                   sizeof(pss)),
          WASMOS_ERR_CRYPTO_SIGNATURE,
          NULL,
          0u,
          NULL);
    check("rsa-badkey",
          wasmos_crypto_rsa_verify(WASMOS_CRYPTO_RSA_PKCS1_V15,
                                   WASMOS_CRYPTO_SHA256,
                                   key + 1,
                                   key_len - 1u,
                                   msg,
                                   msg_len,
                                   v15,
                                   sizeof(v15)),
          WASMOS_ERR_CRYPTO_BAD_KEY,
          NULL,
          0u,
          NULL);
}

/* Randomness and fresh keys: two draws differ; two X25519 and two P-256 key
 * pairs agree on their shared secrets; a fresh P-256 key and a fresh Ed25519
 * key sign and verify. */
static void check_random(void) {
    uint8_t a[32];
    uint8_t b[32];
    int32_t rc = wasmos_crypto_random(a, sizeof(a));
    if (rc == 0) {
        rc = wasmos_crypto_random(b, sizeof(b));
    }
    check_ent("random", rc == 0 && memcmp(a, b, sizeof(a)) == 0 ? 1 : rc, 0, NULL, 0u, NULL);
    for (uint32_t curve = WASMOS_CRYPTO_X25519; curve <= WASMOS_CRYPTO_P256; ++curve) {
        uint8_t a_priv[32];
        uint8_t b_priv[32];
        uint8_t a_pub[65];
        uint8_t b_pub[65];
        uint8_t s1[32];
        uint8_t s2[32];
        rc = wasmos_crypto_ec_keypair(curve, a_priv, a_pub);
        if (rc == 0) {
            rc = wasmos_crypto_ec_keypair(curve, b_priv, b_pub);
        }
        if (rc == 0) {
            rc = wasmos_crypto_ecdh(curve, a_priv, b_pub, s1);
        }
        if (rc == 0) {
            rc = wasmos_crypto_ecdh(curve, b_priv, a_pub, s2);
        }
        check_ent(curve == WASMOS_CRYPTO_X25519 ? "x25519-keypair" : "p256-keypair",
                  rc == 0 && memcmp(s1, s2, sizeof(s1)) != 0 ? 1 : rc,
                  0,
                  NULL,
                  0u,
                  NULL);
        if (curve == WASMOS_CRYPTO_P256) {
            /* Signs with the first key pair, when it was made. */
            uint8_t sig[64];
            if (rc == 0) {
                rc = wasmos_crypto_ecdsa_sign(WASMOS_CRYPTO_SHA384, a_priv, k_abc, 3u, sig);
            }
            if (rc == 0) {
                rc = wasmos_crypto_ecdsa_verify(WASMOS_CRYPTO_SHA384, a_pub, k_abc, 3u, sig);
            }
            check_ent("ecdsa-fresh", rc, 0, NULL, 0u, NULL);
        }
    }
    /* A fresh Ed25519 key pair: the public key is the private key's, and a
     * signature under it verifies. `ed_priv` starts as a fill of 0xa5. */
    uint8_t ed_priv[32];
    uint8_t ed_pub[32];
    uint8_t ed_pub2[32];
    uint8_t ed_sig[64];
    memset(ed_priv, 0xa5, sizeof(ed_priv));
    rc = wasmos_crypto_ed25519_keypair(ed_priv, ed_pub);
    /* What the key pair left in `ed_priv`: with entropy a key in place of the
     * fill; without, zeros, so no part of a key outlives the failed call. */
    int32_t keypair_rc = rc;
    uint8_t ed_priv_after[32];
    memcpy(ed_priv_after, ed_priv, sizeof(ed_priv));
    if (rc == 0) {
        rc = wasmos_crypto_ed25519_public(ed_priv, ed_pub2);
    }
    if (rc == 0 && memcmp(ed_pub, ed_pub2, sizeof(ed_pub)) != 0) {
        rc = 1;
    }
    if (rc == 0) {
        rc = wasmos_crypto_ed25519_sign(ed_priv, k_abc, 3u, ed_sig);
    }
    if (rc == 0) {
        rc = wasmos_crypto_ed25519_verify(ed_pub, k_abc, 3u, ed_sig);
    }
    check_ent("ed25519-keypair", rc, 0, NULL, 0u, NULL);
    if (g_entropy) {
        int filled = 1;
        for (uint32_t i = 0; i < sizeof(ed_priv_after); ++i) {
            filled &= ed_priv_after[i] == 0xa5u;
        }
        check("ed25519-keypair-priv", keypair_rc == 0 && !filled ? 0 : 1, 0, NULL, 0u, NULL);
    } else {
        g_ok_suffix = " no-entropy";
        check("ed25519-keypair-priv",
              keypair_rc,
              WASMOS_ERR_CRYPTO_NO_ENTROPY,
              ed_priv_after,
              sizeof(ed_priv_after),
              "0000000000000000000000000000000000000000000000000000000000000000");
        g_ok_suffix = "";
    }
}

int main(void) {
    uint8_t byte;
    g_entropy = wasmos_crypto_random(&byte, 1u) == 0;
    printf("libtls_probe: entropy %s\n", g_entropy ? "available" : "unavailable");
    check_hashes();
    check_hmac();
    check_hkdf();
    check_aeads();
    check_ecdh();
    check_ecdsa();
    check_ed25519();
    check_rsa();
    check_rsa_policy();
    check_random();
    printf("libtls_probe: %d passed %d failed\n", g_passed, g_failed);
    return g_failed != 0;
}
