#ifndef WASMOS_LIBTLS_TLS_STATUS_H
#define WASMOS_LIBTLS_TLS_STATUS_H

/* tls_status.h - the packed code (abi/errors.yaml, domains tls and crypto)
 * of an mbedTLS result of libtls.wlp's TLS client (wasmos/tls.h). */

#include <stdint.h>

/* The code of mbedTLS result `rc` < 0 of a session call:
 *   verify_flags    the chain verification's MBEDTLS_X509_BADCERT_* flags
 *                   (mbedtls_ssl_get_verify_result);
 *   entropy_failed  the randomness callback failed during the call;
 *   peer_alert      the record that ended the call was the peer's alert. */
int32_t tls_status_code(int rc, uint32_t verify_flags, int entropy_failed, int peer_alert);

#endif
