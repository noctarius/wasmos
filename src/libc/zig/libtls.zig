//! libtls.zig - the crypto API (wasmos/crypto.h) and the TLS client
//! (wasmos/tls.h) of libtls.wlp for a Zig
//! fixed-layout main module that names libtls.wlp in its manifest's
//! [libraries] needed (docs/architecture/41-dynamic-libraries.md, "Consumers
//! in Other Languages"). The functions are `env` imports the link set binds to
//! the library; wasmos/crypto.h documents each. Every i32 result is a byte
//! count (>= 0) or a negative packed code (WASMOS_ERR_CRYPTO_* in
//! wasmos_status.zig).
//!
//! A buffer the C API lets be empty -- every input with a length, and the
//! output of aead_open and random -- is an optional pointer, null only with
//! a zero length; a buffer of fixed or nonzero size is a plain pointer.

/// Hash algorithms (FIPS 180-4, FIPS 202) and the longest digest, in bytes.
pub const sha256: u32 = 1;
pub const sha384: u32 = 2;
pub const sha512: u32 = 3;
pub const sha3_256: u32 = 4;
pub const sha3_384: u32 = 5;
pub const sha3_512: u32 = 6;
pub const max_digest: u32 = 64;

/// AEAD algorithms; each takes a 12-byte nonce and appends a 16-byte tag.
pub const aes_128_gcm: u32 = 1;
pub const aes_256_gcm: u32 = 2;
pub const chacha20_poly1305: u32 = 3;
pub const aead_nonce: u32 = 12;
pub const aead_tag: u32 = 16;

/// Elliptic curves and their key, point and secret sizes, in bytes.
pub const x25519: u32 = 1;
pub const p256: u32 = 2;
pub const ec_private: u32 = 32;
pub const x25519_public: u32 = 32;
pub const p256_public: u32 = 65;
pub const ecdh_shared: u32 = 32;
pub const ecdsa_sig: u32 = 64;

/// Ed25519 (RFC 8032) key and signature sizes, in bytes.
pub const ed25519_private: u32 = 32;
pub const ed25519_public: u32 = 32;
pub const ed25519_sig: u32 = 64;

/// RSA signature schemes (RFC 8017).
pub const rsa_pkcs1_v15: u32 = 1;
pub const rsa_pss: u32 = 2;
pub const rsa_pss_strict: u32 = 3;

