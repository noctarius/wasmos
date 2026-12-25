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
//! (AUTH).
const wasmos = @import("wasmos.zig");
const tls = @import("libtls.zig");

/// RFC 8439, 2.8.2: the key is 0x80..0x9f.
const nonce = [12]u8{ 0x07, 0, 0, 0, 0x40, 0x41, 0x42, 0x43, 0x44, 0x45, 0x46, 0x47 };
const aad = [12]u8{ 0x50, 0x51, 0x52, 0x53, 0xc0, 0xc1, 0xc2, 0xc3, 0xc4, 0xc5, 0xc6, 0xc7 };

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
    _ = wasmos.stdlib.println("libtls_zig: sha256 {d} {d} {d} chacha {d} {d} {d} forged {d} hmac {d} verify {d} {d}", .{
        hash_rc, digest[0], digest[31], seal_rc, first, last, open_rc, hmac_rc, good_rc, bad_rc,
    }) catch {};
    return 0;
}
