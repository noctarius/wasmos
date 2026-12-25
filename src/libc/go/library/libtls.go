// libtls.go - the crypto API of libtls.wlp (wasmos/crypto.h) for a Go
// fixed-layout main module that names libtls.wlp in its manifest's
// [libraries] needed (docs/architecture/41-dynamic-libraries.md, "Consumers
// in Other Languages"). wasmos-tinygo stages it only for such a module. Each
// function is an `env` import the link set binds to the library, declared
// with //export so it has the C signature; wasmos/crypto.h documents each.
// Every int32 result is a byte count (>= 0) or a negative packed
// code (WASMOS_ERR_CRYPTO_* in wasmos_status.go).

package main

import "unsafe"

// Hash algorithms (FIPS 180-4, FIPS 202) and the longest digest, in bytes.
const (
	CryptoSha256    uint32 = 1
	CryptoSha384    uint32 = 2
	CryptoSha512    uint32 = 3
	CryptoSha3_256  uint32 = 4
	CryptoSha3_384  uint32 = 5
	CryptoSha3_512  uint32 = 6
	CryptoMaxDigest uint32 = 64
)

// AEAD algorithms; each takes a 12-byte nonce and appends a 16-byte tag.
const (
	CryptoAes128Gcm        uint32 = 1
	CryptoAes256Gcm        uint32 = 2
	CryptoChacha20Poly1305 uint32 = 3
	CryptoAeadNonce        uint32 = 12
	CryptoAeadTag          uint32 = 16
)

// Elliptic curves and their key, point and secret sizes, in bytes.
const (
	CryptoX25519       uint32 = 1
	CryptoP256         uint32 = 2
	CryptoEcPrivate    uint32 = 32
	CryptoX25519Public uint32 = 32
	CryptoP256Public   uint32 = 65
	CryptoEcdhShared   uint32 = 32
	CryptoEcdsaSig     uint32 = 64
)

// Ed25519 (RFC 8032) key and signature sizes, in bytes.
const (
	CryptoEd25519Private uint32 = 32
	CryptoEd25519Public  uint32 = 32
	CryptoEd25519Sig     uint32 = 64
)

// RSA signature schemes (RFC 8017).
const (
	CryptoRsaPkcs1V15  uint32 = 1
	CryptoRsaPss       uint32 = 2
	CryptoRsaPssStrict uint32 = 3
)

//export wasmos_crypto_random
func cryptoRandom(out unsafe.Pointer, len uint32) int32

//export wasmos_crypto_hash
func cryptoHash(alg uint32, in unsafe.Pointer, inLen uint32, out unsafe.Pointer, outCap uint32) int32

//export wasmos_crypto_hmac
func cryptoHmac(alg uint32, key unsafe.Pointer, keyLen uint32, in unsafe.Pointer, inLen uint32, out unsafe.Pointer, outCap uint32) int32

//export wasmos_crypto_hmac_verify
func cryptoHmacVerify(alg uint32, key unsafe.Pointer, keyLen uint32, in unsafe.Pointer, inLen uint32, tag unsafe.Pointer, tagLen uint32) int32

//export wasmos_crypto_hkdf_extract
func cryptoHkdfExtract(alg uint32, salt unsafe.Pointer, saltLen uint32, ikm unsafe.Pointer, ikmLen uint32, prk unsafe.Pointer, prkCap uint32) int32

//export wasmos_crypto_hkdf_expand
func cryptoHkdfExpand(alg uint32, prk unsafe.Pointer, prkLen uint32, info unsafe.Pointer, infoLen uint32, out unsafe.Pointer, outLen uint32) int32

//export wasmos_crypto_hkdf
func cryptoHkdf(alg uint32, salt unsafe.Pointer, saltLen uint32, ikm unsafe.Pointer, ikmLen uint32, info unsafe.Pointer, infoLen uint32, out unsafe.Pointer, outLen uint32) int32

//export wasmos_crypto_aead_seal
func cryptoAeadSeal(alg uint32, key unsafe.Pointer, nonce unsafe.Pointer, aad unsafe.Pointer, aadLen uint32, in unsafe.Pointer, inLen uint32, out unsafe.Pointer) int32

//export wasmos_crypto_aead_open
func cryptoAeadOpen(alg uint32, key unsafe.Pointer, nonce unsafe.Pointer, aad unsafe.Pointer, aadLen uint32, in unsafe.Pointer, inLen uint32, out unsafe.Pointer) int32

//export wasmos_crypto_ec_keypair
func cryptoEcKeypair(curve uint32, priv unsafe.Pointer, pub unsafe.Pointer) int32

//export wasmos_crypto_ec_public
func cryptoEcPublic(curve uint32, priv unsafe.Pointer, pub unsafe.Pointer) int32

//export wasmos_crypto_ecdh
func cryptoEcdh(curve uint32, priv unsafe.Pointer, peer unsafe.Pointer, shared unsafe.Pointer) int32

//export wasmos_crypto_ecdsa_sign
func cryptoEcdsaSign(hash uint32, priv unsafe.Pointer, msg unsafe.Pointer, msgLen uint32, sig unsafe.Pointer) int32

//export wasmos_crypto_ecdsa_verify
func cryptoEcdsaVerify(hash uint32, pub unsafe.Pointer, msg unsafe.Pointer, msgLen uint32, sig unsafe.Pointer) int32

//export wasmos_crypto_ed25519_keypair
func cryptoEd25519Keypair(priv unsafe.Pointer, pub unsafe.Pointer) int32

//export wasmos_crypto_ed25519_public
func cryptoEd25519Public(priv unsafe.Pointer, pub unsafe.Pointer) int32

//export wasmos_crypto_ed25519_sign
func cryptoEd25519Sign(priv unsafe.Pointer, msg unsafe.Pointer, msgLen uint32, sig unsafe.Pointer) int32

//export wasmos_crypto_ed25519_verify
func cryptoEd25519Verify(pub unsafe.Pointer, msg unsafe.Pointer, msgLen uint32, sig unsafe.Pointer) int32

//export wasmos_crypto_rsa_verify
func cryptoRsaVerify(scheme uint32, hash uint32, key unsafe.Pointer, keyLen uint32, msg unsafe.Pointer, msgLen uint32, sig unsafe.Pointer, sigLen uint32) int32
