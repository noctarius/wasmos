/* tls_native.c - the TLS client of libtls.wlp on mbedTLS 3.6: the native side
 * of the session functions libtls.nlib.yaml bridges (wasmos/tls.h documents
 * each; docs/architecture/41-dynamic-libraries.md, "Native-Backed
 * Libraries").
 *
 * A session is an mbedtls_ssl_context whose transport is two buffers of the
 * library heap: mbedTLS's receive callback reads the ciphertext the caller
 * fed, its send callback appends to the ciphertext the caller drains. Neither
 * blocks: an empty receive buffer is MBEDTLS_ERR_SSL_WANT_READ, a full send
 * buffer MBEDTLS_ERR_SSL_WANT_WRITE, and mbedTLS returns both to the caller
 * with its state kept for the next call. The caller names a session by an id
 * the session table (tls_table.h) maps to its state; no native pointer
 * crosses the bridge.
 *
 * Every session shares one configuration: client, stream transport, TLS 1.2
 * to 1.3, MBEDTLS_SSL_VERIFY_REQUIRED against the process's trust store, and
 * randomness from the PSA external RNG (crypto_native.c). */
#include <string.h>

#include "libtls_internal.h"
#include "libtls_native.h"
#include "tls_status.h"
#include "tls_table.h"
#include "mbedtls/platform_util.h"
#include "mbedtls/psa_util.h"
#include "mbedtls/ssl.h"
#include "mbedtls/x509_crt.h"
#include "wasmos/tls.h"
#include "wasmos_status.h"

/* What libtls_tls_info reports. */
#define TLS_INFO_VERSION 1u
#define TLS_INFO_CIPHERSUITE 2u

typedef struct {
    mbedtls_ssl_context ssl;
    /* Received ciphertext mbedTLS has not read: [in_head, in_tail) of `in`. */
    uint8_t* in;
    uint32_t in_head;
    uint32_t in_tail;
    /* Ciphertext mbedTLS wrote that the caller has not drained:
     * [out_head, out_tail) of `out`. */
    uint8_t* out;
    uint32_t out_head;
    uint32_t out_tail;
    /* The caller fed the end of the transport (an empty feed). */
    int eof;
    /* The code that ended the session, 0 while it runs. */
    int32_t error;
    /* This side's close_notify was asked for (closing) and is queued whole
     * (close_sent): writes answer CLOSED from the first, close_notify from
     * the second. */
    int closing;
    int close_sent;
    /* The IPv4 address the session was opened for, in network order, when
     * the host is an address literal (is_ip): the certificate must name it in
     * an iPAddress subjectAltName (RFC 5280, 4.2.1.6). */
    int is_ip;
    uint8_t ip[4];
} tls_session_t;

/* The configuration every session uses, set up by the first call that needs
 * it, and the trust store it verifies against: the first certificate lies
 * here, the rest of the chain in the library heap. A certificate added by
 * libtls_trust_der_nocopy points at DER outside the heap: the keyring's CA
 * store, mapped read-only for the life of the process. */
static mbedtls_ssl_config g_conf;
static mbedtls_x509_crt g_trust;
static int g_conf_ready;
static uint32_t g_trust_count;

static int32_t tls_config(void) {
    if (g_conf_ready) {
        return 0;
    }
    mbedtls_x509_crt_init(&g_trust);
    mbedtls_ssl_config_init(&g_conf);
    int rc = mbedtls_ssl_config_defaults(
        &g_conf, MBEDTLS_SSL_IS_CLIENT, MBEDTLS_SSL_TRANSPORT_STREAM, MBEDTLS_SSL_PRESET_DEFAULT);
    if (rc != 0) {
        mbedtls_ssl_config_free(&g_conf);
        return rc == MBEDTLS_ERR_SSL_ALLOC_FAILED ? WASMOS_ERR_CRYPTO_NO_MEMORY
                                                  : WASMOS_ERR_CRYPTO_FAILED;
    }
    mbedtls_ssl_conf_authmode(&g_conf, MBEDTLS_SSL_VERIFY_REQUIRED);
    mbedtls_ssl_conf_min_tls_version(&g_conf, MBEDTLS_SSL_VERSION_TLS1_2);
    mbedtls_ssl_conf_max_tls_version(&g_conf, MBEDTLS_SSL_VERSION_TLS1_3);
    mbedtls_ssl_conf_rng(&g_conf, mbedtls_psa_get_random, MBEDTLS_PSA_RANDOM_STATE);
    mbedtls_ssl_conf_ca_chain(&g_conf, &g_trust, NULL);
    g_conf_ready = 1;
    return 0;
}

