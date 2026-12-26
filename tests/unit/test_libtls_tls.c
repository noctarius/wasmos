/* test_libtls_tls.c - the session table, the status mapping and the host
 * parsing of libtls.wlp's TLS client (src/libtls/native/tls_table.c,
 * tls_status.c, tls_host.c; wasmos/tls.h).
 *
 * Both compile for the host against mbedTLS's headers and the payload's
 * configuration; the table's bridge-heap allocator is the host's.
 *
 * Regression: #1047 review -- a slot's generation wrapped after 0x7FFF frees
 * and the first free slot was taken again, so an old id named a live session
 * once more after 32,767 sessions; mbedTLS's own fatal alert for an empty TLS
 * 1.3 server certificate read as the peer's ALERT, an allocation failure
 * inside X.509 parsing as CERT_INVALID, and a TLS 1.2 ServerKeyExchange
 * signature that does not verify as PROTOCOL.
 * Regression: #1058 -- an IPv4 literal with a leading zero ("010.0.2.2",
 * which other parsers read as octal) was taken as the decimal address.
 *
 * Each case returns 0 to pass or __LINE__ to fail (test_shuffle.h). */
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>

#include "mbedtls/asn1.h"
#include "mbedtls/bignum.h"
#include "mbedtls/ecp.h"
#include "mbedtls/pk.h"
#include "mbedtls/rsa.h"
#include "mbedtls/ssl.h"
#include "mbedtls/x509.h"
#include "test_shuffle.h"
#include "tls_host.h"
#include "tls_status.h"
#include "tls_table.h"
#include "wasmos_status.h"

void* wasmos_nbridge_calloc(size_t count, size_t size) {
    return calloc(count, size);
}

void wasmos_nbridge_free(void* ptr) {
    free(ptr);
}

static int g_sessions[4];

/* A freed id stays refused, and the session that takes its slot next has
 * another id. */
static int test_a_freed_id_names_no_session(void) {
    int32_t a = tls_table_take(&g_sessions[0]);
    if (a <= 0 || tls_table_lookup(a) != &g_sessions[0]) {
        return __LINE__;
    }
    if (tls_table_release(a) != &g_sessions[0] || tls_table_lookup(a) != NULL ||
        tls_table_release(a) != NULL) {
        return __LINE__;
    }
    int32_t b = tls_table_take(&g_sessions[1]);
    if (b <= 0 || b == a || tls_table_lookup(a) != NULL || tls_table_lookup(b) != &g_sessions[1]) {
        return __LINE__;
    }
    if (tls_table_release(b) != &g_sessions[1]) {
        return __LINE__;
    }
    if (tls_table_lookup(0) != NULL || tls_table_lookup(-5) != NULL ||
        tls_table_lookup(0x7FFF0001) != NULL) {
        return __LINE__;
    }
    return 0;
}

static int compare_ids(const void* a, const void* b) {
    int32_t x = *(const int32_t*)a;
    int32_t y = *(const int32_t*)b;
    return (x > y) - (x < y);
}

/* Sessions opened and freed one after another hand out no id twice: a slot
 * whose generations are used up is retired, not wrapped. */
static int test_no_id_is_handed_out_twice(void) {
    enum { RUNS = 3 * (int)TLS_TABLE_GENERATION_LIMIT + 10 };
    int32_t* ids = malloc(sizeof(int32_t) * RUNS);
    if (ids == NULL) {
        return __LINE__;
    }
    for (int i = 0; i < RUNS; ++i) {
        ids[i] = tls_table_take(&g_sessions[2]);
        if (ids[i] <= 0 || tls_table_release(ids[i]) != &g_sessions[2]) {
            free(ids);
            return __LINE__;
        }
    }
    qsort(ids, RUNS, sizeof(int32_t), compare_ids);
    for (int i = 1; i < RUNS; ++i) {
        if (ids[i] == ids[i - 1]) {
            free(ids);
            return __LINE__;
        }
    }
    free(ids);
    return 0;
}

/* Several live sessions keep their own ids. */
static int test_live_sessions_keep_their_ids(void) {
    int32_t ids[3];
    for (int i = 0; i < 3; ++i) {
        ids[i] = tls_table_take(&g_sessions[i]);
        if (ids[i] <= 0) {
            return __LINE__;
        }
    }
    for (int i = 0; i < 3; ++i) {
        if (tls_table_lookup(ids[i]) != &g_sessions[i]) {
            return __LINE__;
        }
    }
    for (int i = 0; i < 3; ++i) {
        if (tls_table_release(ids[i]) != &g_sessions[i]) {
            return __LINE__;
        }
    }
    return 0;
}

