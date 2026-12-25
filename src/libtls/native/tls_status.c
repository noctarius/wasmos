/* tls_status.c - mbedTLS results as the TLS client's packed codes
 * (tls_status.h). */
#include "tls_status.h"

#include "mbedtls/asn1.h"
#include "mbedtls/bignum.h"
#include "mbedtls/ecp.h"
#include "mbedtls/error.h"
#include "mbedtls/pk.h"
#include "mbedtls/rsa.h"
#include "mbedtls/ssl.h"
#include "mbedtls/x509.h"
#include "wasmos_status.h"

/* The packed code of a failed certificate verification, from the flags the
 * chain's verification left (mbedtls/x509.h, MBEDTLS_X509_BADCERT_*): a chain
 * to no trust anchor first, then a certificate that does not name the host. */
static int32_t tls_verify_code(uint32_t flags) {
    if (flags & MBEDTLS_X509_BADCERT_NOT_TRUSTED) {
        return WASMOS_ERR_TLS_CERT_UNTRUSTED;
    }
    if (flags & MBEDTLS_X509_BADCERT_CN_MISMATCH) {
        return WASMOS_ERR_TLS_CERT_HOSTNAME;
    }
    return WASMOS_ERR_TLS_CERT_INVALID;
}

/* An mbedTLS error code is a high-level module's code plus, optionally, a
 * low-level module's (mbedtls/error.h): the low part is bits 0..6. */
#define TLS_LOW_MASK 0x7F

/* Whether `rc` reports an allocation that failed, at either level. */
static int tls_alloc_failed(int rc) {
    int high = -((-rc) & ~TLS_LOW_MASK);
    int low = -((-rc) & TLS_LOW_MASK);
    return high == MBEDTLS_ERR_SSL_ALLOC_FAILED || high == MBEDTLS_ERR_X509_ALLOC_FAILED ||
           high == MBEDTLS_ERR_PK_ALLOC_FAILED || high == MBEDTLS_ERR_ECP_ALLOC_FAILED ||
           low == MBEDTLS_ERR_ASN1_ALLOC_FAILED || low == MBEDTLS_ERR_MPI_ALLOC_FAILED;
}

int32_t tls_status_code(int rc, uint32_t verify_flags, int entropy_failed, int peer_alert) {
    if (rc == MBEDTLS_ERR_SSL_WANT_READ) {
        return WASMOS_ERR_TLS_WANT_READ;
    }
    if (rc == MBEDTLS_ERR_SSL_WANT_WRITE) {
        return WASMOS_ERR_TLS_WANT_WRITE;
    }
    if (entropy_failed) {
        return WASMOS_ERR_CRYPTO_NO_ENTROPY;
    }
    if (rc == MBEDTLS_ERR_X509_CERT_VERIFY_FAILED) {
        return tls_verify_code(verify_flags);
    }
    if (tls_alloc_failed(rc)) {
        return WASMOS_ERR_CRYPTO_NO_MEMORY;
    }
    if (rc == MBEDTLS_ERR_SSL_PEER_CLOSE_NOTIFY) {
        return WASMOS_ERR_TLS_CLOSED;
    }
    if (rc == MBEDTLS_ERR_SSL_CONN_EOF) {
        return WASMOS_ERR_TLS_EOF;
    }
    if (rc == MBEDTLS_ERR_SSL_FATAL_ALERT_MESSAGE) {
        /* mbedTLS 3.6 raises this code itself in one place only: a TLS 1.3
         * server whose Certificate message is empty (RFC 8446, 4.4.2;
         * ssl_tls13_generic.c), where it sends the alert rather than
         * receives it. */
        return peer_alert ? WASMOS_ERR_TLS_ALERT : WASMOS_ERR_TLS_CERT_INVALID;
    }
    if (rc == MBEDTLS_ERR_SSL_HANDSHAKE_FAILURE || rc == MBEDTLS_ERR_SSL_BAD_PROTOCOL_VERSION ||
        rc == MBEDTLS_ERR_SSL_UNSUPPORTED_EXTENSION ||
        rc == MBEDTLS_ERR_SSL_NO_APPLICATION_PROTOCOL) {
        return WASMOS_ERR_TLS_HANDSHAKE;
    }
    if (rc == MBEDTLS_ERR_RSA_VERIFY_FAILED || rc == MBEDTLS_ERR_ECP_VERIFY_FAILED ||
        rc == MBEDTLS_ERR_PK_SIG_LEN_MISMATCH) {
        /* A TLS 1.2 ServerKeyExchange signature that does not verify under the
         * certificate's key (ssl_tls12_client.c returns the verification's own
         * code); TLS 1.3's CertificateVerify reports HANDSHAKE_FAILURE. */
        return WASMOS_ERR_TLS_HANDSHAKE;
    }
    if (rc == MBEDTLS_ERR_SSL_BAD_CERTIFICATE ||
        (rc <= -0x2000 && rc > -0x3000) /* MBEDTLS_ERR_X509_* */) {
        return WASMOS_ERR_TLS_CERT_INVALID;
    }
    if (rc == MBEDTLS_ERR_SSL_INTERNAL_ERROR || rc == MBEDTLS_ERR_SSL_BAD_INPUT_DATA ||
        rc == MBEDTLS_ERR_SSL_BAD_CONFIG || rc == MBEDTLS_ERR_SSL_NO_RNG ||
        rc == MBEDTLS_ERR_SSL_FEATURE_UNAVAILABLE) {
        return WASMOS_ERR_CRYPTO_FAILED;
    }
    /* A record that does not decrypt or decode, a message out of order, a
     * parameter the protocol forbids.
     * TODO(#1046): a TLS 1.3 KeyUpdate from the server lands here too
     * (MBEDTLS_ERR_SSL_UNEXPECTED_MESSAGE; mbedTLS 3.6 implements none), so a
     * server that rotates its traffic keys ends the session. */
    return WASMOS_ERR_TLS_PROTOCOL;
}
