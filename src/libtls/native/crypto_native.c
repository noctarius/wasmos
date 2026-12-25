/* crypto_native.c - the crypto API of libtls.wlp on the PSA Crypto API of
 * mbedTLS 3.6, and Ed25519 from Monocypher 4.0.3: the native side of the
 * functions libtls.nlib.yaml bridges (wasmos/crypto.h documents each;
 * docs/architecture/41-dynamic-libraries.md, "Native-Backed Libraries").
 *
 * Every function runs on a fiber of the bridge (wasmos/nbridge.h). Its pointer
 * arguments address the facade's linear memory, over exactly the ranges the
 * interface file declares. Keys arrive as bytes in caller-owned buffers: each
 * call imports them as volatile PSA keys and destroys them before it returns
 * (an Ed25519 call wipes the key it derives on its stack instead), so no key
 * outlives the call that used it and no handle to native memory crosses the
 * bridge. */
#include <string.h>

#include "libtls_internal.h"
#include "libtls_native.h"
#include "mbedtls/pk.h"
#include "monocypher-ed25519.h"
#include "psa/crypto.h"
#include "wasmos/crypto.h"
#include "wasmos_status.h"

/* The facade's randomness callback (libtls_init), as libtls_call_random
 * takes it; 0 until the facade has called libtls_init. */
static uint32_t g_random_fn;

int libtls_entropy_failed;

/* The packed code of a PSA status other than PSA_SUCCESS (PSA Crypto API 1.1,
 * 4.1 "Status codes"). `invalid_signature` names the failure of the call's
 * own check: AUTH for an AEAD open, SIGNATURE for a verification. */
static int32_t crypto_status(psa_status_t status, int32_t invalid_signature) {
    switch (status) {
    case PSA_SUCCESS:
        return 0;
    case PSA_ERROR_INVALID_SIGNATURE:
        return invalid_signature;
    case PSA_ERROR_BUFFER_TOO_SMALL:
        return WASMOS_ERR_CRYPTO_BUFFER_TOO_SMALL;
    case PSA_ERROR_NOT_SUPPORTED:
        return WASMOS_ERR_CRYPTO_UNSUPPORTED;
    case PSA_ERROR_INSUFFICIENT_MEMORY:
        return WASMOS_ERR_CRYPTO_NO_MEMORY;
    case PSA_ERROR_INSUFFICIENT_ENTROPY:
        return WASMOS_ERR_CRYPTO_NO_ENTROPY;
    case PSA_ERROR_INVALID_ARGUMENT:
        return WASMOS_ERR_CRYPTO_BAD_ARGS;
    default:
        return WASMOS_ERR_CRYPTO_FAILED;
    }
}

/* The PSA hash algorithm of WASMOS_CRYPTO_SHA*, or 0 for another value. */
static psa_algorithm_t hash_alg(uint32_t alg) {
    switch (alg) {
    case WASMOS_CRYPTO_SHA256:
        return PSA_ALG_SHA_256;
    case WASMOS_CRYPTO_SHA384:
        return PSA_ALG_SHA_384;
    case WASMOS_CRYPTO_SHA512:
        return PSA_ALG_SHA_512;
    case WASMOS_CRYPTO_SHA3_256:
        return PSA_ALG_SHA3_256;
    case WASMOS_CRYPTO_SHA3_384:
        return PSA_ALG_SHA3_384;
    case WASMOS_CRYPTO_SHA3_512:
        return PSA_ALG_SHA3_512;
    default:
        return 0;
    }
}

/* Whether `h` is a SHA-2 hash, the family ECDSA and RSA signatures name. */
static int is_sha2(psa_algorithm_t h) {
    return h == PSA_ALG_SHA_256 || h == PSA_ALG_SHA_384 || h == PSA_ALG_SHA_512;
}

/* Whether a buffer the interface lets be NULL is present for its length: a
 * NULL pointer is only an empty buffer. */
static int buffer_ok(const void* p, uint32_t len) {
    return p != NULL || len == 0u;
}

psa_status_t mbedtls_psa_external_get_random(mbedtls_psa_external_random_context_t* context,
                                             uint8_t* output, size_t output_size,
                                             size_t* output_length);

