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
//! (AUTH); then "timingsafe <eq> <eq> <cmp> <cmp>": wasmos::timingsafe::eq of
//! "abc" with itself (1) and with "abd" (0), and timingsafe::cmp of the same
//! pairs (0, -1), over libc's timingsafe_bcmp and timingsafe_memcmp.
#![no_std]
#![no_main]

use core::panic::PanicInfo;
mod wasmos;

use wasmos::libtls;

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
    let eq_same = wasmos::timingsafe::eq(b"abc", b"abc") as i32;
    let eq_diff = wasmos::timingsafe::eq(b"abc", b"abd") as i32;
    let cmp_same = wasmos::timingsafe::cmp(b"abc", b"abc").unwrap_or(2);
    let cmp_diff = wasmos::timingsafe::cmp(b"abc", b"abd").unwrap_or(2);
    let _ = wasmos::std::printf(format_args!(
        "libtls_rust: sha256 {} {} {} chacha {} {} {} forged {} hmac {} verify {} {} timingsafe {} {} {} {}\n",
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
        eq_same,
        eq_diff,
        cmp_same,
        cmp_diff
    ));
    0
}