/* Whether `host` is an IPv4 literal: four decimal octets of at most three
 * digits each, separated by dots, each at most 255. Its address goes to
 * `ip` in network order. */
static int tls_parse_ipv4(const char* host, uint8_t ip[4]) {
    for (int part = 0; part < 4; ++part) {
        uint32_t value = 0;
        int digits = 0;
        while (*host >= '0' && *host <= '9' && digits < 4) {
            value = value * 10u + (uint32_t)(*host++ - '0');
            ++digits;
        }
        if (digits == 0 || digits > 3 || value > 255u) {
            return 0;
        }
        ip[part] = (uint8_t)value;
        if (part < 3 && *host++ != '.') {
            return 0;
        }
    }
    return *host == '\0';
}

/* mbedTLS's per-certificate verify callback of a session opened for an IPv4
 * literal: the server's certificate (depth 0) must carry an iPAddress
 * subjectAltName equal to the address, else the chain fails with
 * MBEDTLS_X509_BADCERT_CN_MISMATCH -- the flag mbedTLS's own name check
 * sets, which such a session turns off (mbedtls_ssl_set_hostname(NULL)) so
 * that no SNI carries the address. */
static int tls_verify_ip(void* ctx, mbedtls_x509_crt* crt, int depth, uint32_t* flags) {
    const tls_session_t* s = ctx;
    if (depth != 0) {
        return 0;
    }
    int match = 0;
    for (const mbedtls_x509_sequence* cur = &crt->subject_alt_names; cur != NULL && !match;
         cur = cur->next) {
        mbedtls_x509_subject_alternative_name san;
        if (cur->buf.p == NULL || mbedtls_x509_parse_subject_alt_name(&cur->buf, &san) != 0) {
            continue;
        }
        match = san.type == MBEDTLS_X509_SAN_IP_ADDRESS && san.san.unstructured_name.len == 4u &&
                memcmp(san.san.unstructured_name.p, s->ip, 4u) == 0;
        mbedtls_x509_free_subject_alt_name(&san);
    }
    if (!match) {
        *flags |= MBEDTLS_X509_BADCERT_CN_MISMATCH;
    }
    return 0;
}

/* The session id `id` names, or NULL. */
static tls_session_t* tls_lookup(int32_t id) {
    return tls_table_lookup(id);
}

/* mbedTLS's send callback: appends to the outgoing buffer, moving what the
 * caller has not drained to its start when the end is reached. */
static int tls_bio_send(void* ctx, const unsigned char* buf, size_t len) {
    tls_session_t* s = ctx;
    if (s->out_head > 0u && WASMOS_TLS_BUFFER - s->out_tail < len) {
        memmove(s->out, s->out + s->out_head, s->out_tail - s->out_head);
        s->out_tail -= s->out_head;
        s->out_head = 0;
    }
    size_t room = WASMOS_TLS_BUFFER - s->out_tail;
    size_t n = len < room ? len : room;
    if (n == 0u) {
        return MBEDTLS_ERR_SSL_WANT_WRITE;
    }
    memcpy(s->out + s->out_tail, buf, n);
    s->out_tail += (uint32_t)n;
    return (int)n;
}

/* mbedTLS's receive callback: takes from the ciphertext fed; 0 (the end of
 * the transport) once the caller fed the end and everything before it was
 * read. */
static int tls_bio_recv(void* ctx, unsigned char* buf, size_t len) {
    tls_session_t* s = ctx;
    size_t avail = s->in_tail - s->in_head;
    if (avail == 0u) {
        return s->eof ? 0 : MBEDTLS_ERR_SSL_WANT_READ;
    }
    size_t n = len < avail ? len : avail;
    memcpy(buf, s->in + s->in_head, n);
    s->in_head += (uint32_t)n;
    if (s->in_head == s->in_tail) {
        s->in_head = 0;
        s->in_tail = 0;
    }
    return (int)n;
}

/* The packed code of mbedTLS result `rc` < 0 of a call on session `s`
 * (tls_status_code). Every code but WANT_READ and WANT_WRITE ends the
 * session, so it is latched. */