/* The external RNG of the PSA core (MBEDTLS_PSA_CRYPTO_EXTERNAL_RNG): bytes
 * the facade draws from the kernel's entropy (random_get). The callback can
 * write only linear memory, and `output` may lie on a fiber stack, so the
 * bytes pass through a block of the library heap, which is cleared before it
 * is freed. */
psa_status_t mbedtls_psa_external_get_random(mbedtls_psa_external_random_context_t* context,
                                             uint8_t* output, size_t output_size,
                                             size_t* output_length) {
    enum { CHUNK = 256 };
    (void)context;
    *output_length = 0;
    if (g_random_fn == 0u) {
        libtls_entropy_failed = 1;
        return PSA_ERROR_INSUFFICIENT_ENTROPY;
    }
    uint8_t* bounce = wasmos_nbridge_malloc(CHUNK);
    if (bounce == NULL) {
        return PSA_ERROR_INSUFFICIENT_MEMORY;
    }
    psa_status_t status = PSA_SUCCESS;
    size_t done = 0;
    while (done < output_size) {
        uint32_t n = output_size - done < CHUNK ? (uint32_t)(output_size - done) : CHUNK;
        if (libtls_call_random(g_random_fn, bounce, n) != 0) {
            libtls_entropy_failed = 1;
            status = PSA_ERROR_INSUFFICIENT_ENTROPY;
            break;
        }
        memcpy(output + done, bounce, n);
        done += n;
    }
    mbedtls_platform_zeroize(bounce, CHUNK);
    wasmos_nbridge_free(bounce);
    if (status == PSA_SUCCESS) {
        *output_length = output_size;
    }
    return status;
}

int32_t libtls_init(uint32_t random) {
    g_random_fn = random;
    return crypto_status(psa_crypto_init(), WASMOS_ERR_CRYPTO_FAILED);
}

int32_t libtls_hash(uint32_t alg, const void* in, uint32_t in_len, void* out, uint32_t out_cap) {
    psa_algorithm_t h = hash_alg(alg);
    size_t len = 0;
    if (h == 0 || !buffer_ok(in, in_len) || !buffer_ok(out, out_cap)) {
        return WASMOS_ERR_CRYPTO_BAD_ARGS;
    }
    if (out_cap < PSA_HASH_LENGTH(h)) {
        return WASMOS_ERR_CRYPTO_BUFFER_TOO_SMALL;
    }
    psa_status_t status = psa_hash_compute(h, in, in_len, out, out_cap, &len);
    return status == PSA_SUCCESS ? (int32_t)len : crypto_status(status, WASMOS_ERR_CRYPTO_FAILED);
}

/* Imports the HMAC key of `key_len` bytes at `key` under hash `h` for `usage`;
 * on success the caller destroys *id. HMAC pads a key shorter than the hash's
 * block with zero bytes and first hashes a longer one (RFC 2104, 2): the
 * empty key, which PSA does not import, is therefore the one zero byte, and
 * a key over the block is imported as its digest, so a key of any length
 * imports (PSA refuses keys over PSA_MAX_KEY_BITS). */
static int32_t hmac_import(psa_algorithm_t h, const void* key, uint32_t key_len,
                           psa_key_usage_t usage, mbedtls_svc_key_id_t* id) {
    static const uint8_t zero_key[1] = {0};
    uint8_t digest[PSA_HASH_MAX_SIZE];
    size_t digest_len = 0;
    psa_key_attributes_t attr = PSA_KEY_ATTRIBUTES_INIT;
    psa_status_t status = PSA_SUCCESS;
    if (key_len == 0u) {
        key = zero_key;
        key_len = sizeof(zero_key);
    } else if (key_len > PSA_HASH_BLOCK_LENGTH(h)) {
        status = psa_hash_compute(h, key, key_len, digest, sizeof(digest), &digest_len);
        key = digest;
        key_len = (uint32_t)digest_len;
    }
    if (status == PSA_SUCCESS) {
        psa_set_key_type(&attr, PSA_KEY_TYPE_HMAC);
        psa_set_key_usage_flags(&attr, usage);
        psa_set_key_algorithm(&attr, PSA_ALG_HMAC(h));
        status = psa_import_key(&attr, key, key_len, id);
    }
    mbedtls_platform_zeroize(digest, sizeof(digest));
    return crypto_status(status, WASMOS_ERR_CRYPTO_FAILED);
}

