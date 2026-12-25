//! libtls_rust - a Rust main module that takes crypto from libtls.wlp, a
//! native-backed library, through the SDK's binding (wasmos/crypto.h;
//! docs/architecture/41-dynamic-libraries.md, "Native-Backed Libraries" and
//! "Consumers in Other Languages"). It is a fixed-layout main module: the
//! libraries are placed in its library region.
//!
//! It prints "libtls_rust: sha256 <rc> <first> <last> chacha <rc> <first>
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
//! flipped (SIGNATURE); then "timingsafe <eq> <eq> <cmp> <cmp>":
//! wasmos::timingsafe::eq of "abc" with itself (1) and with "abd" (0), and
//! timingsafe::cmp of the same pairs (0, -1), over libc's timingsafe_bcmp and
//! timingsafe_memcmp.
//!
//! Then it opens a TLS session without a peer (wasmos/tls.h) and prints
//! "libtls_rust: tls untrusted <rc> trust <n> bad <rc> open <id> version
//! <v> free <rc> <rc>": a session before any trust anchor is loaded
//! (NO_TRUST), the anchors an embedded certificate added (1), a session for an
//! empty host (the crypto domain's BAD_ARGS), the first session's id
//! (0x10001), its version before a handshake (0), and freeing it twice (0,
//! then BAD_SESSION).
#![no_std]
#![no_main]

use core::panic::PanicInfo;
mod wasmos;

use wasmos::libtls;

/// A trust anchor for the probe: ISRG Root X2, from the system bundle.
const TRUST_ANCHOR: &[u8] = b"\
    -----BEGIN CERTIFICATE-----\n\
    MIICGzCCAaGgAwIBAgIQQdKd0XLq7qeAwSxs6S+HUjAKBggqhkjOPQQDAzBPMQswCQYDVQQGEwJV\n\
    UzEpMCcGA1UEChMgSW50ZXJuZXQgU2VjdXJpdHkgUmVzZWFyY2ggR3JvdXAxFTATBgNVBAMTDElT\n\
    UkcgUm9vdCBYMjAeFw0yMDA5MDQwMDAwMDBaFw00MDA5MTcxNjAwMDBaME8xCzAJBgNVBAYTAlVT\n\
    MSkwJwYDVQQKEyBJbnRlcm5ldCBTZWN1cml0eSBSZXNlYXJjaCBHcm91cDEVMBMGA1UEAxMMSVNS\n\
    RyBSb290IFgyMHYwEAYHKoZIzj0CAQYFK4EEACIDYgAEzZvVn4CDCuwJSvMWSj5cz3es3mcFDR0H\n\
    ttwW+1qLFNvicWDEukWVEYmO6gbf9yoWHKS5xcUy4APgHoIYOIvXRdgKam7mAHf7AlF9ItgKbppb\n\
    d9/w+kHsOdx1ymgHDB/qo0IwQDAOBgNVHQ8BAf8EBAMCAQYwDwYDVR0TAQH/BAUwAwEB/zAdBgNV\n\
    HQ4EFgQUfEKWrt5LSDv6kviejM9ti6lyN5UwCgYIKoZIzj0EAwMDaAAwZQIwe3lORlCEwkSHRhtF\n\
    cP9Ymd70/aTSVaYgLXTWNLxBo1BfASdWtL4ndQavEi51mI38AjEAi/V3bNTIZargCyzuFJ0nN6T5\n\
    U6VR5CmD1/iQMVtCnwr1/q4AaOeMSQ+2b1tbFfLn\n\
    -----END CERTIFICATE-----\n";

#[panic_handler]
fn panic(_info: &PanicInfo) -> ! {
    loop {}
}

/// RFC 8439, 2.8.2: the key is 0x80..0x9f.
const NONCE: [u8; 12] = [
    0x07, 0, 0, 0, 0x40, 0x41, 0x42, 0x43, 0x44, 0x45, 0x46, 0x47,
];
const AAD: [u8; 12] = [
    0x50, 0x51, 0x52, 0x53, 0xc0, 0xc1, 0xc2, 0xc3, 0xc4, 0xc5, 0xc6, 0xc7,
];
/// RFC 8032, 7.1, TEST 3: the private key and the message.
const ED_PRIV: [u8; 32] = [
    0xc5, 0xaa, 0x8d, 0xf4, 0x3f, 0x9f, 0x83, 0x7b, 0xed, 0xb7, 0x44, 0x2f, 0x31, 0xdc, 0xb7, 0xb1,
    0x66, 0xd3, 0x85, 0x35, 0x07, 0x6f, 0x09, 0x4b, 0x85, 0xce, 0x3a, 0x2e, 0x0b, 0x44, 0x58, 0xf7,
];
const ED_MSG: [u8; 2] = [0xaf, 0x82];

