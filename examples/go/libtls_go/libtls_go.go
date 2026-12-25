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
// (AUTH).
package main

import "unsafe"

// The bytes handed to the library are package-level: TinyGo hands C a pointer
// into a fixed array, never into a heap slice.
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
	_ = std.Puts("libtls_go: sha256 " + signed(hashRC) + " " + number(uintptr(digest[0])) + " " +
		number(uintptr(digest[31])) + " chacha " + signed(sealRC) + " " + number(uintptr(first)) + " " +
		number(uintptr(last)) + " forged " + signed(openRC) + " hmac " + signed(hmacRC) + " verify " +
		signed(goodRC) + " " + signed(badRC) + "\n")
	return 0
}