pub extern fn wasmos_crypto_random(out: ?[*]u8, len: u32) callconv(.c) i32;
pub extern fn wasmos_crypto_hash(alg: u32, in: ?[*]const u8, in_len: u32, out: [*]u8, out_cap: u32) callconv(.c) i32;
pub extern fn wasmos_crypto_hmac(alg: u32, key: ?[*]const u8, key_len: u32, in: ?[*]const u8, in_len: u32, out: [*]u8, out_cap: u32) callconv(.c) i32;
pub extern fn wasmos_crypto_hmac_verify(alg: u32, key: ?[*]const u8, key_len: u32, in: ?[*]const u8, in_len: u32, tag: [*]const u8, tag_len: u32) callconv(.c) i32;
pub extern fn wasmos_crypto_hkdf_extract(alg: u32, salt: ?[*]const u8, salt_len: u32, ikm: ?[*]const u8, ikm_len: u32, prk: [*]u8, prk_cap: u32) callconv(.c) i32;
pub extern fn wasmos_crypto_hkdf_expand(alg: u32, prk: [*]const u8, prk_len: u32, info: ?[*]const u8, info_len: u32, out: [*]u8, out_len: u32) callconv(.c) i32;
pub extern fn wasmos_crypto_hkdf(alg: u32, salt: ?[*]const u8, salt_len: u32, ikm: ?[*]const u8, ikm_len: u32, info: ?[*]const u8, info_len: u32, out: [*]u8, out_len: u32) callconv(.c) i32;
pub extern fn wasmos_crypto_aead_seal(alg: u32, key: [*]const u8, nonce: [*]const u8, aad: ?[*]const u8, aad_len: u32, in: ?[*]const u8, in_len: u32, out: [*]u8) callconv(.c) i32;
pub extern fn wasmos_crypto_aead_open(alg: u32, key: [*]const u8, nonce: [*]const u8, aad: ?[*]const u8, aad_len: u32, in: [*]const u8, in_len: u32, out: ?[*]u8) callconv(.c) i32;
pub extern fn wasmos_crypto_ec_keypair(curve: u32, priv: [*]u8, pub_key: [*]u8) callconv(.c) i32;
pub extern fn wasmos_crypto_ec_public(curve: u32, priv: [*]const u8, pub_key: [*]u8) callconv(.c) i32;
pub extern fn wasmos_crypto_ecdh(curve: u32, priv: [*]const u8, peer: [*]const u8, shared: [*]u8) callconv(.c) i32;
pub extern fn wasmos_crypto_ecdsa_sign(hash: u32, priv: [*]const u8, msg: ?[*]const u8, msg_len: u32, sig: [*]u8) callconv(.c) i32;
pub extern fn wasmos_crypto_ecdsa_verify(hash: u32, pub_key: [*]const u8, msg: ?[*]const u8, msg_len: u32, sig: [*]const u8) callconv(.c) i32;
pub extern fn wasmos_crypto_ed25519_keypair(priv: [*]u8, pub_key: [*]u8) callconv(.c) i32;
pub extern fn wasmos_crypto_ed25519_public(priv: [*]const u8, pub_key: [*]u8) callconv(.c) i32;
pub extern fn wasmos_crypto_ed25519_sign(priv: [*]const u8, msg: ?[*]const u8, msg_len: u32, sig: [*]u8) callconv(.c) i32;
pub extern fn wasmos_crypto_ed25519_verify(pub_key: [*]const u8, msg: ?[*]const u8, msg_len: u32, sig: [*]const u8) callconv(.c) i32;
pub extern fn wasmos_crypto_rsa_verify(scheme: u32, hash: u32, key: [*]const u8, key_len: u32, msg: ?[*]const u8, msg_len: u32, sig: [*]const u8, sig_len: u32) callconv(.c) i32;

// The TLS client of libtls.wlp (wasmos/tls.h, which documents each
// function): sessions are positive i32 ids, driven by feeding received
// ciphertext in and draining ciphertext to send out. WANT_READ and
// WANT_WRITE are WASMOS_ERR_TLS_WANT_READ and WASMOS_ERR_TLS_WANT_WRITE in
// wasmos_status.zig. The system trust store, the keyring's CA roots, is
// loaded by IPC futures on a C event loop (wasmos_tls_trust_system_async),
// which this binding does not reach: a caller here reads the bundle itself and passes it to
// wasmos_tls_trust_pem (#1045).

/// Each direction's ciphertext buffer of a session, and the longest host
/// name a session takes, in bytes.
pub const tls_buffer: u32 = 18432;
pub const tls_host_max: u32 = 255;
/// Protocol versions, as wasmos_tls_version reports them.
pub const tls_version_1_2: i32 = 0x0303;
pub const tls_version_1_3: i32 = 0x0304;

pub extern fn wasmos_tls_trust_pem(pem: [*]const u8, len: u32) callconv(.c) i32;
pub extern fn wasmos_tls_client(host: [*:0]const u8) callconv(.c) i32;
pub extern fn wasmos_tls_free(tls: i32) callconv(.c) i32;
pub extern fn wasmos_tls_feed(tls: i32, in: ?[*]const u8, len: u32) callconv(.c) i32;
pub extern fn wasmos_tls_drain(tls: i32, out: ?[*]u8, cap: u32) callconv(.c) i32;
pub extern fn wasmos_tls_pending(tls: i32) callconv(.c) i32;
pub extern fn wasmos_tls_handshake(tls: i32) callconv(.c) i32;
pub extern fn wasmos_tls_read(tls: i32, out: [*]u8, cap: u32) callconv(.c) i32;
pub extern fn wasmos_tls_write(tls: i32, in: ?[*]const u8, len: u32) callconv(.c) i32;
pub extern fn wasmos_tls_close_notify(tls: i32) callconv(.c) i32;
pub extern fn wasmos_tls_version(tls: i32) callconv(.c) i32;
pub extern fn wasmos_tls_ciphersuite(tls: i32) callconv(.c) i32;
