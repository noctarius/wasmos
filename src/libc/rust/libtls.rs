//! The crypto API (wasmos/crypto.h) and the TLS client (wasmos/tls.h) of
//! libtls.wlp for a Rust fixed-layout
//! main module that names libtls.wlp in its manifest's [libraries] needed
//! (docs/architecture/41-dynamic-libraries.md, "Consumers in Other
//! Languages"). The functions are `env` imports the link set binds to the
//! library; wasmos/crypto.h documents each. Every i32 result is a byte count
//! (>= 0) or a negative packed code (WASMOS_ERR_CRYPTO_* in wasmos_status.rs).

/// Hash algorithms (FIPS 180-4, FIPS 202).
pub const SHA256: u32 = 1;
pub const SHA384: u32 = 2;
pub const SHA512: u32 = 3;
pub const SHA3_256: u32 = 4;
pub const SHA3_384: u32 = 5;
pub const SHA3_512: u32 = 6;
/// The longest digest, in bytes.
pub const MAX_DIGEST: u32 = 64;

/// AEAD algorithms; each takes a 12-byte nonce and appends a 16-byte tag.
pub const AES_128_GCM: u32 = 1;
pub const AES_256_GCM: u32 = 2;
pub const CHACHA20_POLY1305: u32 = 3;
pub const AEAD_NONCE: u32 = 12;
pub const AEAD_TAG: u32 = 16;

/// Elliptic curves and their key, point and secret sizes, in bytes.
pub const X25519: u32 = 1;
pub const P256: u32 = 2;
pub const EC_PRIVATE: u32 = 32;
pub const X25519_PUBLIC: u32 = 32;
pub const P256_PUBLIC: u32 = 65;
pub const ECDH_SHARED: u32 = 32;
pub const ECDSA_SIG: u32 = 64;

/// Ed25519 (RFC 8032) key and signature sizes, in bytes.
pub const ED25519_PRIVATE: u32 = 32;
pub const ED25519_PUBLIC: u32 = 32;
pub const ED25519_SIG: u32 = 64;

/// RSA signature schemes (RFC 8017).
pub const RSA_PKCS1_V15: u32 = 1;
pub const RSA_PSS: u32 = 2;
pub const RSA_PSS_STRICT: u32 = 3;