static int32_t tls_status(tls_session_t* s, int rc) {
    /* The last record mbedTLS read was an alert when the peer sent the one
     * that ended the call; mbedTLS has no accessor for it. */
    int peer_alert = s->ssl.MBEDTLS_PRIVATE(in_msgtype) == MBEDTLS_SSL_MSG_ALERT;
    int32_t code = tls_status_code(
        rc, mbedtls_ssl_get_verify_result(&s->ssl), libtls_entropy_failed, peer_alert);
    if (code != WASMOS_ERR_TLS_WANT_READ && code != WASMOS_ERR_TLS_WANT_WRITE) {
        s->error = code;
    }
    return code;
}

/* The session `id` names, ready for a call that runs mbedTLS: NULL with *rc
 * BAD_SESSION, or the latched code of a session that has ended. */
static tls_session_t* tls_enter(int32_t id, int32_t* rc) {
    tls_session_t* s = tls_lookup(id);
    if (s == NULL) {
        *rc = WASMOS_ERR_TLS_BAD_SESSION;
        return NULL;
    }
    if (s->error != 0) {
        *rc = s->error;
        return NULL;
    }
    libtls_entropy_failed = 0;
    *rc = 0;
    return s;
}

int32_t libtls_trust_pem(const void* pem, uint32_t pem_len) {
    if (pem == NULL || pem_len == 0u) {
        return WASMOS_ERR_CRYPTO_BAD_ARGS;
    }
    int32_t rc = tls_config();
    if (rc != 0) {
        return rc;
    }
    /* mbedtls_x509_crt_parse takes PEM only when the buffer's last byte is
     * its NUL terminator, which caller memory need not have. */
    uint8_t* copy = wasmos_nbridge_malloc((size_t)pem_len + 1u);
    if (copy == NULL) {
        return WASMOS_ERR_CRYPTO_NO_MEMORY;
    }
    memcpy(copy, pem, pem_len);
    copy[pem_len] = 0;
    uint32_t before = 0;
    for (const mbedtls_x509_crt* c = &g_trust; c != NULL && c->raw.len > 0u; c = c->next) {
        ++before;
    }
    /* A bundle's certificates parse one by one: the call skips a certificate
     * that does not parse -- the general trust store holds roots of
     * algorithms this configuration leaves out -- and answers how many it
     * skipped, so each parsed one is kept. This is the filtering net-stack's
     * net_stack_filter_ca_pem does for lwIP's loader, which refuses a bundle
     * with any failure. */
    int parsed = mbedtls_x509_crt_parse(&g_trust, copy, (size_t)pem_len + 1u);
    if (parsed < 0 && parsed != MBEDTLS_ERR_X509_ALLOC_FAILED) {
        /* Bytes without a PEM header are taken as DER, which the call above
         * read with the terminator appended: one DER certificate, exactly. */
        parsed = mbedtls_x509_crt_parse_der(&g_trust, copy, pem_len);
    }
    mbedtls_platform_zeroize(copy, (size_t)pem_len + 1u);
    wasmos_nbridge_free(copy);
    uint32_t after = 0;
    for (const mbedtls_x509_crt* c = &g_trust; c != NULL && c->raw.len > 0u; c = c->next) {
        ++after;
    }
    g_trust_count = after;
    if (parsed == MBEDTLS_ERR_X509_ALLOC_FAILED) {
        return WASMOS_ERR_CRYPTO_NO_MEMORY;
    }
    return after > before ? (int32_t)(after - before) : WASMOS_ERR_TLS_NO_TRUST;
}

int32_t libtls_trust_der_nocopy(const void* der, uint32_t der_len) {
    if (der == NULL || der_len == 0u) {
        return WASMOS_ERR_CRYPTO_BAD_ARGS;
    }
    int32_t rc = tls_config();
    if (rc != 0) {
        return rc;
    }
    /* The certificate keeps pointing at `der` (raw.p): the caller's bytes
     * stay mapped and unchanged as long as the trust store lives. A
     * certificate that does not parse leaves the store as it was. */
    int parsed = mbedtls_x509_crt_parse_der_nocopy(&g_trust, der, der_len);
    if (parsed == MBEDTLS_ERR_X509_ALLOC_FAILED) {
        return WASMOS_ERR_CRYPTO_NO_MEMORY;
    }
    if (parsed != 0) {
        return WASMOS_ERR_TLS_NO_TRUST;
    }
    ++g_trust_count;
    return 1;
}