int32_t libtls_hmac(uint32_t alg, const void* key, uint32_t key_len, const void* in,
                    uint32_t in_len, void* out, uint32_t out_cap) {
    psa_algorithm_t h = hash_alg(alg);
    mbedtls_svc_key_id_t id = MBEDTLS_SVC_KEY_ID_INIT;
    size_t len = 0;
    if (h == 0 || !buffer_ok(key, key_len) || !buffer_ok(in, in_len) || !buffer_ok(out, out_cap)) {
        return WASMOS_ERR_CRYPTO_BAD_ARGS;
    }
    if (out_cap < PSA_HASH_LENGTH(h)) {
        return WASMOS_ERR_CRYPTO_BUFFER_TOO_SMALL;
    }
    int32_t rc = hmac_import(h, key, key_len, PSA_KEY_USAGE_SIGN_MESSAGE, &id);
    if (rc != 0) {
        return rc;
    }
    psa_status_t status = psa_mac_compute(id, PSA_ALG_HMAC(h), in, in_len, out, out_cap, &len);
    psa_destroy_key(id);
    return status == PSA_SUCCESS ? (int32_t)len : crypto_status(status, WASMOS_ERR_CRYPTO_FAILED);
}

int32_t libtls_hmac_verify(uint32_t alg, const void* key, uint32_t key_len, const void* in,
                           uint32_t in_len, const void* tag, uint32_t tag_len) {
    psa_algorithm_t h = hash_alg(alg);
    mbedtls_svc_key_id_t id = MBEDTLS_SVC_KEY_ID_INIT;
    if (h == 0 || !buffer_ok(key, key_len) || !buffer_ok(in, in_len) || tag == NULL ||
        tag_len != PSA_HASH_LENGTH(h)) {
        return WASMOS_ERR_CRYPTO_BAD_ARGS;
    }
    int32_t rc = hmac_import(h, key, key_len, PSA_KEY_USAGE_VERIFY_MESSAGE, &id);
    if (rc != 0) {
        return rc;
    }
    /* psa_mac_verify compares the tags in constant time (mbedtls_ct_memcmp). */
    psa_status_t status = psa_mac_verify(id, PSA_ALG_HMAC(h), in, in_len, tag, tag_len);
    psa_destroy_key(id);
    return crypto_status(status, WASMOS_ERR_CRYPTO_AUTH);
}

/* One HKDF step (RFC 5869, 2.2 and 2.3) as a PSA key derivation: `secret`
 * then, when `info_input` is set, `info`, after the salt when one is given.
 * Writes exactly `out_len` bytes. */
static int32_t hkdf_step(psa_algorithm_t alg, const void* salt, uint32_t salt_len,
                         const void* secret, uint32_t secret_len, int info_input, const void* info,
                         uint32_t info_len, void* out, uint32_t out_len) {
    static const uint8_t empty[1] = {0};
    psa_key_derivation_operation_t op = PSA_KEY_DERIVATION_OPERATION_INIT;
    psa_status_t status = psa_key_derivation_setup(&op, alg);
    if (status == PSA_SUCCESS && salt_len != 0u) {
        status = psa_key_derivation_input_bytes(&op, PSA_KEY_DERIVATION_INPUT_SALT, salt, salt_len);
    }
    if (status == PSA_SUCCESS) {
        status = psa_key_derivation_input_bytes(
            &op, PSA_KEY_DERIVATION_INPUT_SECRET, secret_len ? secret : empty, secret_len);
    }
    if (status == PSA_SUCCESS && info_input) {
        status = psa_key_derivation_input_bytes(
            &op, PSA_KEY_DERIVATION_INPUT_INFO, info_len ? info : empty, info_len);
    }
    if (status == PSA_SUCCESS) {
        status = psa_key_derivation_output_bytes(&op, out, out_len);
    }
    psa_key_derivation_abort(&op);
    return crypto_status(status, WASMOS_ERR_CRYPTO_FAILED);
}