fn main(_args: &[&str]) -> i32 {
    let mut digest = [0u8; 32];
    let hash_rc = unsafe {
        libtls::wasmos_crypto_hash(libtls::SHA256, b"abc".as_ptr(), 3, digest.as_mut_ptr(), 32)
    };
    let mut key = [0u8; 32];
    for (i, b) in key.iter_mut().enumerate() {
        *b = 0x80 + i as u8;
    }
    let mut sealed = [0u8; 6 + 16];
    let mut opened = [0u8; 6];
    let seal_rc = unsafe {
        libtls::wasmos_crypto_aead_seal(
            libtls::CHACHA20_POLY1305,
            key.as_ptr(),
            NONCE.as_ptr(),
            AAD.as_ptr(),
            12,
            b"wasmos".as_ptr(),
            6,
            sealed.as_mut_ptr(),
        )
    };
    let (first, last) = (sealed[0], sealed[21]);
    sealed[21] ^= 1;
    let open_rc = unsafe {
        libtls::wasmos_crypto_aead_open(
            libtls::CHACHA20_POLY1305,
            key.as_ptr(),
            NONCE.as_ptr(),
            AAD.as_ptr(),
            12,
            sealed.as_ptr(),
            22,
            opened.as_mut_ptr(),
        )
    };
    let mut tag = [0u8; 32];
    let (hmac_rc, good_rc, bad_rc) = unsafe {
        let abc = b"abc".as_ptr();
        let hmac_rc =
            libtls::wasmos_crypto_hmac(libtls::SHA256, abc, 3, abc, 3, tag.as_mut_ptr(), 32);
        let good_rc =
            libtls::wasmos_crypto_hmac_verify(libtls::SHA256, abc, 3, abc, 3, tag.as_ptr(), 32);
        tag[0] ^= 1;
        let bad_rc =
            libtls::wasmos_crypto_hmac_verify(libtls::SHA256, abc, 3, abc, 3, tag.as_ptr(), 32);
        (hmac_rc, good_rc, bad_rc)
    };
    let mut ed_pub = [0u8; 32];
    let mut ed_sig = [0u8; 64];
    let (ed_pub_rc, ed_sign_rc, ed_good_rc, ed_bad_rc, ed_sig_first, ed_sig_last) = unsafe {
        let pub_rc = libtls::wasmos_crypto_ed25519_public(ED_PRIV.as_ptr(), ed_pub.as_mut_ptr());
        let sign_rc = libtls::wasmos_crypto_ed25519_sign(
            ED_PRIV.as_ptr(),
            ED_MSG.as_ptr(),
            2,
            ed_sig.as_mut_ptr(),
        );
        let (first, last) = (ed_sig[0], ed_sig[63]);
        let good_rc = libtls::wasmos_crypto_ed25519_verify(
            ed_pub.as_ptr(),
            ED_MSG.as_ptr(),
            2,
            ed_sig.as_ptr(),
        );
        ed_sig[0] ^= 1;
        let bad_rc = libtls::wasmos_crypto_ed25519_verify(
            ed_pub.as_ptr(),
            ED_MSG.as_ptr(),
            2,
            ed_sig.as_ptr(),
        );
        (pub_rc, sign_rc, good_rc, bad_rc, first, last)
    };
    let eq_same = wasmos::timingsafe::eq(b"abc", b"abc") as i32;
    let eq_diff = wasmos::timingsafe::eq(b"abc", b"abd") as i32;
    let cmp_same = wasmos::timingsafe::cmp(b"abc", b"abc").unwrap_or(2);
    let cmp_diff = wasmos::timingsafe::cmp(b"abc", b"abd").unwrap_or(2);
    let _ = wasmos::std::printf(format_args!(
        "libtls_rust: sha256 {} {} {} chacha {} {} {} forged {} hmac {} verify {} {} ed25519 {} {} {} {} {} verify {} {} timingsafe {} {} {} {}\n",
        hash_rc,
        digest[0],
        digest[31],
        seal_rc,
        first,
        last,
        open_rc,
        hmac_rc,
        good_rc,
        bad_rc,
        ed_pub_rc,
        ed_pub[0],
        ed_sign_rc,
        ed_sig_first,
        ed_sig_last,
        ed_good_rc,
        ed_bad_rc,
        eq_same,
        eq_diff,
        cmp_same,
        cmp_diff
    ));
    let (untrusted, trust, bad, open, version, freed, again) = unsafe {
        let host = b"example.com\0".as_ptr();
        let untrusted = libtls::wasmos_tls_client(host);
        let trust = libtls::wasmos_tls_trust_pem(TRUST_ANCHOR.as_ptr(), TRUST_ANCHOR.len() as u32);
        let bad = libtls::wasmos_tls_client(b"\0".as_ptr());
        let open = libtls::wasmos_tls_client(host);
        let version = libtls::wasmos_tls_version(open);
        let freed = libtls::wasmos_tls_free(open);
        let again = libtls::wasmos_tls_free(open);
        (untrusted, trust, bad, open, version, freed, again)
    };
    let _ = wasmos::std::printf(format_args!(
        "libtls_rust: tls untrusted {} trust {} bad {} open {} version {} free {} {}\n",
        untrusted, trust, bad, open, version, freed, again
    ));
    0
}
