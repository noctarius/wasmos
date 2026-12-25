// libtls_as - an AssemblyScript main module that takes crypto from
// libtls.wlp, a native-backed library, through the SDK's binding
// (wasmos/crypto.h; docs/architecture/41-dynamic-libraries.md, "Native-Backed
// Libraries" and "Consumers in Other Languages"). It is a fixed-layout main
// module: the libraries are placed in its library region.
//
// It prints "libtls_as: sha256 <rc> <first> <last> chacha <rc> <first> <last>
// forged <rc>": SHA-256 of "abc" (FIPS 180-4, its digest's first and last
// bytes), the ChaCha20-Poly1305 seal of "wasmos" under RFC 8439 2.8.2's key,
// nonce and AAD (the first ciphertext byte and the last tag byte), and the
// open of that seal with its last tag byte flipped, which fails; then
// "hmac <rc> verify <rc> <rc>": HMAC-SHA-256 of "abc" under the key "abc",
// its verification (0), and that of the tag with its first byte flipped
// (AUTH); then "ed25519 <rc> <first> <rc> <first> <last> verify <rc> <rc>":
// Ed25519 under RFC 8032 7.1's TEST 3, the public key of its private key (the
// first byte), the signature of its message 0xaf 0x82 (the first and last
// bytes), its verification (0), and that of the signature with its first byte
// flipped (SIGNATURE); then "timingsafe <rc> <rc> <rc> <rc>": wasmos.ts's
// timingsafe.bcmp of "abc" with itself (0) and with "abd" (1), and
// timingsafe.memcmp of the same pairs (0, -1).
//
// Then it opens a TLS session without a peer (wasmos/tls.h) and prints
// "libtls_as: tls untrusted <rc> trust <n> bad <rc> open <id> version <v>
// free <rc> <rc>": a session before any trust anchor is loaded (NO_TRUST),
// the anchors an embedded certificate added (1), a session for an empty host (the
// crypto domain's BAD_ARGS), the first session's id (0x10001), its version
// before a handshake (0), and freeing it twice (0, then BAD_SESSION).

import {std, timingsafe} from "./wasmos";
import {
    CRYPTO_CHACHA20_POLY1305,
    CRYPTO_SHA256,
    cryptoAeadOpen,
    cryptoAeadSeal,
    cryptoEd25519Public,
    cryptoEd25519Sign,
    cryptoEd25519Verify,
    cryptoHash,
    cryptoHmac,
    cryptoHmacVerify,
    tlsClient,
    tlsFree,
    tlsTrustPem,
    tlsVersion,
} from "./libtls";

// Static buffers in this module's data, so their addresses are fixed.
const digest = memory.data(32);
const key = memory.data(32);
const sealed = memory.data(6 + 16);
const opened = memory.data(6);
const tag = memory.data(32);
// RFC 8439, 2.8.2: the key is 0x80..0x9f.
const nonce = memory.data<u8>([0x07, 0, 0, 0, 0x40, 0x41, 0x42, 0x43, 0x44, 0x45, 0x46, 0x47]);
const aad = memory.data<u8>([
    0x50, 0x51, 0x52, 0x53, 0xc0, 0xc1, 0xc2, 0xc3, 0xc4, 0xc5, 0xc6, 0xc7,
]);
const abc = memory.data<u8>([0x61, 0x62, 0x63]);
const abd = memory.data<u8>([0x61, 0x62, 0x64]);
const plain = memory.data<u8>([0x77, 0x61, 0x73, 0x6d, 0x6f, 0x73]);
// RFC 8032, 7.1, TEST 3: the private key and the message.
const edPriv = memory.data<u8>([
    0xc5, 0xaa, 0x8d, 0xf4, 0x3f, 0x9f, 0x83, 0x7b, 0xed, 0xb7, 0x44, 0x2f, 0x31, 0xdc, 0xb7, 0xb1,
    0x66, 0xd3, 0x85, 0x35, 0x07, 0x6f, 0x09, 0x4b, 0x85, 0xce, 0x3a, 0x2e, 0x0b, 0x44, 0x58, 0xf7,
]);
const edMsg = memory.data<u8>([0xaf, 0x82]);
const edPub = memory.data(32);
const edSig = memory.data(64);
// "example.com" and "", NUL-terminated.
const host = memory.data<u8>([
    0x65, 0x78, 0x61, 0x6d, 0x70, 0x6c, 0x65, 0x2e, 0x63, 0x6f, 0x6d, 0x00,
]);
const empty = memory.data<u8>([0x00]);

