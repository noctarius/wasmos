//! libtls_zig - a Zig main module that takes crypto from libtls.wlp, a
//! native-backed library, through the SDK's binding (wasmos/crypto.h;
//! docs/architecture/41-dynamic-libraries.md, "Native-Backed Libraries" and
//! "Consumers in Other Languages"). It is a fixed-layout main module: the
//! libraries are placed in its library region.
//!
//! It prints "libtls_zig: sha256 <rc> <first> <last> chacha <rc> <first>
//! <last> forged <rc>": SHA-256 of "abc" (FIPS 180-4, its digest's first and
//! last bytes), the ChaCha20-Poly1305 seal of "wasmos" under RFC 8439 2.8.2's
//! key, nonce and AAD (the first ciphertext byte and the last tag byte), and
//! the open of that seal with its last tag byte flipped, which fails; then
//! "hmac <rc> verify <rc> <rc>": HMAC-SHA-256 of "abc" under the key "abc",
//! its verification (0), and that of the tag with its first byte flipped
//! (AUTH); then "ed25519 <rc> <first> <rc> <first> <last> verify <rc> <rc>":
//! Ed25519 under RFC 8032 7.1's TEST 3, the public key of its private key (the
//! first byte), the signature of its message 0xaf 0x82 (the first and last
//! bytes), its verification (0), and that of the signature with its first byte
//! flipped (SIGNATURE).
//!
//! Then it opens a TLS session without a peer (wasmos/tls.h) and prints
//! "libtls_zig: tls untrusted <rc> trust <n> bad <rc> open <id> version <v>
//! free <rc> <rc>": a session before any trust anchor is loaded (NO_TRUST),
//! the anchors an embedded certificate added (1), a session for an empty host
//! (the crypto domain's BAD_ARGS), the first session's id (0x10001), its
//! version before a handshake (0), and freeing it twice (0, then
//! BAD_SESSION).
const wasmos = @import("wasmos.zig");
const tls = @import("libtls.zig");

/// RFC 8439, 2.8.2: the key is 0x80..0x9f.
const nonce = [12]u8{ 0x07, 0, 0, 0, 0x40, 0x41, 0x42, 0x43, 0x44, 0x45, 0x46, 0x47 };
const aad = [12]u8{ 0x50, 0x51, 0x52, 0x53, 0xc0, 0xc1, 0xc2, 0xc3, 0xc4, 0xc5, 0xc6, 0xc7 };
/// RFC 8032, 7.1, TEST 3: the private key and the message.
const ed_priv = [32]u8{
    0xc5, 0xaa, 0x8d, 0xf4, 0x3f, 0x9f, 0x83, 0x7b, 0xed, 0xb7, 0x44, 0x2f, 0x31, 0xdc, 0xb7, 0xb1,
    0x66, 0xd3, 0x85, 0x35, 0x07, 0x6f, 0x09, 0x4b, 0x85, 0xce, 0x3a, 0x2e, 0x0b, 0x44, 0x58, 0xf7,
};
const ed_msg = [2]u8{ 0xaf, 0x82 };

/// A trust anchor for the probe: ISRG Root X2, from the system bundle.
const trust_anchor =
    "-----BEGIN CERTIFICATE-----\n" ++
    "MIICGzCCAaGgAwIBAgIQQdKd0XLq7qeAwSxs6S+HUjAKBggqhkjOPQQDAzBPMQswCQYDVQQGEwJV\n" ++
    "UzEpMCcGA1UEChMgSW50ZXJuZXQgU2VjdXJpdHkgUmVzZWFyY2ggR3JvdXAxFTATBgNVBAMTDElT\n" ++
    "UkcgUm9vdCBYMjAeFw0yMDA5MDQwMDAwMDBaFw00MDA5MTcxNjAwMDBaME8xCzAJBgNVBAYTAlVT\n" ++
    "MSkwJwYDVQQKEyBJbnRlcm5ldCBTZWN1cml0eSBSZXNlYXJjaCBHcm91cDEVMBMGA1UEAxMMSVNS\n" ++
    "RyBSb290IFgyMHYwEAYHKoZIzj0CAQYFK4EEACIDYgAEzZvVn4CDCuwJSvMWSj5cz3es3mcFDR0H\n" ++
    "ttwW+1qLFNvicWDEukWVEYmO6gbf9yoWHKS5xcUy4APgHoIYOIvXRdgKam7mAHf7AlF9ItgKbppb\n" ++
    "d9/w+kHsOdx1ymgHDB/qo0IwQDAOBgNVHQ8BAf8EBAMCAQYwDwYDVR0TAQH/BAUwAwEB/zAdBgNV\n" ++
    "HQ4EFgQUfEKWrt5LSDv6kviejM9ti6lyN5UwCgYIKoZIzj0EAwMDaAAwZQIwe3lORlCEwkSHRhtF\n" ++
    "cP9Ymd70/aTSVaYgLXTWNLxBo1BfASdWtL4ndQavEi51mI38AjEAi/V3bNTIZargCyzuFJ0nN6T5\n" ++
    "U6VR5CmD1/iQMVtCnwr1/q4AaOeMSQ+2b1tbFfLn\n" ++
    "-----END CERTIFICATE-----\n";

