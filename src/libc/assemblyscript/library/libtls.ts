// libtls.ts - the crypto API (wasmos/crypto.h) and the TLS client
// (wasmos/tls.h) of libtls.wlp for an
// AssemblyScript fixed-layout main module that names libtls.wlp in its
// manifest's [libraries] needed (docs/architecture/41-dynamic-libraries.md,
// "Consumers in Other Languages"). wasmos-asc stages it only for such a
// module, which imports it as "./libtls". Each function is an `env` import the
// link set binds to the library; wasmos/crypto.h documents each. Pointers are
// linear-memory addresses. Every i32 result is a byte count (>= 0) or a
// negative packed code (WASMOS_ERR_CRYPTO_* in wasmos_status.ts).

// Hash algorithms (FIPS 180-4, FIPS 202) and the longest digest, in bytes.
export const CRYPTO_SHA256: u32 = 1;
export const CRYPTO_SHA384: u32 = 2;
export const CRYPTO_SHA512: u32 = 3;
export const CRYPTO_SHA3_256: u32 = 4;
export const CRYPTO_SHA3_384: u32 = 5;
export const CRYPTO_SHA3_512: u32 = 6;
export const CRYPTO_MAX_DIGEST: u32 = 64;

// AEAD algorithms; each takes a 12-byte nonce and appends a 16-byte tag.
export const CRYPTO_AES_128_GCM: u32 = 1;
export const CRYPTO_AES_256_GCM: u32 = 2;
export const CRYPTO_CHACHA20_POLY1305: u32 = 3;
export const CRYPTO_AEAD_NONCE: u32 = 12;
export const CRYPTO_AEAD_TAG: u32 = 16;

// Elliptic curves and their key, point and secret sizes, in bytes.
export const CRYPTO_X25519: u32 = 1;
export const CRYPTO_P256: u32 = 2;
export const CRYPTO_EC_PRIVATE: u32 = 32;
export const CRYPTO_X25519_PUBLIC: u32 = 32;
export const CRYPTO_P256_PUBLIC: u32 = 65;
export const CRYPTO_ECDH_SHARED: u32 = 32;
export const CRYPTO_ECDSA_SIG: u32 = 64;

// Ed25519 (RFC 8032) key and signature sizes, in bytes.
export const CRYPTO_ED25519_PRIVATE: u32 = 32;
export const CRYPTO_ED25519_PUBLIC: u32 = 32;
export const CRYPTO_ED25519_SIG: u32 = 64;

// RSA signature schemes (RFC 8017).
export const CRYPTO_RSA_PKCS1_V15: u32 = 1;
export const CRYPTO_RSA_PSS: u32 = 2;
export const CRYPTO_RSA_PSS_STRICT: u32 = 3;


@external("env", "wasmos_crypto_random")
export declare function cryptoRandom(out: usize, len: u32): i32;


@external("env", "wasmos_crypto_hash")
export declare function cryptoHash(
    alg: u32,
    input: usize,
    inLen: u32,
    out: usize,
    outCap: u32,
): i32;


@external("env", "wasmos_crypto_hmac")
export declare function cryptoHmac(
    alg: u32,
    key: usize,
    keyLen: u32,
    input: usize,
    inLen: u32,
    out: usize,
    outCap: u32,
): i32;


@external("env", "wasmos_crypto_hmac_verify")
export declare function cryptoHmacVerify(
    alg: u32,
    key: usize,
    keyLen: u32,
    input: usize,
    inLen: u32,
    tag: usize,
    tagLen: u32,
): i32;


@external("env", "wasmos_crypto_hkdf_extract")
export declare function cryptoHkdfExtract(
    alg: u32,
    salt: usize,
    saltLen: u32,
    ikm: usize,
    ikmLen: u32,
    prk: usize,
    prkCap: u32,
): i32;


@external("env", "wasmos_crypto_hkdf_expand")
export declare function cryptoHkdfExpand(
    alg: u32,
    prk: usize,
    prkLen: u32,
    info: usize,
    infoLen: u32,
    out: usize,
    outLen: u32,
): i32;


@external("env", "wasmos_crypto_hkdf")
export declare function cryptoHkdf(
    alg: u32,
    salt: usize,
    saltLen: u32,
    ikm: usize,
    ikmLen: u32,
    info: usize,
    infoLen: u32,
    out: usize,
    outLen: u32,
): i32;


@external("env", "wasmos_crypto_aead_seal")
export declare function cryptoAeadSeal(
    alg: u32,
    key: usize,
    nonce: usize,
    aad: usize,
    aadLen: u32,
    input: usize,
    inLen: u32,
    out: usize,
): i32;