int32_t libtls_hkdf_extract(uint32_t alg, const void* salt, uint32_t salt_len, const void* ikm,
                            uint32_t ikm_len, void* prk, uint32_t prk_cap) {
    psa_algorithm_t h = hash_alg(alg);
    if (h == 0 || !buffer_ok(salt, salt_len) || !buffer_ok(ikm, ikm_len) ||
        !buffer_ok(prk, prk_cap)) {
        return WASMOS_ERR_CRYPTO_BAD_ARGS;
    }
    uint32_t len = PSA_HASH_LENGTH(h);
    if (prk_cap < len) {
        return WASMOS_ERR_CRYPTO_BUFFER_TOO_SMALL;
    }
    /* An absent salt is HashLen zero bytes (RFC 5869, 2.2), given as such:
     * PSA's extract-only HKDF takes no default. */
    static const uint8_t zero_salt[WASMOS_CRYPTO_MAX_DIGEST] = {0};
    if (salt_len == 0u) {
        salt = zero_salt;
        salt_len = len;
    }
    int32_t rc =
        hkdf_step(PSA_ALG_HKDF_EXTRACT(h), salt, salt_len, ikm, ikm_len, 0, NULL, 0u, prk, len);
    return rc == 0 ? (int32_t)len : rc;
}

int32_t libtls_hkdf_expand(uint32_t alg, const void* prk, uint32_t prk_len, const void* info,
                           uint32_t info_len, void* out, uint32_t out_len) {
    psa_algorithm_t h = hash_alg(alg);
    /* At most 255 blocks of output (RFC 5869, 2.3), and a PRK at least a hash
     * long (2.3: "PRK ... of at least HashLen octets"). */
    if (h == 0 || !buffer_ok(info, info_len) || out == NULL || out_len == 0u ||
        out_len > 255u * PSA_HASH_LENGTH(h) || prk == NULL || prk_len < PSA_HASH_LENGTH(h)) {
        return WASMOS_ERR_CRYPTO_BAD_ARGS;
    }
    return hkdf_step(
        PSA_ALG_HKDF_EXPAND(h), NULL, 0u, prk, prk_len, 1, info, info_len, out, out_len);
}

/* The key type, key bits and PSA algorithm of WASMOS_CRYPTO_AES_*_GCM and
 * WASMOS_CRYPTO_CHACHA20_POLY1305; 0 for another value. */
static psa_algorithm_t aead_alg(uint32_t alg, psa_key_type_t* type, size_t* bits) {
    switch (alg) {
    case WASMOS_CRYPTO_AES_128_GCM:
        *type = PSA_KEY_TYPE_AES;
        *bits = 128;
        return PSA_ALG_GCM;
    case WASMOS_CRYPTO_AES_256_GCM:
        *type = PSA_KEY_TYPE_AES;
        *bits = 256;
        return PSA_ALG_GCM;
    case WASMOS_CRYPTO_CHACHA20_POLY1305:
        *type = PSA_KEY_TYPE_CHACHA20;
        *bits = 256;
        return PSA_ALG_CHACHA20_POLY1305;
    default:
        return 0;
    }
}

/* AEAD seal (`seal` set) or open of `in_len` bytes into `out`, whose length
 * the interface file fixes: in_len + 16 for a seal, in_len - 16 for an open. */