pub fn main() u8 {
    var digest: [32]u8 = @splat(0);
    const hash_rc = tls.wasmos_crypto_hash(tls.sha256, "abc", 3, &digest, digest.len);
    var key: [32]u8 = undefined;
    for (&key, 0..) |*b, i| b.* = 0x80 + @as(u8, @intCast(i));
    var sealed: [6 + 16]u8 = @splat(0);
    var opened: [6]u8 = @splat(0);
    const seal_rc = tls.wasmos_crypto_aead_seal(tls.chacha20_poly1305, &key, &nonce, &aad, aad.len, "wasmos", 6, &sealed);
    const first = sealed[0];
    const last = sealed[21];
    sealed[21] ^= 1;
    const open_rc = tls.wasmos_crypto_aead_open(tls.chacha20_poly1305, &key, &nonce, &aad, aad.len, &sealed, sealed.len, &opened);
    var tag: [32]u8 = @splat(0);
    const hmac_rc = tls.wasmos_crypto_hmac(tls.sha256, "abc", 3, "abc", 3, &tag, tag.len);
    const good_rc = tls.wasmos_crypto_hmac_verify(tls.sha256, "abc", 3, "abc", 3, &tag, tag.len);
    tag[0] ^= 1;
    const bad_rc = tls.wasmos_crypto_hmac_verify(tls.sha256, "abc", 3, "abc", 3, &tag, tag.len);
    var ed_pub: [32]u8 = @splat(0);
    var ed_sig: [64]u8 = @splat(0);
    const ed_pub_rc = tls.wasmos_crypto_ed25519_public(&ed_priv, &ed_pub);
    const ed_sign_rc = tls.wasmos_crypto_ed25519_sign(&ed_priv, &ed_msg, ed_msg.len, &ed_sig);
    const ed_first = ed_sig[0];
    const ed_last = ed_sig[63];
    const ed_good_rc = tls.wasmos_crypto_ed25519_verify(&ed_pub, &ed_msg, ed_msg.len, &ed_sig);
    ed_sig[0] ^= 1;
    const ed_bad_rc = tls.wasmos_crypto_ed25519_verify(&ed_pub, &ed_msg, ed_msg.len, &ed_sig);
    _ = wasmos.stdlib.println("libtls_zig: sha256 {d} {d} {d} chacha {d} {d} {d} forged {d} hmac {d} verify {d} {d} ed25519 {d} {d} {d} {d} {d} verify {d} {d}", .{
        hash_rc,   digest[0], digest[31], seal_rc,  first,   last,       open_rc,   hmac_rc, good_rc, bad_rc,
        ed_pub_rc, ed_pub[0], ed_sign_rc, ed_first, ed_last, ed_good_rc, ed_bad_rc,
    }) catch {};
    const untrusted = tls.wasmos_tls_client("example.com");
    const trust = tls.wasmos_tls_trust_pem(trust_anchor.ptr, @intCast(trust_anchor.len));
    const bad = tls.wasmos_tls_client("");
    const open = tls.wasmos_tls_client("example.com");
    const version = tls.wasmos_tls_version(open);
    const freed = tls.wasmos_tls_free(open);
    const again = tls.wasmos_tls_free(open);
    _ = wasmos.stdlib.println("libtls_zig: tls untrusted {d} trust {d} bad {d} open {d} version {d} free {d} {d}", .{
        untrusted, trust, bad, open, version, freed, again,
    }) catch {};
    return 0;
}
