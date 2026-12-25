#ifndef WASMOS_CRYPTO_H
#define WASMOS_CRYPTO_H

/* crypto.h - the crypto API of libtls.wlp: hashes, HMAC, HKDF, AEAD, ECDH,
 * ECDSA, Ed25519, RSA verification, and random bytes from the kernel's
 * entropy.
 *
 * libtls.wlp is a native-backed library (docs/architecture/
 * 41-dynamic-libraries.md, "Native-Backed Libraries"): its wasm facade calls
 * mbedTLS 3.6, through the PSA Crypto API, and Monocypher 4.0.3, for
 * Ed25519, compiled as native code of the same package. Native code keeps
 * constant-time code constant-time, which a JIT does not promise.
 *
 * A -pie C module links it as libtls.wlp, a fixed-layout main module in
 * another language names libtls.wlp in its manifest's [libraries] needed and
 * declares these functions as `env` imports (the bindings in the SDK's
 * share/wasmos).
 *
 * Keys are bytes in buffers the caller owns, never handles: each call imports
 * them for its own use and forgets them before it returns. A function that
 * produces bytes returns their count (>= 0) or a negative packed code: the
 * WASMOS_ERR_CRYPTO_* codes (abi/errors.yaml, domain crypto), or a
 * WASMOS_ERR_NLIB_* code when the bridge to the native code fails. A NULL
 * buffer is only an empty one: with a nonzero length it is
 * WASMOS_ERR_CRYPTO_BAD_ARGS. Buffers of fixed size, named below, must hold
 * that many bytes.
 *
 * Key generation, and every elliptic-curve operation with a private key
 * (ec_public, ecdh, ecdsa_sign: mbedTLS blinds the scalar multiplication with
 * random values), draws on the kernel's entropy. Where the CPU has no
 * random-number instruction (an aarch64 host CPU under HVF may lack one)
 * these return WASMOS_ERR_CRYPTO_NO_ENTROPY; hashes, HMAC, HKDF, AEAD,
 * signature verification, and Ed25519 other than key generation need none. */

#include <stdint.h>

/* Hash algorithms (FIPS 180-4, FIPS 202), for hash, HMAC and HKDF; the SHA-2
 * ones also for ECDSA and RSA. */
#define WASMOS_CRYPTO_SHA256 1u
#define WASMOS_CRYPTO_SHA384 2u
#define WASMOS_CRYPTO_SHA512 3u
#define WASMOS_CRYPTO_SHA3_256 4u
#define WASMOS_CRYPTO_SHA3_384 5u
#define WASMOS_CRYPTO_SHA3_512 6u
/* The longest digest of any of them, in bytes. */
#define WASMOS_CRYPTO_MAX_DIGEST 64u

/* AEAD algorithms: AES-GCM (NIST SP 800-38D) with a 16- or 32-byte key and
 * ChaCha20-Poly1305 (RFC 8439) with a 32-byte key. Each takes a 12-byte
 * nonce and appends a 16-byte tag. */
#define WASMOS_CRYPTO_AES_128_GCM 1u
#define WASMOS_CRYPTO_AES_256_GCM 2u
#define WASMOS_CRYPTO_CHACHA20_POLY1305 3u
#define WASMOS_CRYPTO_AEAD_NONCE 12u
#define WASMOS_CRYPTO_AEAD_TAG 16u

/* Elliptic curves: X25519 (RFC 7748) and P-256 (FIPS 186-4, secp256r1). A
 * private key is 32 bytes: an X25519 scalar, or a big-endian P-256 scalar. A
 * public key is 32 bytes for X25519 and a 65-byte uncompressed point (0x04,
 * x, y) for P-256. A shared secret is 32 bytes: X25519's u, or P-256's x. */
#define WASMOS_CRYPTO_X25519 1u
#define WASMOS_CRYPTO_P256 2u
#define WASMOS_CRYPTO_EC_PRIVATE 32u
#define WASMOS_CRYPTO_X25519_PUBLIC 32u
#define WASMOS_CRYPTO_P256_PUBLIC 65u
#define WASMOS_CRYPTO_ECDH_SHARED 32u
/* An ECDSA P-256 signature: r then s, 32 bytes each, big-endian. */
#define WASMOS_CRYPTO_ECDSA_SIG 64u

/* Ed25519 (RFC 8032, 5.1): a private key is the 32-byte seed RFC 8032 calls
 * the private key (5.1.5), a public key the 32-byte encoded point A, and a
 * signature R then S, 64 bytes. */
#define WASMOS_CRYPTO_ED25519_PRIVATE 32u
#define WASMOS_CRYPTO_ED25519_PUBLIC 32u
#define WASMOS_CRYPTO_ED25519_SIG 64u

