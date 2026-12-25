// libtls_go - a Go main module that takes crypto from libtls.wlp, a
// native-backed library, through the SDK's binding (wasmos/crypto.h;
// docs/architecture/41-dynamic-libraries.md, "Native-Backed Libraries" and
// "Consumers in Other Languages"). It is a fixed-layout main module: the
// libraries are placed in its library region.
//
// It prints "libtls_go: sha256 <rc> <first> <last> chacha <rc> <first>
// <last> forged <rc>": SHA-256 of "abc" (FIPS 180-4, its digest's first and
// last bytes), the ChaCha20-Poly1305 seal of "wasmos" under RFC 8439 2.8.2's
// key, nonce and AAD (the first ciphertext byte and the last tag byte), and
// the open of that seal with its last tag byte flipped, which fails; then
// "hmac <rc> verify <rc> <rc>": HMAC-SHA-256 of "abc" under the key "abc",
// its verification (0), and that of the tag with its first byte flipped
// (AUTH); then "ed25519 <rc> <first> <rc> <first> <last> verify <rc> <rc>":
// Ed25519 under RFC 8032 7.1's TEST 3, the public key of its private key (the
// first byte), the signature of its message 0xaf 0x82 (the first and last
// bytes), its verification (0), and that of the signature with its first byte
// flipped (SIGNATURE).
//
// Then it opens a TLS session without a peer (wasmos/tls.h) and prints
// "libtls_go: tls untrusted <rc> trust <n> bad <rc> open <id> version <v>
// free <rc> <rc>": a session before any trust anchor is loaded (NO_TRUST),
// the anchors an embedded certificate added (1), a session for an empty host (the
// crypto domain's BAD_ARGS), the first session's id (0x10001), its version
// before a handshake (0), and freeing it twice (0, then BAD_SESSION).
package main

import "unsafe"

// The bytes handed to the library are package-level: TinyGo hands C a pointer
// into a fixed array, never into a heap slice.
// A trust anchor for the probe: ISRG Root X2, from the system bundle.
var trustAnchor = []byte(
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
		"-----END CERTIFICATE-----\n")

var (
	abc    = [3]byte{'a', 'b', 'c'}
	plain  = [6]byte{'w', 'a', 's', 'm', 'o', 's'}
	digest [32]byte
	key    [32]byte
	// RFC 8439, 2.8.2: the key is 0x80..0x9f.
	nonce  = [12]byte{0x07, 0, 0, 0, 0x40, 0x41, 0x42, 0x43, 0x44, 0x45, 0x46, 0x47}
	aad    = [12]byte{0x50, 0x51, 0x52, 0x53, 0xc0, 0xc1, 0xc2, 0xc3, 0xc4, 0xc5, 0xc6, 0xc7}
	sealed [6 + 16]byte
	opened [6]byte
	tag    [32]byte
	// RFC 8032, 7.1, TEST 3: the private key and the message.
	edPriv = [32]byte{0xc5, 0xaa, 0x8d, 0xf4, 0x3f, 0x9f, 0x83, 0x7b, 0xed, 0xb7, 0x44, 0x2f, 0x31, 0xdc, 0xb7, 0xb1,
		0x66, 0xd3, 0x85, 0x35, 0x07, 0x6f, 0x09, 0x4b, 0x85, 0xce, 0x3a, 0x2e, 0x0b, 0x44, 0x58, 0xf7}
	edMsg = [2]byte{0xaf, 0x82}
	edPub [32]byte
	edSig [64]byte
	host  = [12]byte{'e', 'x', 'a', 'm', 'p', 'l', 'e', '.', 'c', 'o', 'm', 0}
	empty = [1]byte{0}
)

func number(v uintptr) string {
	if v == 0 {
		return "0"
	}
	var digits [20]byte
	n := len(digits)
	for v > 0 {
		n--
		digits[n] = byte('0' + v%10)
		v /= 10
	}
	return string(digits[n:])
}