static int32_t aead(int seal, uint32_t alg, const void* key, const void* nonce, const void* aad,
                    uint32_t aad_len, const void* in, uint32_t in_len, void* out) {
    psa_key_type_t type = 0;
    size_t bits = 0;
    psa_algorithm_t a = aead_alg(alg, &type, &bits);
    psa_key_attributes_t attr = PSA_KEY_ATTRIBUTES_INIT;
    mbedtls_svc_key_id_t id = MBEDTLS_SVC_KEY_ID_INIT;
    size_t len = 0;
    if (a == 0 || key == NULL || nonce == NULL || !buffer_ok(aad, aad_len) ||
        !buffer_ok(in, in_len) || (seal && in_len > 0x7FFFFFFFu - WASMOS_CRYPTO_AEAD_TAG) ||
        (!seal && in_len < WASMOS_CRYPTO_AEAD_TAG)) {
        return WASMOS_ERR_CRYPTO_BAD_ARGS;
    }
    uint32_t out_len = seal ? in_len + WASMOS_CRYPTO_AEAD_TAG : in_len - WASMOS_CRYPTO_AEAD_TAG;
    if (out == NULL && out_len != 0u) {
        return WASMOS_ERR_CRYPTO_BAD_ARGS;
    }
    psa_set_key_type(&attr, type);
    psa_set_key_bits(&attr, bits);
    psa_set_key_usage_flags(&attr, seal ? PSA_KEY_USAGE_ENCRYPT : PSA_KEY_USAGE_DECRYPT);
    psa_set_key_algorithm(&attr, a);
    psa_status_t status = psa_import_key(&attr, key, bits / 8u, &id);
    if (status == PSA_SUCCESS) {
        status = seal ? psa_aead_encrypt(id,
                                         a,
                                         nonce,
                                         WASMOS_CRYPTO_AEAD_NONCE,
                                         aad,
                                         aad_len,
                                         in,
                                         in_len,
                                         out,
                                         out_len,
                                         &len)
                      : psa_aead_decrypt(id,
                                         a,
                                         nonce,
                                         WASMOS_CRYPTO_AEAD_NONCE,
                                         aad,
                                         aad_len,
                                         in,
                                         in_len,
                                         out,
                                         out_len,
                                         &len);
        psa_destroy_key(id);
    }
    return status == PSA_SUCCESS ? (int32_t)len : crypto_status(status, WASMOS_ERR_CRYPTO_AUTH);
}

int32_t libtls_aead_seal(uint32_t alg, const void* key, const void* nonce, const void* aad,
                         uint32_t aad_len, const void* in, uint32_t in_len, void* out) {
    return aead(1, alg, key, nonce, aad, aad_len, in, in_len, out);
}

int32_t libtls_aead_open(uint32_t alg, const void* key, const void* nonce, const void* aad,
                         uint32_t aad_len, const void* in, uint32_t in_len, void* out) {
    return aead(0, alg, key, nonce, aad, aad_len, in, in_len, out);
}

/* The PSA key-pair type and key bits of WASMOS_CRYPTO_X25519 and
 * WASMOS_CRYPTO_P256, and the length of its public key; 0 for another
 * value. */
static psa_key_type_t ec_pair_type(uint32_t curve, size_t* bits, uint32_t* pub_len) {
    switch (curve) {
    case WASMOS_CRYPTO_X25519:
        *bits = 255;
        *pub_len = WASMOS_CRYPTO_X25519_PUBLIC;
        return PSA_KEY_TYPE_ECC_KEY_PAIR(PSA_ECC_FAMILY_MONTGOMERY);
    case WASMOS_CRYPTO_P256:
        *bits = 256;
        *pub_len = WASMOS_CRYPTO_P256_PUBLIC;
        return PSA_KEY_TYPE_ECC_KEY_PAIR(PSA_ECC_FAMILY_SECP_R1);
    default:
        return 0;
    }
}

/* Imports the private key `priv` of `curve` with `usage` and `alg`; on success
 * the caller destroys *id. An import PSA refuses for its value is BAD_KEY. */
static int32_t ec_import_private(uint32_t curve, const void* priv, psa_key_usage_t usage,
                                 psa_algorithm_t alg, mbedtls_svc_key_id_t* id, uint32_t* pub_len) {
    size_t bits = 0;
    psa_key_type_t type = ec_pair_type(curve, &bits, pub_len);
    psa_key_attributes_t attr = PSA_KEY_ATTRIBUTES_INIT;
    if (type == 0 || priv == NULL) {
        return WASMOS_ERR_CRYPTO_BAD_ARGS;
    }
    psa_set_key_type(&attr, type);
    psa_set_key_bits(&attr, bits);
    psa_set_key_usage_flags(&attr, usage);
    psa_set_key_algorithm(&attr, alg);
    psa_status_t status = psa_import_key(&attr, priv, WASMOS_CRYPTO_EC_PRIVATE, id);
    if (status == PSA_ERROR_INVALID_ARGUMENT) {
        return WASMOS_ERR_CRYPTO_BAD_KEY;
    }
    return crypto_status(status, WASMOS_ERR_CRYPTO_FAILED);
}

