/* crypto_facade.c - the crypto API of libtls.wlp (wasmos/crypto.h): the wasm
 * side, which calls the native functions libtls.nlib.yaml bridges
 * (abi/generated/nlib/libtls/libtls.h) and supplies the native code's
 * randomness from random_get. */
#include "wasmos/crypto.h"

#include <stddef.h>

#include "libtls.h"
#include "libtls_facade.h"
#include "wasmos_status.h"

__attribute__((import_module("wasi_snapshot_preview1"), import_name("random_get"))) extern int32_t
wasi_random_get(void* buf, uint32_t len);

int32_t wasmos_crypto_random(void* out, uint32_t len) {
    if (out == NULL && len != 0u) {
        return WASMOS_ERR_CRYPTO_BAD_ARGS;
    }
    if (len == 0u) {
        return 0;
    }
    /* random_get is the only entropy source: it answers WASMOS_UNSUPPORTED
     * without an RNG instruction (abi/hostcalls.yaml), and the library then
     * fails closed -- no fallback generator of any kind.
     * TODO(#649): random_get does not consult the hrng service (virtio-rng),
     * so on a CPU without RDRAND/RNDR (aarch64 under HVF on an Apple M1) key
     * generation and every private-key elliptic-curve operation answer
     * WASMOS_ERR_CRYPTO_NO_ENTROPY. */
    return wasi_random_get(out, len) == WASMOS_OK ? 0 : WASMOS_ERR_CRYPTO_NO_ENTROPY;
}

/* The `random` callback of the bridged interface. */
static int32_t facade_random(void* buf, uint32_t len) {
    return wasmos_crypto_random(buf, len);
}

int32_t libtls_answer(int32_t status, int32_t value) {
    return status == WASMOS_NLIB_DONE ? value : status;
}

int32_t libtls_ready(void) {
    static int32_t g_ready;
    if (g_ready) {
        return 0;
    }
    int32_t value = 0;
    int32_t rc = libtls_answer(libtls_init((wasmos_nlib_funcref_t)facade_random, &value), value);
    if (rc == 0) {
        g_ready = 1;
    }
    return rc;
}

int32_t wasmos_crypto_hash(uint32_t alg, const void* in, uint32_t in_len, void* out,
                           uint32_t out_cap) {
    int32_t value = 0;
    int32_t rc = libtls_ready();
    return rc ? rc : libtls_answer(libtls_hash(alg, in, in_len, out, out_cap, &value), value);
}

int32_t wasmos_crypto_hmac(uint32_t alg, const void* key, uint32_t key_len, const void* in,
                           uint32_t in_len, void* out, uint32_t out_cap) {
    int32_t value = 0;
    int32_t rc = libtls_ready();
    return rc ? rc
              : libtls_answer(libtls_hmac(alg, key, key_len, in, in_len, out, out_cap, &value),
                              value);
}

int32_t wasmos_crypto_hmac_verify(uint32_t alg, const void* key, uint32_t key_len, const void* in,
                                  uint32_t in_len, const void* tag, uint32_t tag_len) {
    int32_t value = 0;
    int32_t rc = libtls_ready();
    return rc ? rc
              : libtls_answer(
                    libtls_hmac_verify(alg, key, key_len, in, in_len, tag, tag_len, &value), value);
}

int32_t wasmos_crypto_hkdf_extract(uint32_t alg, const void* salt, uint32_t salt_len,
                                   const void* ikm, uint32_t ikm_len, void* prk, uint32_t prk_cap) {
    int32_t value = 0;
    int32_t rc = libtls_ready();
    return rc ? rc
              : libtls_answer(
                    libtls_hkdf_extract(alg, salt, salt_len, ikm, ikm_len, prk, prk_cap, &value),
                    value);
}

int32_t wasmos_crypto_hkdf_expand(uint32_t alg, const void* prk, uint32_t prk_len, const void* info,
                                  uint32_t info_len, void* out, uint32_t out_len) {
    int32_t value = 0;
    int32_t rc = libtls_ready();
    return rc ? rc
              : libtls_answer(
                    libtls_hkdf_expand(alg, prk, prk_len, info, info_len, out, out_len, &value),
                    value);
}

int32_t wasmos_crypto_hkdf(uint32_t alg, const void* salt, uint32_t salt_len, const void* ikm,
                           uint32_t ikm_len, const void* info, uint32_t info_len, void* out,
                           uint32_t out_len) {
    uint8_t prk[WASMOS_CRYPTO_MAX_DIGEST];
    int32_t len = wasmos_crypto_hkdf_extract(alg, salt, salt_len, ikm, ikm_len, prk, sizeof(prk));
    if (len < 0) {
        return len;
    }
    int32_t rc = wasmos_crypto_hkdf_expand(alg, prk, (uint32_t)len, info, info_len, out, out_len);
    for (uint32_t i = 0; i < sizeof(prk); ++i) {
        ((volatile uint8_t*)prk)[i] = 0;
    }
    return rc;
}