static int test_status_codes(void) {
    /* The pump's two waits, which are not failures. */
    if (tls_status_code(MBEDTLS_ERR_SSL_WANT_READ, 0, 0, 0) != WASMOS_ERR_TLS_WANT_READ ||
        tls_status_code(MBEDTLS_ERR_SSL_WANT_WRITE, 0, 0, 0) != WASMOS_ERR_TLS_WANT_WRITE) {
        return __LINE__;
    }
    /* A failure while the randomness callback failed is missing entropy. */
    if (tls_status_code(MBEDTLS_ERR_SSL_HANDSHAKE_FAILURE, 0, 1, 0) !=
        WASMOS_ERR_CRYPTO_NO_ENTROPY) {
        return __LINE__;
    }
    /* Verification: an untrusted chain first, then the name, then the rest. */
    int verify = MBEDTLS_ERR_X509_CERT_VERIFY_FAILED;
    if (tls_status_code(
            verify, MBEDTLS_X509_BADCERT_NOT_TRUSTED | MBEDTLS_X509_BADCERT_CN_MISMATCH, 0, 0) !=
            WASMOS_ERR_TLS_CERT_UNTRUSTED ||
        tls_status_code(verify, MBEDTLS_X509_BADCERT_CN_MISMATCH, 0, 0) !=
            WASMOS_ERR_TLS_CERT_HOSTNAME ||
        tls_status_code(verify, MBEDTLS_X509_BADCERT_KEY_USAGE, 0, 0) !=
            WASMOS_ERR_TLS_CERT_INVALID) {
        return __LINE__;
    }
    /* The peer's fatal alert is ALERT; the one mbedTLS raises itself (a TLS
     * 1.3 server that sends no certificate) is about the certificate. */
    if (tls_status_code(MBEDTLS_ERR_SSL_FATAL_ALERT_MESSAGE, 0, 0, 1) != WASMOS_ERR_TLS_ALERT ||
        tls_status_code(MBEDTLS_ERR_SSL_FATAL_ALERT_MESSAGE, 0, 0, 0) !=
            WASMOS_ERR_TLS_CERT_INVALID) {
        return __LINE__;
    }
    /* Allocation failures, plain or inside an X.509 code (mbedTLS adds a
     * low-level code to a high-level one). */
    if (tls_status_code(MBEDTLS_ERR_SSL_ALLOC_FAILED, 0, 0, 0) != WASMOS_ERR_CRYPTO_NO_MEMORY ||
        tls_status_code(MBEDTLS_ERR_X509_INVALID_FORMAT + MBEDTLS_ERR_ASN1_ALLOC_FAILED, 0, 0, 0) !=
            WASMOS_ERR_CRYPTO_NO_MEMORY ||
        tls_status_code(
            MBEDTLS_ERR_X509_INVALID_EXTENSIONS + MBEDTLS_ERR_MPI_ALLOC_FAILED, 0, 0, 0) !=
            WASMOS_ERR_CRYPTO_NO_MEMORY ||
        tls_status_code(MBEDTLS_ERR_X509_INVALID_FORMAT + MBEDTLS_ERR_ASN1_OUT_OF_DATA, 0, 0, 0) !=
            WASMOS_ERR_TLS_CERT_INVALID) {
        return __LINE__;
    }
    /* A TLS 1.2 ServerKeyExchange whose signature does not verify: the server
     * does not hold its certificate's key, as a TLS 1.3 CertificateVerify that
     * does not verify (HANDSHAKE_FAILURE). */
    if (tls_status_code(MBEDTLS_ERR_RSA_VERIFY_FAILED, 0, 0, 0) != WASMOS_ERR_TLS_HANDSHAKE ||
        tls_status_code(MBEDTLS_ERR_ECP_VERIFY_FAILED, 0, 0, 0) != WASMOS_ERR_TLS_HANDSHAKE ||
        tls_status_code(MBEDTLS_ERR_PK_SIG_LEN_MISMATCH, 0, 0, 0) != WASMOS_ERR_TLS_HANDSHAKE) {
        return __LINE__;
    }
    /* The ends of the stream, and the rest. */
    if (tls_status_code(MBEDTLS_ERR_SSL_PEER_CLOSE_NOTIFY, 0, 0, 1) != WASMOS_ERR_TLS_CLOSED ||
        tls_status_code(MBEDTLS_ERR_SSL_CONN_EOF, 0, 0, 0) != WASMOS_ERR_TLS_EOF ||
        tls_status_code(MBEDTLS_ERR_SSL_INVALID_MAC, 0, 0, 0) != WASMOS_ERR_TLS_PROTOCOL ||
        tls_status_code(MBEDTLS_ERR_SSL_BAD_CONFIG, 0, 0, 0) != WASMOS_ERR_CRYPTO_FAILED) {
        return __LINE__;
    }
    return 0;
}

/* An IPv4 literal is four decimal octets: no leading zero (as mbedTLS's
 * x509_inet_pton_ipv4), no more than three digits, none over 255. */
static int test_host_ipv4(void) {
    static const char* const refused[] = {
        "010.0.2.2",
        "10.00.2.2",
        "10.0.2.02",
        "1.2.3",
        "1.2.3.4.5",
        "256.0.0.1",
        "1.2.3.4 ",
        "1..3.4",
        "0001.2.3.4",
        "",
        "a.b.c.d",
        "tls.wasmos.test",
    };
    uint8_t ip[4];
    if (!tls_host_ipv4("10.0.2.2", ip) || ip[0] != 10 || ip[1] != 0 || ip[2] != 2 || ip[3] != 2) {
        return __LINE__;
    }
    if (!tls_host_ipv4("0.0.0.0", ip) || !tls_host_ipv4("255.255.255.255", ip) || ip[3] != 255) {
        return __LINE__;
    }
    for (size_t i = 0; i < sizeof(refused) / sizeof(refused[0]); ++i) {
        if (tls_host_ipv4(refused[i], ip)) {
            printf("test_host_ipv4: accepted \"%s\"\n", refused[i]);
            return __LINE__;
        }
    }
    return 0;
}

int main(void) {
    static const wasmos_test_case_t cases[] = {
        WASMOS_TEST_CASE(test_a_freed_id_names_no_session),
        WASMOS_TEST_CASE(test_no_id_is_handed_out_twice),
        WASMOS_TEST_CASE(test_live_sessions_keep_their_ids),
        WASMOS_TEST_CASE(test_status_codes),
        WASMOS_TEST_CASE(test_host_ipv4),
    };
    if (wasmos_test_run_all(cases, (int)(sizeof(cases) / sizeof(cases[0]))) != 0) {
        return 1;
    }
    printf("test_libtls_tls: ok\n");
    return 0;
}