int32_t libtls_ec_keypair(uint32_t curve, void* priv, void* pub) {
    size_t bits = 0;
    uint32_t pub_len = 0;
    psa_key_type_t type = ec_pair_type(curve, &bits, &pub_len);
    psa_key_attributes_t attr = PSA_KEY_ATTRIBUTES_INIT;
    mbedtls_svc_key_id_t id = MBEDTLS_SVC_KEY_ID_INIT;
    size_t len = 0;
    if (type == 0 || priv == NULL || pub == NULL) {
        return WASMOS_ERR_CRYPTO_BAD_ARGS;
    }
    psa_set_key_type(&attr, type);
    psa_set_key_bits(&attr, bits);
    psa_set_key_usage_flags(&attr, PSA_KEY_USAGE_EXPORT);
    psa_status_t status = psa_generate_key(&attr, &id);
    if (status == PSA_SUCCESS) {
        status = psa_export_key(id, priv, WASMOS_CRYPTO_EC_PRIVATE, &len);
        if (status == PSA_SUCCESS) {
            status = psa_export_public_key(id, pub, pub_len, &len);
        }
        psa_destroy_key(id);
    }
    if (status != PSA_SUCCESS) {
        mbedtls_platform_zeroize(priv, WASMOS_CRYPTO_EC_PRIVATE);
    }
    return crypto_status(status, WASMOS_ERR_CRYPTO_FAILED);
}

int32_t libtls_ec_public(uint32_t curve, const void* priv, void* pub) {
    mbedtls_svc_key_id_t id = MBEDTLS_SVC_KEY_ID_INIT;
    uint32_t pub_len = 0;
    size_t len = 0;
    if (pub == NULL) {
        return WASMOS_ERR_CRYPTO_BAD_ARGS;
    }
    int32_t rc = ec_import_private(curve, priv, 0, 0, &id, &pub_len);
    if (rc != 0) {
        return rc;
    }
    psa_status_t status = psa_export_public_key(id, pub, pub_len, &len);
    psa_destroy_key(id);
    return crypto_status(status, WASMOS_ERR_CRYPTO_FAILED);
}

int32_t libtls_ecdh(uint32_t curve, const void* priv, const void* peer, void* shared) {
    mbedtls_svc_key_id_t id = MBEDTLS_SVC_KEY_ID_INIT;
    uint32_t pub_len = 0;
    size_t len = 0;
    if (peer == NULL || shared == NULL) {
        return WASMOS_ERR_CRYPTO_BAD_ARGS;
    }
    int32_t rc = ec_import_private(curve, priv, PSA_KEY_USAGE_DERIVE, PSA_ALG_ECDH, &id, &pub_len);
    if (rc != 0) {
        return rc;
    }
    psa_status_t status = psa_raw_key_agreement(
        PSA_ALG_ECDH, id, peer, pub_len, shared, WASMOS_CRYPTO_ECDH_SHARED, &len);
    psa_destroy_key(id);
    /* A peer key that is not a point of the curve. */
    if (status == PSA_ERROR_INVALID_ARGUMENT) {
        return WASMOS_ERR_CRYPTO_BAD_KEY;
    }
    return crypto_status(status, WASMOS_ERR_CRYPTO_FAILED);
}

int32_t libtls_ecdsa_sign(uint32_t hash, const void* priv, const void* msg, uint32_t msg_len,
                          void* sig) {
    psa_algorithm_t h = hash_alg(hash);
    mbedtls_svc_key_id_t id = MBEDTLS_SVC_KEY_ID_INIT;
    uint32_t pub_len = 0;
    size_t len = 0;
    if (h == 0 || !is_sha2(h) || !buffer_ok(msg, msg_len) || sig == NULL) {
        return WASMOS_ERR_CRYPTO_BAD_ARGS;
    }
    int32_t rc = ec_import_private(WASMOS_CRYPTO_P256,
                                   priv,
                                   PSA_KEY_USAGE_SIGN_MESSAGE,
                                   PSA_ALG_DETERMINISTIC_ECDSA(h),
                                   &id,
                                   &pub_len);
    if (rc != 0) {
        return rc;
    }
    psa_status_t status = psa_sign_message(
        id, PSA_ALG_DETERMINISTIC_ECDSA(h), msg, msg_len, sig, WASMOS_CRYPTO_ECDSA_SIG, &len);
    psa_destroy_key(id);
    return crypto_status(status, WASMOS_ERR_CRYPTO_FAILED);
}