int32_t libtls_tls_open(const void* host, uint32_t host_len) {
    char name[WASMOS_TLS_HOST_MAX + 1u];
    if (host == NULL || host_len == 0u || host_len > WASMOS_TLS_HOST_MAX) {
        return WASMOS_ERR_CRYPTO_BAD_ARGS;
    }
    memcpy(name, host, host_len);
    name[host_len] = '\0';
    if (strlen(name) != host_len) {
        return WASMOS_ERR_CRYPTO_BAD_ARGS;
    }
    for (uint32_t i = 0; i < host_len; ++i) {
        if (name[i] == ':') {
            return WASMOS_ERR_CRYPTO_BAD_ARGS;
        }
    }
    int32_t rc = tls_config();
    if (rc != 0) {
        return rc;
    }
    if (g_trust_count == 0u) {
        return WASMOS_ERR_TLS_NO_TRUST;
    }
    tls_session_t* s = wasmos_nbridge_calloc(1u, sizeof(*s));
    if (s == NULL) {
        return WASMOS_ERR_CRYPTO_NO_MEMORY;
    }
    mbedtls_ssl_init(&s->ssl);
    s->in = wasmos_nbridge_malloc(WASMOS_TLS_BUFFER);
    s->out = wasmos_nbridge_malloc(WASMOS_TLS_BUFFER);
    libtls_entropy_failed = 0;
    int ssl_rc = 0;
    if (s->in == NULL || s->out == NULL) {
        rc = WASMOS_ERR_CRYPTO_NO_MEMORY;
    } else if ((ssl_rc = mbedtls_ssl_setup(&s->ssl, &g_conf)) != 0 ||
               (s->is_ip = tls_parse_ipv4(name, s->ip),
                ssl_rc = mbedtls_ssl_set_hostname(&s->ssl, s->is_ip ? NULL : name)) != 0) {
        rc = ssl_rc == MBEDTLS_ERR_SSL_ALLOC_FAILED     ? WASMOS_ERR_CRYPTO_NO_MEMORY
             : ssl_rc == MBEDTLS_ERR_SSL_BAD_INPUT_DATA ? WASMOS_ERR_CRYPTO_BAD_ARGS
                                                        : WASMOS_ERR_CRYPTO_FAILED;
    } else {
        mbedtls_ssl_set_bio(&s->ssl, s, tls_bio_send, tls_bio_recv, NULL);
        if (s->is_ip) {
            mbedtls_ssl_set_verify(&s->ssl, tls_verify_ip, s);
        }
        rc = tls_table_take(s);
    }
    if (rc < 0) {
        mbedtls_ssl_free(&s->ssl);
        wasmos_nbridge_free(s->in);
        wasmos_nbridge_free(s->out);
        wasmos_nbridge_free(s);
    }
    return rc;
}

int32_t libtls_tls_free(int32_t session) {
    tls_session_t* s = tls_table_release(session);
    if (s == NULL) {
        return WASMOS_ERR_TLS_BAD_SESSION;
    }
    mbedtls_ssl_free(&s->ssl);
    mbedtls_platform_zeroize(s->in, WASMOS_TLS_BUFFER);
    mbedtls_platform_zeroize(s->out, WASMOS_TLS_BUFFER);
    wasmos_nbridge_free(s->in);
    wasmos_nbridge_free(s->out);
    mbedtls_platform_zeroize(s, sizeof(*s));
    wasmos_nbridge_free(s);
    return 0;
}

int32_t libtls_tls_feed(int32_t session, const void* in, uint32_t in_len) {
    tls_session_t* s = tls_lookup(session);
    if (s == NULL) {
        return WASMOS_ERR_TLS_BAD_SESSION;
    }
    if (in == NULL && in_len != 0u) {
        return WASMOS_ERR_CRYPTO_BAD_ARGS;
    }
    if (in_len == 0u) {
        s->eof = 1;
        return 0;
    }
    if (s->eof) {
        /* Nothing follows the end of the transport. */
        return WASMOS_ERR_CRYPTO_BAD_ARGS;
    }
    if (s->in_head > 0u) {
        memmove(s->in, s->in + s->in_head, s->in_tail - s->in_head);
        s->in_tail -= s->in_head;
        s->in_head = 0;
    }
    uint32_t room = WASMOS_TLS_BUFFER - s->in_tail;
    uint32_t n = in_len < room ? in_len : room;
    memcpy(s->in + s->in_tail, in, n);
    s->in_tail += n;
    return (int32_t)n;
}