@external("env", "wasmos_crypto_aead_open")
export declare function cryptoAeadOpen(
    alg: u32,
    key: usize,
    nonce: usize,
    aad: usize,
    aadLen: u32,
    input: usize,
    inLen: u32,
    out: usize,
): i32;


@external("env", "wasmos_crypto_ec_keypair")
export declare function cryptoEcKeypair(curve: u32, priv: usize, pub: usize): i32;


@external("env", "wasmos_crypto_ec_public")
export declare function cryptoEcPublic(curve: u32, priv: usize, pub: usize): i32;


@external("env", "wasmos_crypto_ecdh")
export declare function cryptoEcdh(curve: u32, priv: usize, peer: usize, shared: usize): i32;


@external("env", "wasmos_crypto_ecdsa_sign")
export declare function cryptoEcdsaSign(
    hash: u32,
    priv: usize,
    msg: usize,
    msgLen: u32,
    sig: usize,
): i32;


@external("env", "wasmos_crypto_ecdsa_verify")
export declare function cryptoEcdsaVerify(
    hash: u32,
    pub: usize,
    msg: usize,
    msgLen: u32,
    sig: usize,
): i32;


@external("env", "wasmos_crypto_ed25519_keypair")
export declare function cryptoEd25519Keypair(priv: usize, pub: usize): i32;


@external("env", "wasmos_crypto_ed25519_public")
export declare function cryptoEd25519Public(priv: usize, pub: usize): i32;


@external("env", "wasmos_crypto_ed25519_sign")
export declare function cryptoEd25519Sign(priv: usize, msg: usize, msgLen: u32, sig: usize): i32;


@external("env", "wasmos_crypto_ed25519_verify")
export declare function cryptoEd25519Verify(pub: usize, msg: usize, msgLen: u32, sig: usize): i32;


@external("env", "wasmos_crypto_rsa_verify")
export declare function cryptoRsaVerify(
    scheme: u32,
    hash: u32,
    key: usize,
    keyLen: u32,
    msg: usize,
    msgLen: u32,
    sig: usize,
    sigLen: u32,
): i32;

// The TLS client of libtls.wlp (wasmos/tls.h, which documents each
// function): sessions are positive i32 ids, driven by feeding received
// ciphertext in and draining ciphertext to send out. A host is the address of
// NUL-terminated bytes (String.UTF8.encode(host, true)). WANT_READ and
// WANT_WRITE are WASMOS_ERR_TLS_WANT_READ and WASMOS_ERR_TLS_WANT_WRITE in
// wasmos_status.ts. The system trust store, the keyring's CA roots, is
// loaded by IPC futures on a C event loop (wasmos_tls_trust_system_async),
// which this binding does not reach: a caller here reads the bundle itself and passes it to
// tlsTrustPem (#1045).

// Each direction's ciphertext buffer of a session, and the longest host name
// a session takes, in bytes.
export const TLS_BUFFER: u32 = 18432;
export const TLS_HOST_MAX: u32 = 255;
// Protocol versions, as wasmos_tls_version reports them.
export const TLS_VERSION_1_2: i32 = 0x0303;
export const TLS_VERSION_1_3: i32 = 0x0304;


@external("env", "wasmos_tls_trust_pem")
export declare function tlsTrustPem(pem: usize, len: u32): i32;


@external("env", "wasmos_tls_client")
export declare function tlsClient(host: usize): i32;


@external("env", "wasmos_tls_free")
export declare function tlsFree(tls: i32): i32;


@external("env", "wasmos_tls_feed")
export declare function tlsFeed(tls: i32, input: usize, len: u32): i32;


@external("env", "wasmos_tls_drain")
export declare function tlsDrain(tls: i32, out: usize, cap: u32): i32;


@external("env", "wasmos_tls_pending")
export declare function tlsPending(tls: i32): i32;


@external("env", "wasmos_tls_handshake")
export declare function tlsHandshake(tls: i32): i32;


@external("env", "wasmos_tls_read")
export declare function tlsRead(tls: i32, out: usize, cap: u32): i32;


@external("env", "wasmos_tls_write")
export declare function tlsWrite(tls: i32, input: usize, len: u32): i32;


@external("env", "wasmos_tls_close_notify")
export declare function tlsCloseNotify(tls: i32): i32;


@external("env", "wasmos_tls_version")
export declare function tlsVersion(tls: i32): i32;


@external("env", "wasmos_tls_ciphersuite")
export declare function tlsCiphersuite(tls: i32): i32;
