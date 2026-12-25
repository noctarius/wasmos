/* libtls_mbedtls_config.h - the mbedTLS 3.6 configuration of libtls.wlp's
 * native payload (docs/architecture/41-dynamic-libraries.md, "Native-Backed
 * Libraries"; wasmos/crypto.h, wasmos/tls.h).
 *
 * Derived from net-stack's configuration (src/services/net_stack/
 * net_stack_mbedtls_config.h) with the crypto API's algorithms added, the
 * PSA Crypto API as their backing, and the TLS 1.2/1.3 client over them. The
 * payload is freestanding: it has no filesystem, no clock, no threads and of
 * the C library only libc's freestanding mem.c, string.c and ctype.c, and it
 * runs on the bridge's fibers (wasmos/nbridge.h):
 *   - mbedtls_calloc/free are the bridge allocator, whose blocks lie in the
 *     facade's linear memory and which grows by arenas the facade's allocator
 *     hands it;
 *   - randomness is the PSA external RNG (libtls_platform.c), which asks the
 *     facade for bytes from the kernel's entropy (random_get);
 *   - MBEDTLS_HAVE_TIME stays off, as in net-stack.
 *     TODO(#254): certificate validity dates are not checked -- the payload
 *     reads no clock -- so the TLS client accepts an expired certificate.
 *
 * The payload is compiled for the general-purpose registers only
 * (-mgeneral-regs-only), so neither AES-NI nor the ARMv8 crypto extensions
 * are configured: MBEDTLS_AESNI_C and MBEDTLS_AESCE_C stay off (#821). */
#ifndef WASMOS_LIBTLS_MBEDTLS_CONFIG_H
#define WASMOS_LIBTLS_MBEDTLS_CONFIG_H

/* --- Platform -----------------------------------------------------------------
 * The *_MACRO forms bind calloc, free and snprintf at compile time, which also
 * removes mbedtls_platform_set_calloc_free: no caller can redirect the
 * allocator at run time. mbedtls_exit is reachable only from self-tests,
 * which are off. */
#define MBEDTLS_PLATFORM_C
#define MBEDTLS_PLATFORM_MEMORY
#define MBEDTLS_PLATFORM_EXIT_MACRO(status) __builtin_trap()
#ifndef __ASSEMBLER__
#include <stddef.h>
void* wasmos_nbridge_calloc(size_t count, size_t size);
void wasmos_nbridge_free(void* ptr);
int libtls_snprintf(char* buf, size_t size, const char* fmt, ...);
#endif
#define MBEDTLS_PLATFORM_CALLOC_MACRO wasmos_nbridge_calloc
#define MBEDTLS_PLATFORM_FREE_MACRO wasmos_nbridge_free
#define MBEDTLS_PLATFORM_SNPRINTF_MACRO libtls_snprintf

/* 32-bit bignum limbs: 64-bit limbs make the compiler emit __udivti3, which
 * no runtime library of the payload provides. */
#define MBEDTLS_HAVE_INT32

/* --- PSA Crypto ---------------------------------------------------------------
 * The crypto API is PSA calls. The PSA RNG is external: the payload carries no
 * entropy collector and no DRBG of its own, mbedtls_psa_external_get_random
 * asks the facade (libtls_platform.c). */
#define MBEDTLS_PSA_CRYPTO_C
#define MBEDTLS_PSA_CRYPTO_EXTERNAL_RNG

/* --- Hashes, MAC and key derivation ----------------------------------------- */
#define MBEDTLS_MD_C
#define MBEDTLS_SHA224_C
#define MBEDTLS_SHA256_C
#define MBEDTLS_SHA384_C
#define MBEDTLS_SHA512_C
#define MBEDTLS_SHA3_C
#define MBEDTLS_HKDF_C

/* --- Ciphers and AEAD -------------------------------------------------------- */
#define MBEDTLS_CIPHER_C
#define MBEDTLS_AES_C
#define MBEDTLS_GCM_C
#define MBEDTLS_CHACHA20_C
#define MBEDTLS_POLY1305_C
#define MBEDTLS_CHACHAPOLY_C