int32_t libtls_ecdsa_verify(uint32_t hash, const void* pub, const void* msg, uint32_t msg_len,
                            const void* sig) {
    psa_algorithm_t h = hash_alg(hash);
    psa_key_attributes_t attr = PSA_KEY_ATTRIBUTES_INIT;
    mbedtls_svc_key_id_t id = MBEDTLS_SVC_KEY_ID_INIT;
    if (h == 0 || !is_sha2(h) || pub == NULL || !buffer_ok(msg, msg_len) || sig == NULL) {
        return WASMOS_ERR_CRYPTO_BAD_ARGS;
    }
    psa_set_key_type(&attr, PSA_KEY_TYPE_ECC_PUBLIC_KEY(PSA_ECC_FAMILY_SECP_R1));
    psa_set_key_bits(&attr, 256);
    psa_set_key_usage_flags(&attr, PSA_KEY_USAGE_VERIFY_MESSAGE);
    psa_set_key_algorithm(&attr, PSA_ALG_ECDSA(h));
    psa_status_t status = psa_import_key(&attr, pub, WASMOS_CRYPTO_P256_PUBLIC, &id);
    if (status == PSA_ERROR_INVALID_ARGUMENT) {
        return WASMOS_ERR_CRYPTO_BAD_KEY;
    }
    if (status == PSA_SUCCESS) {
        status =
            psa_verify_message(id, PSA_ALG_ECDSA(h), msg, msg_len, sig, WASMOS_CRYPTO_ECDSA_SIG);
        psa_destroy_key(id);
    }
    return crypto_status(status, WASMOS_ERR_CRYPTO_SIGNATURE);
}

/* The RSA moduli the API verifies under: at least 2048 bits (NIST SP
 * 800-131A, "Transitions"), at most PSA's 4096 (PSA_VENDOR_RSA_MAX_KEY_BITS). */
enum { RSA_MIN_BITS = 2048, RSA_MAX_BITS = 4096 };

int32_t libtls_rsa_verify(uint32_t scheme, uint32_t hash, const void* key, uint32_t key_len,
                          const void* msg, uint32_t msg_len, const void* sig, uint32_t sig_len) {
    psa_algorithm_t h = hash_alg(hash);
    psa_algorithm_t alg;
    mbedtls_pk_context pk;
    psa_key_attributes_t attr = PSA_KEY_ATTRIBUTES_INIT;
    mbedtls_svc_key_id_t id = MBEDTLS_SVC_KEY_ID_INIT;
    if (h == 0 || !is_sha2(h) || key == NULL || key_len == 0u || !buffer_ok(msg, msg_len) ||
        sig == NULL || sig_len == 0u) {
        return WASMOS_ERR_CRYPTO_BAD_ARGS;
    }
    if (scheme == WASMOS_CRYPTO_RSA_PKCS1_V15) {
        alg = PSA_ALG_RSA_PKCS1V15_SIGN(h);
    } else if (scheme == WASMOS_CRYPTO_RSA_PSS) {
        alg = PSA_ALG_RSA_PSS_ANY_SALT(h);
    } else if (scheme == WASMOS_CRYPTO_RSA_PSS_STRICT) {
        /* The salt is as long as the hash for every modulus the API takes
         * (PSA: the longest salt up to the hash length the modulus has room
         * for; 2048 bits leaves room for a SHA-512 one). */
        alg = PSA_ALG_RSA_PSS(h);
    } else {
        return WASMOS_ERR_CRYPTO_BAD_ARGS;
    }
    mbedtls_pk_init(&pk);
    int parse = mbedtls_pk_parse_public_key(&pk, key, key_len);
    int32_t rc = 0;
    /* PK_ALLOC_FAILED covers only the key context; a failed bignum limb
     * allocation surfaces as PK_INVALID_PUBKEY (pkparse.c) and maps to
     * BAD_KEY below. */
    if (parse == MBEDTLS_ERR_PK_ALLOC_FAILED) {
        rc = WASMOS_ERR_CRYPTO_NO_MEMORY;
    } else if (parse != 0 || mbedtls_pk_get_type(&pk) != MBEDTLS_PK_RSA) {
        /* A modulus over MBEDTLS_MPI_MAX_SIZE (8192 bits) does not parse
         * either. */
        rc = WASMOS_ERR_CRYPTO_BAD_KEY;
    } else if (mbedtls_pk_get_bitlen(&pk) < RSA_MIN_BITS) {
        rc = WASMOS_ERR_CRYPTO_WEAK_KEY;
    } else if (mbedtls_pk_get_bitlen(&pk) > RSA_MAX_BITS) {
        rc = WASMOS_ERR_CRYPTO_UNSUPPORTED;
    } else if (mbedtls_pk_get_psa_attributes(&pk, PSA_KEY_USAGE_VERIFY_MESSAGE, &attr) != 0) {
        rc = WASMOS_ERR_CRYPTO_BAD_KEY;
    } else {
        psa_set_key_algorithm(&attr, alg);
        /* PK error codes (PSA_PK_TO_MBEDTLS_ERR of the import's status). */
        int import = mbedtls_pk_import_into_psa(&pk, &attr, &id);
        if (import == MBEDTLS_ERR_PK_ALLOC_FAILED) {
            rc = WASMOS_ERR_CRYPTO_NO_MEMORY;
        } else if (import == MBEDTLS_ERR_PK_FEATURE_UNAVAILABLE) {
            rc = WASMOS_ERR_CRYPTO_UNSUPPORTED;
        } else if (import != 0) {
            rc = WASMOS_ERR_CRYPTO_BAD_KEY;
        }
    }
    mbedtls_pk_free(&pk);
    if (rc != 0) {
        return rc;
    }
    psa_status_t status = psa_verify_message(id, alg, msg, msg_len, sig, sig_len);
    psa_destroy_key(id);
    return crypto_status(status, WASMOS_ERR_CRYPTO_SIGNATURE);
}

