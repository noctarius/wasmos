/* tls_facade.c - the TLS client of libtls.wlp (wasmos/tls.h): the wasm side,
 * which calls the session functions libtls.nlib.yaml bridges
 * (abi/generated/nlib/libtls/libtls.h) and reads the system trust store. */
#include "wasmos/tls.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "libtls.h"
#include "libtls_facade.h"
#include "wasmos_status.h"

/* libtls_tls_info's items (tls_native.c). */
#define TLS_INFO_VERSION 1u
#define TLS_INFO_CIPHERSUITE 2u

int32_t wasmos_tls_trust_pem(const void* pem, uint32_t len) {
    int32_t value = 0;
    int32_t rc = libtls_ready();
    return rc ? rc : libtls_answer(libtls_trust_pem(pem, len, &value), value);
}

int32_t wasmos_tls_trust_system(void) {
    FILE* f = fopen(WASMOS_TLS_SYSTEM_TRUST, "rb");
    if (f == NULL) {
        return WASMOS_ERR_TLS_NO_TRUST;
    }
    /* The bundle's size is not known ahead: read it into a block that
     * doubles as it fills. */
    uint32_t cap = 64u * 1024u;
    uint32_t len = 0;
    uint8_t* pem = malloc(cap);
    int32_t rc = 0;
    while (pem != NULL) {
        size_t n = fread(pem + len, 1u, cap - len, f);
        len += (uint32_t)n;
        if (len < cap) {
            break;
        }
        uint8_t* grown = realloc(pem, (size_t)cap * 2u);
        if (grown == NULL) {
            free(pem);
            pem = NULL;
            break;
        }
        pem = grown;
        cap *= 2u;
    }
    if (pem == NULL) {
        rc = WASMOS_ERR_CRYPTO_NO_MEMORY;
    } else if (ferror(f) || len == 0u) {
        rc = WASMOS_ERR_TLS_NO_TRUST;
    } else {
        rc = wasmos_tls_trust_pem(pem, len);
    }
    fclose(f);
    free(pem);
    return rc;
}

int32_t wasmos_tls_client(const char* host) {
    int32_t value = 0;
    int32_t rc = libtls_ready();
    if (rc != 0) {
        return rc;
    }
    if (host == NULL) {
        return WASMOS_ERR_CRYPTO_BAD_ARGS;
    }
    size_t len = strlen(host);
    if (len == 0u || len > WASMOS_TLS_HOST_MAX) {
        return WASMOS_ERR_CRYPTO_BAD_ARGS;
    }
    return libtls_answer(libtls_tls_open(host, (uint32_t)len, &value), value);
}

int32_t wasmos_tls_free(int32_t tls) {
    int32_t value = 0;
    return libtls_answer(libtls_tls_free(tls, &value), value);
}

int32_t wasmos_tls_feed(int32_t tls, const void* in, uint32_t len) {
    int32_t value = 0;
    return libtls_answer(libtls_tls_feed(tls, in, len, &value), value);
}

int32_t wasmos_tls_drain(int32_t tls, void* out, uint32_t cap) {
    int32_t value = 0;
    return libtls_answer(libtls_tls_drain(tls, out, cap, &value), value);
}

int32_t wasmos_tls_pending(int32_t tls) {
    int32_t value = 0;
    return libtls_answer(libtls_tls_pending(tls, &value), value);
}

int32_t wasmos_tls_handshake(int32_t tls) {
    int32_t value = 0;
    return libtls_answer(libtls_tls_handshake(tls, &value), value);
}

int32_t wasmos_tls_read(int32_t tls, void* out, uint32_t cap) {
    int32_t value = 0;
    return libtls_answer(libtls_tls_read(tls, out, cap, &value), value);
}

int32_t wasmos_tls_write(int32_t tls, const void* in, uint32_t len) {
    int32_t value = 0;
    return libtls_answer(libtls_tls_write(tls, in, len, &value), value);
}

int32_t wasmos_tls_close_notify(int32_t tls) {
    int32_t value = 0;
    return libtls_answer(libtls_tls_close_notify(tls, &value), value);
}

int32_t wasmos_tls_version(int32_t tls) {
    int32_t value = 0;
    return libtls_answer(libtls_tls_info(tls, TLS_INFO_VERSION, &value), value);
}

int32_t wasmos_tls_ciphersuite(int32_t tls) {
    int32_t value = 0;
    return libtls_answer(libtls_tls_info(tls, TLS_INFO_CIPHERSUITE, &value), value);
}