int32_t libtls_tls_drain(int32_t session, void* out, uint32_t out_cap) {
    tls_session_t* s = tls_lookup(session);
    if (s == NULL) {
        return WASMOS_ERR_TLS_BAD_SESSION;
    }
    if (out == NULL && out_cap != 0u) {
        return WASMOS_ERR_CRYPTO_BAD_ARGS;
    }
    uint32_t avail = s->out_tail - s->out_head;
    uint32_t n = out_cap < avail ? out_cap : avail;
    if (n > 0u) {
        memcpy(out, s->out + s->out_head, n);
        s->out_head += n;
    }
    if (s->out_head == s->out_tail) {
        s->out_head = 0;
        s->out_tail = 0;
    }
    return (int32_t)n;
}

int32_t libtls_tls_pending(int32_t session) {
    tls_session_t* s = tls_lookup(session);
    return s == NULL ? WASMOS_ERR_TLS_BAD_SESSION : (int32_t)(s->out_tail - s->out_head);
}

int32_t libtls_tls_handshake(int32_t session) {
    int32_t rc;
    tls_session_t* s = tls_enter(session, &rc);
    if (s == NULL) {
        return rc;
    }
    int ssl_rc = mbedtls_ssl_handshake(&s->ssl);
    return ssl_rc == 0 ? 0 : tls_status(s, ssl_rc);
}

int32_t libtls_tls_read(int32_t session, void* out, uint32_t out_cap) {
    int32_t rc;
    if (out == NULL || out_cap == 0u) {
        return tls_lookup(session) ? WASMOS_ERR_CRYPTO_BAD_ARGS : WASMOS_ERR_TLS_BAD_SESSION;
    }
    tls_session_t* s = tls_enter(session, &rc);
    if (s == NULL) {
        return rc;
    }
    /* mbedtls_ssl_read answers 0 when the transport ended before a
     * close_notify (MBEDTLS_ERR_SSL_CONN_EOF inside it). */
    int ssl_rc = mbedtls_ssl_read(&s->ssl, out, out_cap);
    if (ssl_rc > 0) {
        return ssl_rc;
    }
    return tls_status(s, ssl_rc == 0 ? MBEDTLS_ERR_SSL_CONN_EOF : ssl_rc);
}

int32_t libtls_tls_write(int32_t session, const void* in, uint32_t in_len) {
    int32_t rc;
    if (in == NULL && in_len != 0u) {
        return tls_lookup(session) ? WASMOS_ERR_CRYPTO_BAD_ARGS : WASMOS_ERR_TLS_BAD_SESSION;
    }
    tls_session_t* s = tls_enter(session, &rc);
    if (s == NULL) {
        return rc;
    }
    if (s->closing) {
        return WASMOS_ERR_TLS_CLOSED;
    }
    int ssl_rc = mbedtls_ssl_write(&s->ssl, in, in_len);
    return ssl_rc >= 0 ? ssl_rc : tls_status(s, ssl_rc);
}

int32_t libtls_tls_close_notify(int32_t session) {
    int32_t rc;
    tls_session_t* s = tls_lookup(session);
    /* The peer's close_notify ends the session for reading, not for the
     * answer to it, which is this side's close_notify (RFC 8446, 6.1): the
     * latched CLOSED is lifted for this call and restored after it. */
    int peer_closed = s != NULL && s->error == WASMOS_ERR_TLS_CLOSED;
    if (peer_closed) {
        s->error = 0;
    }
    s = tls_enter(session, &rc);
    if (s == NULL) {
        return rc;
    }
    if (s->close_sent) {
        rc = WASMOS_ERR_TLS_CLOSED;
    } else {
        s->closing = 1;
        int ssl_rc = mbedtls_ssl_close_notify(&s->ssl);
        rc = ssl_rc == 0 ? 0 : tls_status(s, ssl_rc);
        s->close_sent = rc == 0;
    }
    if (peer_closed &&
        (rc == 0 || rc == WASMOS_ERR_TLS_WANT_WRITE || rc == WASMOS_ERR_TLS_CLOSED)) {
        s->error = WASMOS_ERR_TLS_CLOSED;
    }
    return rc;
}

int32_t libtls_tls_info(int32_t session, uint32_t item) {
    tls_session_t* s = tls_lookup(session);
    if (s == NULL) {
        return WASMOS_ERR_TLS_BAD_SESSION;
    }
    if (!mbedtls_ssl_is_handshake_over(&s->ssl)) {
        return 0;
    }
    switch (item) {
    case TLS_INFO_VERSION:
        return (int32_t)mbedtls_ssl_get_version_number(&s->ssl);
    case TLS_INFO_CIPHERSUITE:
        return mbedtls_ssl_get_ciphersuite_id_from_ssl(&s->ssl);
    default:
        return WASMOS_ERR_CRYPTO_BAD_ARGS;
    }
}
