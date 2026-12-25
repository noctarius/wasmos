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
// (AUTH); then "timingsafe <rc> <rc> <rc> <rc>": wasmos.ts's timingsafe.bcmp
// of "abc" with itself (0) and with "abd" (1), and timingsafe.memcmp of the
// same pairs (0, -1).

import {std, timingsafe} from "./wasmos";
import {
    CRYPTO_CHACHA20_POLY1305,
    CRYPTO_SHA256,
    cryptoAeadOpen,
    cryptoAeadSeal,
    cryptoHash,
    cryptoHmac,
    cryptoHmacVerify,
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
            " timingsafe " +
            bcmpEq.toString() +
            " " +
            bcmpNe.toString() +
            " " +
            memcmpEq.toString() +
            " " +
            memcmpLt.toString(),
    );
    return 0;
}