// A trust anchor for the probe: ISRG Root X2, from the system bundle.
const TRUST_ANCHOR: string =
    "-----BEGIN CERTIFICATE-----\n" +
    "MIICGzCCAaGgAwIBAgIQQdKd0XLq7qeAwSxs6S+HUjAKBggqhkjOPQQDAzBPMQswCQYDVQQGEwJV\n" +
    "UzEpMCcGA1UEChMgSW50ZXJuZXQgU2VjdXJpdHkgUmVzZWFyY2ggR3JvdXAxFTATBgNVBAMTDElT\n" +
    "UkcgUm9vdCBYMjAeFw0yMDA5MDQwMDAwMDBaFw00MDA5MTcxNjAwMDBaME8xCzAJBgNVBAYTAlVT\n" +
    "MSkwJwYDVQQKEyBJbnRlcm5ldCBTZWN1cml0eSBSZXNlYXJjaCBHcm91cDEVMBMGA1UEAxMMSVNS\n" +
    "RyBSb290IFgyMHYwEAYHKoZIzj0CAQYFK4EEACIDYgAEzZvVn4CDCuwJSvMWSj5cz3es3mcFDR0H\n" +
    "ttwW+1qLFNvicWDEukWVEYmO6gbf9yoWHKS5xcUy4APgHoIYOIvXRdgKam7mAHf7AlF9ItgKbppb\n" +
    "d9/w+kHsOdx1ymgHDB/qo0IwQDAOBgNVHQ8BAf8EBAMCAQYwDwYDVR0TAQH/BAUwAwEB/zAdBgNV\n" +
    "HQ4EFgQUfEKWrt5LSDv6kviejM9ti6lyN5UwCgYIKoZIzj0EAwMDaAAwZQIwe3lORlCEwkSHRhtF\n" +
    "cP9Ymd70/aTSVaYgLXTWNLxBo1BfASdWtL4ndQavEi51mI38AjEAi/V3bNTIZargCyzuFJ0nN6T5\n" +
    "U6VR5CmD1/iQMVtCnwr1/q4AaOeMSQ+2b1tbFfLn\n" +
    "-----END CERTIFICATE-----\n";

export function main(args: Array<string>): i32 {
    const hashRc = cryptoHash(CRYPTO_SHA256, abc, 3, digest, 32);
    for (let i: u32 = 0; i < 32; i++) {
        store<u8>(key + i, <u8>(0x80 + i));
    }
    const sealRc = cryptoAeadSeal(CRYPTO_CHACHA20_POLY1305, key, nonce, aad, 12, plain, 6, sealed);
    const first = load<u8>(sealed);
    const last = load<u8>(sealed + 21);
    store<u8>(sealed + 21, last ^ 1);
    const openRc = cryptoAeadOpen(
        CRYPTO_CHACHA20_POLY1305,
        key,
        nonce,
        aad,
        12,
        sealed,
        22,
        opened,
    );
    const hmacRc = cryptoHmac(CRYPTO_SHA256, abc, 3, abc, 3, tag, 32);
    const goodRc = cryptoHmacVerify(CRYPTO_SHA256, abc, 3, abc, 3, tag, 32);
    store<u8>(tag, load<u8>(tag) ^ 1);
    const badRc = cryptoHmacVerify(CRYPTO_SHA256, abc, 3, abc, 3, tag, 32);
    const edPubRc = cryptoEd25519Public(edPriv, edPub);
    const edSignRc = cryptoEd25519Sign(edPriv, edMsg, 2, edSig);
    const edFirst = load<u8>(edSig);
    const edLast = load<u8>(edSig + 63);
    const edGoodRc = cryptoEd25519Verify(edPub, edMsg, 2, edSig);
    store<u8>(edSig, edFirst ^ 1);
    const edBadRc = cryptoEd25519Verify(edPub, edMsg, 2, edSig);
    const bcmpEq = timingsafe.bcmp(abc, abc, 3);
    const bcmpNe = timingsafe.bcmp(abc, abd, 3);
    const memcmpEq = timingsafe.memcmp(abc, abc, 3);
    const memcmpLt = timingsafe.memcmp(abc, abd, 3);
    std.println(
        "libtls_as: sha256 " +
            hashRc.toString() +
            " " +
            load<u8>(digest).toString() +
            " " +
            load<u8>(digest + 31).toString() +
            " chacha " +
            sealRc.toString() +
            " " +
            first.toString() +
            " " +
            last.toString() +
            " forged " +
            openRc.toString() +
            " hmac " +
            hmacRc.toString() +
            " verify " +
            goodRc.toString() +
            " " +
            badRc.toString() +
            " ed25519 " +
            edPubRc.toString() +
            " " +
            load<u8>(edPub).toString() +
            " " +
            edSignRc.toString() +
            " " +
            edFirst.toString() +
            " " +
            edLast.toString() +
            " verify " +
            edGoodRc.toString() +
            " " +
            edBadRc.toString() +
            " timingsafe " +
            bcmpEq.toString() +
            " " +
            bcmpNe.toString() +
            " " +
            memcmpEq.toString() +
            " " +
            memcmpLt.toString(),
    );
    const untrusted = tlsClient(host);
    const anchor = String.UTF8.encode(TRUST_ANCHOR);
    const trust = tlsTrustPem(changetype<usize>(anchor), <u32>anchor.byteLength);
    const bad = tlsClient(empty);
    const open = tlsClient(host);
    const version = tlsVersion(open);
    const freed = tlsFree(open);
    const again = tlsFree(open);
    std.println(
        "libtls_as: tls untrusted " +
            untrusted.toString() +
            " trust " +
            trust.toString() +
            " bad " +
            bad.toString() +
            " open " +
            open.toString() +
            " version " +
            version.toString() +
            " free " +
            freed.toString() +
            " " +
            again.toString(),
    );
    return 0;
}
