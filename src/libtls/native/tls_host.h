#ifndef WASMOS_LIBTLS_TLS_HOST_H
#define WASMOS_LIBTLS_TLS_HOST_H

/* tls_host.h - the host a session of libtls.wlp's TLS client (wasmos/tls.h)
 * is opened for: a DNS name, or an IPv4 literal whose address the server's
 * certificate must carry (tls_native.c). */

#include <stdint.h>

/* Whether `host` is an IPv4 literal: four decimal octets of at most three
 * digits each, separated by dots, each at most 255 and none with a leading
 * zero (which some parsers read as octal; mbedTLS's x509_inet_pton_ipv4
 * refuses it too). Its address goes to `ip` in network order. A host that is
 * not one is a DNS name. */
int tls_host_ipv4(const char* host, uint8_t ip[4]);

#endif