/* Ed25519 (RFC 8032, 5.1) is Monocypher's SHA-512 variant
 * (libs/monocypher, src/optional/monocypher-ed25519.c); mbedTLS 3.6 has none.
 * The private key is RFC 8032's 32-byte seed (5.1.5). Monocypher signs with
 * a 64-byte secret key, the seed then the public key, which each call
 * derives on its fiber's stack and wipes (crypto_wipe) before it returns.
 * Signing is deterministic and draws no randomness. */

/* Derives Monocypher's secret key and the public key from the seed `priv`.
 * crypto_ed25519_key_pair wipes the seed it is given, so it gets a copy:
 * the caller's buffer is const. */
static void ed25519_expand(const void* priv, uint8_t secret[64], uint8_t pub[32]) {
    uint8_t seed[WASMOS_CRYPTO_ED25519_PRIVATE];
    memcpy(seed, priv, sizeof(seed));
    crypto_ed25519_key_pair(secret, pub, seed);
}

int32_t libtls_ed25519_public(const void* priv, void* pub) {
    uint8_t secret[64];
    if (priv == NULL || pub == NULL) {
        return WASMOS_ERR_CRYPTO_BAD_ARGS;
    }
    ed25519_expand(priv, secret, pub);
    crypto_wipe(secret, sizeof(secret));
    return 0;
}

int32_t libtls_ed25519_sign(const void* priv, const void* msg, uint32_t msg_len, void* sig) {
    uint8_t secret[64];
    uint8_t pub[WASMOS_CRYPTO_ED25519_PUBLIC];
    if (priv == NULL || !buffer_ok(msg, msg_len) || sig == NULL) {
        return WASMOS_ERR_CRYPTO_BAD_ARGS;
    }
    ed25519_expand(priv, secret, pub);
    crypto_ed25519_sign(sig, secret, msg, msg_len);
    crypto_wipe(secret, sizeof(secret));
    return 0;
}

int32_t libtls_ed25519_verify(const void* pub, const void* msg, uint32_t msg_len, const void* sig) {
    if (pub == NULL || !buffer_ok(msg, msg_len) || sig == NULL) {
        return WASMOS_ERR_CRYPTO_BAD_ARGS;
    }
    /* Refuses an S of at least the group order L (RFC 8032, 5.1.7) and a
     * public key or R that does not decode to a point of the curve. */
    return crypto_ed25519_check(sig, pub, msg, msg_len) == 0 ? 0 : WASMOS_ERR_CRYPTO_SIGNATURE;
}