func signed(v int32) string {
	if v < 0 {
		return "-" + number(uintptr(-int64(v)))
	}
	return number(uintptr(v))
}

func Main(args []string) int32 {
	hashRC := cryptoHash(CryptoSha256, unsafe.Pointer(&abc[0]), 3, unsafe.Pointer(&digest[0]), 32)
	for i := range key {
		key[i] = byte(0x80 + i)
	}
	sealRC := cryptoAeadSeal(CryptoChacha20Poly1305, unsafe.Pointer(&key[0]), unsafe.Pointer(&nonce[0]),
		unsafe.Pointer(&aad[0]), 12, unsafe.Pointer(&plain[0]), 6, unsafe.Pointer(&sealed[0]))
	first, last := sealed[0], sealed[21]
	sealed[21] ^= 1
	openRC := cryptoAeadOpen(CryptoChacha20Poly1305, unsafe.Pointer(&key[0]), unsafe.Pointer(&nonce[0]),
		unsafe.Pointer(&aad[0]), 12, unsafe.Pointer(&sealed[0]), 22, unsafe.Pointer(&opened[0]))
	k := unsafe.Pointer(&abc[0])
	hmacRC := cryptoHmac(CryptoSha256, k, 3, k, 3, unsafe.Pointer(&tag[0]), 32)
	goodRC := cryptoHmacVerify(CryptoSha256, k, 3, k, 3, unsafe.Pointer(&tag[0]), 32)
	tag[0] ^= 1
	badRC := cryptoHmacVerify(CryptoSha256, k, 3, k, 3, unsafe.Pointer(&tag[0]), 32)
	edPubRC := cryptoEd25519Public(unsafe.Pointer(&edPriv[0]), unsafe.Pointer(&edPub[0]))
	edSignRC := cryptoEd25519Sign(unsafe.Pointer(&edPriv[0]), unsafe.Pointer(&edMsg[0]), 2, unsafe.Pointer(&edSig[0]))
	edFirst, edLast := edSig[0], edSig[63]
	edGoodRC := cryptoEd25519Verify(unsafe.Pointer(&edPub[0]), unsafe.Pointer(&edMsg[0]), 2, unsafe.Pointer(&edSig[0]))
	edSig[0] ^= 1
	edBadRC := cryptoEd25519Verify(unsafe.Pointer(&edPub[0]), unsafe.Pointer(&edMsg[0]), 2, unsafe.Pointer(&edSig[0]))
	_ = std.Puts("libtls_go: sha256 " + signed(hashRC) + " " + number(uintptr(digest[0])) + " " +
		number(uintptr(digest[31])) + " chacha " + signed(sealRC) + " " + number(uintptr(first)) + " " +
		number(uintptr(last)) + " forged " + signed(openRC) + " hmac " + signed(hmacRC) + " verify " +
		signed(goodRC) + " " + signed(badRC) + " ed25519 " + signed(edPubRC) + " " +
		number(uintptr(edPub[0])) + " " + signed(edSignRC) + " " + number(uintptr(edFirst)) + " " +
		number(uintptr(edLast)) + " verify " + signed(edGoodRC) + " " + signed(edBadRC) + "\n")
	untrusted := tlsClient(unsafe.Pointer(&host[0]))
	trust := tlsTrustPem(unsafe.Pointer(&trustAnchor[0]), uint32(len(trustAnchor)))
	bad := tlsClient(unsafe.Pointer(&empty[0]))
	open := tlsClient(unsafe.Pointer(&host[0]))
	version := tlsVersion(open)
	freed := tlsFree(open)
	again := tlsFree(open)
	_ = std.Puts("libtls_go: tls untrusted " + signed(untrusted) + " trust " + signed(trust) + " bad " +
		signed(bad) + " open " + signed(open) + " version " + signed(version) + " free " + signed(freed) +
		" " + signed(again) + "\n")
	return 0
}