int32_t wasmos_crypto_aead_seal(uint32_t alg, const void* key, const void* nonce, const void* aad,
                                uint32_t aad_len, const void* in, uint32_t in_len, void* out) {
    int32_t value = 0;
    int32_t rc = libtls_ready();
    if (rc == 0 && in_len > 0x7FFFFFFFu - WASMOS_CRYPTO_AEAD_TAG) {
        rc = WASMOS_ERR_CRYPTO_BAD_ARGS;
    }
    return rc ? rc
              : libtls_answer(
                    libtls_aead_seal(alg, key, nonce, aad, aad_len, in, in_len, out, &value),
                    value);
}

int32_t wasmos_crypto_aead_open(uint32_t alg, const void* key, const void* nonce, const void* aad,
                                uint32_t aad_len, const void* in, uint32_t in_len, void* out) {
    int32_t value = 0;
    int32_t rc = libtls_ready();
    /* An input shorter than a tag has no tag; the interface file's length of
     * `out`, in_len - 16, would wrap. */
    if (rc == 0 && in_len < WASMOS_CRYPTO_AEAD_TAG) {
        rc = WASMOS_ERR_CRYPTO_BAD_ARGS;
    }
    return rc ? rc
              : libtls_answer(
                    libtls_aead_open(alg, key, nonce, aad, aad_len, in, in_len, out, &value),
                    value);
}

int32_t wasmos_crypto_ec_keypair(uint32_t curve, void* priv, void* pub) {
    int32_t value = 0;
    int32_t rc = libtls_ready();
    return rc ? rc : libtls_answer(libtls_ec_keypair(curve, priv, pub, &value), value);
}

int32_t wasmos_crypto_ec_public(uint32_t curve, const void* priv, void* pub) {
    int32_t value = 0;
    int32_t rc = libtls_ready();
    return rc ? rc : libtls_answer(libtls_ec_public(curve, priv, pub, &value), value);
}

int32_t wasmos_crypto_ecdh(uint32_t curve, const void* priv, const void* peer, void* shared) {
    int32_t value = 0;
    int32_t rc = libtls_ready();
    return rc ? rc : libtls_answer(libtls_ecdh(curve, priv, peer, shared, &value), value);
}

int32_t wasmos_crypto_ecdsa_sign(uint32_t hash, const void* priv, const void* msg, uint32_t msg_len,
                                 void* sig) {
    int32_t value = 0;
    int32_t rc = libtls_ready();
    return rc ? rc : libtls_answer(libtls_ecdsa_sign(hash, priv, msg, msg_len, sig, &value), value);
}

int32_t wasmos_crypto_ecdsa_verify(uint32_t hash, const void* pub, const void* msg,
                                   uint32_t msg_len, const void* sig) {
    int32_t value = 0;
    int32_t rc = libtls_ready();
    return rc ? rc
              : libtls_answer(libtls_ecdsa_verify(hash, pub, msg, msg_len, sig, &value), value);
}

int32_t wasmos_crypto_rsa_verify(uint32_t scheme, uint32_t hash, const void* key, uint32_t key_len,
                                 const void* msg, uint32_t msg_len, const void* sig,
                                 uint32_t sig_len) {
    int32_t value = 0;
    int32_t rc = libtls_ready();
    return rc ? rc
              : libtls_answer(libtls_rsa_verify(
                                  scheme, hash, key, key_len, msg, msg_len, sig, sig_len, &value),
                              value);
}

int32_t wasmos_crypto_ed25519_keypair(void* priv, void* pub) {
    if (priv == NULL || pub == NULL) {
        return WASMOS_ERR_CRYPTO_BAD_ARGS;
    }
    /* RFC 8032, 5.1.5: the private key is 32 random bytes. */
    int32_t rc = wasmos_crypto_random(priv, WASMOS_CRYPTO_ED25519_PRIVATE);
    if (rc == 0) {
        rc = wasmos_crypto_ed25519_public(priv, pub);
    }
    if (rc != 0) {
        for (uint32_t i = 0; i < WASMOS_CRYPTO_ED25519_PRIVATE; ++i) {
            ((volatile uint8_t*)priv)[i] = 0;
        }
    }
    return rc;
}

int32_t wasmos_crypto_ed25519_public(const void* priv, void* pub) {
    int32_t value = 0;
    int32_t rc = libtls_ready();
    return rc ? rc : libtls_answer(libtls_ed25519_public(priv, pub, &value), value);
}

int32_t wasmos_crypto_ed25519_sign(const void* priv, const void* msg, uint32_t msg_len, void* sig) {
    int32_t value = 0;
    int32_t rc = libtls_ready();
    return rc ? rc : libtls_answer(libtls_ed25519_sign(priv, msg, msg_len, sig, &value), value);
}

int32_t wasmos_crypto_ed25519_verify(const void* pub, const void* msg, uint32_t msg_len,
                                     const void* sig) {
    int32_t value = 0;
    int32_t rc = libtls_ready();
    return rc ? rc : libtls_answer(libtls_ed25519_verify(pub, msg, msg_len, sig, &value), value);
}