/* RSA signature schemes (RFC 8017): RSASSA-PKCS1-v1_5; RSASSA-PSS with MGF1
 * over the message's hash and any salt length; and RSASSA-PSS whose salt is
 * exactly as long as the hash, as TLS 1.3 requires (RFC 8446, 4.2.3). */
#define WASMOS_CRYPTO_RSA_PKCS1_V15 1u
#define WASMOS_CRYPTO_RSA_PSS 2u
#define WASMOS_CRYPTO_RSA_PSS_STRICT 3u

#ifdef __cplusplus
extern "C" {
#endif

/* Fills `len` bytes at `out` from the kernel's entropy (random_get). Returns
 * 0, or WASMOS_ERR_CRYPTO_NO_ENTROPY when the CPU has no random-number
 * instruction. */
int32_t wasmos_crypto_random(void* out, uint32_t len);

/* Writes the digest of `in_len` bytes at `in` under hash `alg` to `out`.
 * Returns the digest's length, WASMOS_ERR_CRYPTO_BUFFER_TOO_SMALL when
 * `out_cap` is shorter. */
int32_t wasmos_crypto_hash(uint32_t alg, const void* in, uint32_t in_len, void* out,
                           uint32_t out_cap);

/* Writes HMAC (RFC 2104) of `in_len` bytes at `in` under hash `alg` and the
 * `key_len`-byte key, which may be empty or of any length (a key longer than
 * the hash's block is hashed first, RFC 2104, 2), to `out`. Returns the MAC's
 * length, the hash's. */
int32_t wasmos_crypto_hmac(uint32_t alg, const void* key, uint32_t key_len, const void* in,
                           uint32_t in_len, void* out, uint32_t out_cap);

/* Checks the `tag_len`-byte HMAC `tag` of the message under hash `alg` and the
 * key; the payload compares the tags in constant time (psa_mac_verify).
 * Returns 0, WASMOS_ERR_CRYPTO_AUTH when the
 * tag does not authenticate the message, or WASMOS_ERR_CRYPTO_BAD_ARGS when
 * `tag_len` is not the hash's length. */
int32_t wasmos_crypto_hmac_verify(uint32_t alg, const void* key, uint32_t key_len, const void* in,
                                  uint32_t in_len, const void* tag, uint32_t tag_len);

/* HKDF (RFC 5869) under hash `alg`. extract writes the pseudorandom key of
 * the input keying material and the salt, which may be empty, and returns its
 * length, the hash's. expand writes `out_len` bytes of output keying material
 * from that key, at least a hash long, and the info, which may be empty, and
 * returns 0; `out_len` is 1 to 255 hash lengths. wasmos_crypto_hkdf is the
 * two in one. */
int32_t wasmos_crypto_hkdf_extract(uint32_t alg, const void* salt, uint32_t salt_len,
                                   const void* ikm, uint32_t ikm_len, void* prk, uint32_t prk_cap);
int32_t wasmos_crypto_hkdf_expand(uint32_t alg, const void* prk, uint32_t prk_len, const void* info,
                                  uint32_t info_len, void* out, uint32_t out_len);
int32_t wasmos_crypto_hkdf(uint32_t alg, const void* salt, uint32_t salt_len, const void* ikm,
                           uint32_t ikm_len, const void* info, uint32_t info_len, void* out,
                           uint32_t out_len);

/* AEAD seal: encrypts `in_len` bytes at `in` under `key` and the nonce,
 * authenticating them and the `aad_len` bytes at `aad`, and writes the
 * ciphertext then the tag to `out`, which holds in_len +
 * WASMOS_CRYPTO_AEAD_TAG bytes. Returns that length. A nonce must never be
 * used twice under one key. */
int32_t wasmos_crypto_aead_seal(uint32_t alg, const void* key, const void* nonce, const void* aad,
                                uint32_t aad_len, const void* in, uint32_t in_len, void* out);

/* AEAD open: checks the tag at the end of the `in_len` bytes at `in` against
 * them and `aad`, and writes the plaintext, in_len - WASMOS_CRYPTO_AEAD_TAG
 * bytes, to `out`. Returns that length, or WASMOS_ERR_CRYPTO_AUTH -- with no
 * plaintext released -- when the tag does not authenticate them, or
 * WASMOS_ERR_CRYPTO_BAD_ARGS for an input shorter than the tag. */
int32_t wasmos_crypto_aead_open(uint32_t alg, const void* key, const void* nonce, const void* aad,
                                uint32_t aad_len, const void* in, uint32_t in_len, void* out);

/* Writes a new key pair of `curve`, drawn from the kernel's entropy: the
 * private key to `priv` and its public key to `pub`. Returns 0. */
int32_t wasmos_crypto_ec_keypair(uint32_t curve, void* priv, void* pub);

/* Writes the public key of private key `priv` of `curve` to `pub`. Returns 0,
 * or WASMOS_ERR_CRYPTO_BAD_KEY for a P-256 scalar out of range. */
int32_t wasmos_crypto_ec_public(uint32_t curve, const void* priv, void* pub);

/* Key agreement: writes the shared secret of private key `priv` and the
 * peer's public key `peer`, both of `curve`, to `shared`. Returns 0, or
 * WASMOS_ERR_CRYPTO_BAD_KEY for a peer key that is not a point of the curve
 * or an X25519 peer key of low order, whose shared secret is zero (RFC 7748,
 * 6.1; RFC 8446, 7.4.2). The secret is raw: derive keys from it
 * (wasmos_crypto_hkdf). */
int32_t wasmos_crypto_ecdh(uint32_t curve, const void* priv, const void* peer, void* shared);

/* ECDSA over P-256 with a deterministic nonce (RFC 6979): writes the
 * signature of the `msg_len` bytes at `msg`, hashed with SHA-2 `hash`, under
 * private key `priv` to `sig`. Returns 0. */
int32_t wasmos_crypto_ecdsa_sign(uint32_t hash, const void* priv, const void* msg, uint32_t msg_len,
                                 void* sig);

/* Verifies ECDSA P-256 signature `sig` of the message under public key `pub`.
 * Returns 0, WASMOS_ERR_CRYPTO_SIGNATURE when it does not verify, or
 * WASMOS_ERR_CRYPTO_BAD_KEY for a public key that is not a point of the
 * curve. */
int32_t wasmos_crypto_ecdsa_verify(uint32_t hash, const void* pub, const void* msg,
                                   uint32_t msg_len, const void* sig);

/* Writes a new Ed25519 key pair: a private key of random bytes from the
 * kernel's entropy to `priv` and its public key to `pub`. Returns 0, or
 * WASMOS_ERR_CRYPTO_NO_ENTROPY, with `priv` cleared, when there is no
 * entropy. */
int32_t wasmos_crypto_ed25519_keypair(void* priv, void* pub);

/* Writes the public key of Ed25519 private key `priv` to `pub` (RFC 8032,
 * 5.1.5). Returns 0; every 32 bytes are a private key. */
int32_t wasmos_crypto_ed25519_public(const void* priv, void* pub);

/* Ed25519 (pure, RFC 8032, 5.1.6): writes the signature of the `msg_len`
 * bytes at `msg` under private key `priv` to `sig`. Deterministic: the same
 * key and message always give the same signature. Returns 0. */
int32_t wasmos_crypto_ed25519_sign(const void* priv, const void* msg, uint32_t msg_len, void* sig);

/* Verifies Ed25519 signature `sig` of the message under public key `pub`
 * (RFC 8032, 5.1.7). Returns 0, or WASMOS_ERR_CRYPTO_SIGNATURE when it does
 * not verify, which includes an S not below the group order L (so a valid
 * signature cannot be altered into another) and a public key or R that does
 * not decode to a point of the curve: unlike ECDSA's BAD_KEY, RFC 8032 makes
 * an undecodable key an invalid signature. The check is RFC 8032's
 * cofactorless equation and accepts an A or R of small order, so a signer
 * who chooses a small-order key can make one signature verify for many
 * messages; a consumer that needs a signature bound to one key and message
 * (#833) refuses small-order public keys itself. */
int32_t wasmos_crypto_ed25519_verify(const void* pub, const void* msg, uint32_t msg_len,
                                     const void* sig);

/* Verifies the `sig_len`-byte RSA signature `sig` of the message, hashed with
 * SHA-2 `hash`, under scheme `scheme` and the `key_len`-byte public key `key`:
 * DER, a SubjectPublicKeyInfo (RFC 5280, 4.1) or a PKCS#1 RSAPublicKey
 * (RFC 8017, A.1.1), with a modulus of 2048 to 4096 bits. Returns 0, or:
 * - WASMOS_ERR_CRYPTO_SIGNATURE when the signature does not verify;
 * - WASMOS_ERR_CRYPTO_WEAK_KEY for a modulus under 2048 bits (NIST SP
 *   800-131A);
 * - WASMOS_ERR_CRYPTO_UNSUPPORTED for a valid key over 4096 bits;
 * - WASMOS_ERR_CRYPTO_BAD_KEY for a key that does not parse (also one over
 *   8192 bits, the parser's limit);
 * - WASMOS_ERR_CRYPTO_NO_MEMORY when the key context (or the key's PSA copy)
 *   cannot be allocated; an allocation failure inside the key's numbers
 *   reads as WASMOS_ERR_CRYPTO_BAD_KEY, because the parser reports it as
 *   an invalid key. */
int32_t wasmos_crypto_rsa_verify(uint32_t scheme, uint32_t hash, const void* key, uint32_t key_len,
                                 const void* msg, uint32_t msg_len, const void* sig,
                                 uint32_t sig_len);

#ifdef __cplusplus
}
#endif

#endif