unsafe extern "C" {
    pub fn wasmos_crypto_random(out: *mut u8, len: u32) -> i32;
    pub fn wasmos_crypto_hash(
        alg: u32,
        input: *const u8,
        in_len: u32,
        out: *mut u8,
        out_cap: u32,
    ) -> i32;
    pub fn wasmos_crypto_hmac(
        alg: u32,
        key: *const u8,
        key_len: u32,
        input: *const u8,
        in_len: u32,
        out: *mut u8,
        out_cap: u32,
    ) -> i32;
    pub fn wasmos_crypto_hmac_verify(
        alg: u32,
        key: *const u8,
        key_len: u32,
        input: *const u8,
        in_len: u32,
        tag: *const u8,
        tag_len: u32,
    ) -> i32;
    pub fn wasmos_crypto_hkdf_extract(
        alg: u32,
        salt: *const u8,
        salt_len: u32,
        ikm: *const u8,
        ikm_len: u32,
        prk: *mut u8,
        prk_cap: u32,
    ) -> i32;
    pub fn wasmos_crypto_hkdf_expand(
        alg: u32,
        prk: *const u8,
        prk_len: u32,
        info: *const u8,
        info_len: u32,
        out: *mut u8,
        out_len: u32,
    ) -> i32;
    pub fn wasmos_crypto_hkdf(
        alg: u32,
        salt: *const u8,
        salt_len: u32,
        ikm: *const u8,
        ikm_len: u32,
        info: *const u8,
        info_len: u32,
        out: *mut u8,
        out_len: u32,
    ) -> i32;
    pub fn wasmos_crypto_aead_seal(
        alg: u32,
        key: *const u8,
        nonce: *const u8,
        aad: *const u8,
        aad_len: u32,
        input: *const u8,
        in_len: u32,
        out: *mut u8,
    ) -> i32;
    pub fn wasmos_crypto_aead_open(
        alg: u32,
        key: *const u8,
        nonce: *const u8,
        aad: *const u8,
        aad_len: u32,
        input: *const u8,
        in_len: u32,
        out: *mut u8,
    ) -> i32;
    pub fn wasmos_crypto_ec_keypair(curve: u32, private: *mut u8, public: *mut u8) -> i32;
    pub fn wasmos_crypto_ec_public(curve: u32, private: *const u8, public: *mut u8) -> i32;
    pub fn wasmos_crypto_ecdh(
        curve: u32,
        private: *const u8,
        peer: *const u8,
        shared: *mut u8,
    ) -> i32;
    pub fn wasmos_crypto_ecdsa_sign(
        hash: u32,
        private: *const u8,
        msg: *const u8,
        msg_len: u32,
        sig: *mut u8,
    ) -> i32;
    pub fn wasmos_crypto_ecdsa_verify(
        hash: u32,
        public: *const u8,
        msg: *const u8,
        msg_len: u32,
        sig: *const u8,
    ) -> i32;
    pub fn wasmos_crypto_ed25519_keypair(private: *mut u8, public: *mut u8) -> i32;
    pub fn wasmos_crypto_ed25519_public(private: *const u8, public: *mut u8) -> i32;
    pub fn wasmos_crypto_ed25519_sign(
        private: *const u8,
        msg: *const u8,
        msg_len: u32,
        sig: *mut u8,
    ) -> i32;
    pub fn wasmos_crypto_ed25519_verify(
        public: *const u8,
        msg: *const u8,
        msg_len: u32,
        sig: *const u8,
    ) -> i32;
    pub fn wasmos_crypto_rsa_verify(
        scheme: u32,
        hash: u32,
        key: *const u8,
        key_len: u32,
        msg: *const u8,
        msg_len: u32,
        sig: *const u8,
        sig_len: u32,
    ) -> i32;
}

/// The TLS client of libtls.wlp (wasmos/tls.h, which documents each
/// function): sessions are positive i32 ids, driven by feeding received
/// ciphertext in and draining ciphertext to send out. A host is a
/// NUL-terminated byte string. WANT_READ and WANT_WRITE are
/// WASMOS_ERR_TLS_WANT_READ and WASMOS_ERR_TLS_WANT_WRITE in
/// wasmos_status.rs. The system trust store, the keyring's CA roots, is
/// loaded by IPC futures on a C event loop (wasmos_tls_trust_system_async),
/// which this binding does not reach: a caller here reads the bundle itself and passes it to
/// wasmos_tls_trust_pem (#1045).
///
/// Each direction's ciphertext buffer of a session, in bytes.
pub const TLS_BUFFER: u32 = 18432;
/// The longest host name a session takes, in bytes.
pub const TLS_HOST_MAX: u32 = 255;
/// Protocol versions, as wasmos_tls_version reports them.
pub const TLS_VERSION_1_2: i32 = 0x0303;
pub const TLS_VERSION_1_3: i32 = 0x0304;

unsafe extern "C" {
    pub fn wasmos_tls_trust_pem(pem: *const u8, len: u32) -> i32;
    pub fn wasmos_tls_client(host: *const u8) -> i32;
    pub fn wasmos_tls_free(tls: i32) -> i32;
    pub fn wasmos_tls_feed(tls: i32, input: *const u8, len: u32) -> i32;
    pub fn wasmos_tls_drain(tls: i32, out: *mut u8, cap: u32) -> i32;
    pub fn wasmos_tls_pending(tls: i32) -> i32;
    pub fn wasmos_tls_handshake(tls: i32) -> i32;
    pub fn wasmos_tls_read(tls: i32, out: *mut u8, cap: u32) -> i32;
    pub fn wasmos_tls_write(tls: i32, input: *const u8, len: u32) -> i32;
    pub fn wasmos_tls_close_notify(tls: i32) -> i32;
    pub fn wasmos_tls_version(tls: i32) -> i32;
    pub fn wasmos_tls_ciphersuite(tls: i32) -> i32;
}