/* --- Public key ---------------------------------------------------------------
 * ECDH over X25519 and P-256 (and P-384, which certificates use), ECDSA with
 * deterministic nonces (RFC 6979, which needs HMAC_DRBG), and RSA for
 * verification with both PKCS#1 schemes. The PK layer parses an RSA public key
 * in either DER form (SubjectPublicKeyInfo or PKCS#1 RSAPublicKey). */
#define MBEDTLS_BIGNUM_C
#define MBEDTLS_OID_C
#define MBEDTLS_ASN1_PARSE_C
#define MBEDTLS_ASN1_WRITE_C
#define MBEDTLS_PK_C
#define MBEDTLS_PK_PARSE_C
#define MBEDTLS_ECP_C
#define MBEDTLS_ECP_NIST_OPTIM
#define MBEDTLS_ECDH_C
#define MBEDTLS_ECDSA_C
#define MBEDTLS_ECDSA_DETERMINISTIC
#define MBEDTLS_HMAC_DRBG_C
#define MBEDTLS_ECP_DP_SECP256R1_ENABLED
#define MBEDTLS_ECP_DP_SECP384R1_ENABLED
#define MBEDTLS_ECP_DP_CURVE25519_ENABLED
#define MBEDTLS_RSA_C
#define MBEDTLS_PKCS1_V15
#define MBEDTLS_PKCS1_V21

/* --- X.509 -------------------------------------------------------------------
 * Parsing and verifying the server's chain and name. The trust store arrives
 * as a PEM bundle, so PEM (and its base64) is decoded too. RSASSA-PSS covers
 * certificates signed with it and is what puts rsa_pss_rsae_* into the
 * ClientHello's signature_algorithms: a TLS 1.3 server with an RSA key signs
 * its CertificateVerify with nothing else (RFC 8446, 4.2.3). */
#define MBEDTLS_X509_USE_C
#define MBEDTLS_X509_CRT_PARSE_C
#define MBEDTLS_X509_RSASSA_PSS_SUPPORT
#define MBEDTLS_PEM_PARSE_C
#define MBEDTLS_BASE64_C

/* --- TLS client ---------------------------------------------------------------
 * TLS 1.2 and TLS 1.3, client role only (no MBEDTLS_SSL_SRV_C). TLS 1.2 key
 * exchanges are forward-secret ECDHE with an RSA or ECDSA certificate. The
 * client offers the extended master secret (RFC 7627) and uses it when the
 * server agrees, but does not require it: mbedTLS 3.6 has no setting that
 * refuses a TLS 1.2 server without it. TLS 1.3 uses (EC)DHE only, no
 * pre-shared keys, in middlebox compatibility mode (RFC 8446, D.4), and needs
 * the peer certificate kept for its CertificateVerify. The client sends a DNS
 * host name as SNI (RFC 6066, 3; tls_native.c). Neither renegotiation nor
 * session tickets are built: a session is one handshake, and a TLS 1.3
 * NewSessionTicket is read and dropped. */
#define MBEDTLS_SSL_TLS_C
#define MBEDTLS_SSL_CLI_C
#define MBEDTLS_SSL_PROTO_TLS1_2
#define MBEDTLS_SSL_PROTO_TLS1_3
#define MBEDTLS_SSL_TLS1_3_KEY_EXCHANGE_MODE_EPHEMERAL_ENABLED
#define MBEDTLS_SSL_TLS1_3_COMPATIBILITY_MODE
#define MBEDTLS_SSL_KEEP_PEER_CERTIFICATE
#define MBEDTLS_SSL_SERVER_NAME_INDICATION
#define MBEDTLS_SSL_EXTENDED_MASTER_SECRET
#define MBEDTLS_KEY_EXCHANGE_ECDHE_RSA_ENABLED
#define MBEDTLS_KEY_EXCHANGE_ECDHE_ECDSA_ENABLED

/* mbedtls/build_info.h runs mbedtls/check_config.h after the config_adjust_*.h
 * headers have derived the PSA_WANT_* and MBEDTLS_*_CAN_* macros; this file
 * does not include it itself. */

#endif /* WASMOS_LIBTLS_MBEDTLS_CONFIG_H */
