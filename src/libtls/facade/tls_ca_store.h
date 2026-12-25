/* tls_ca_store.h - the checks libtls.wlp's system trust load makes of the CA
 * store the keyring wrote into the caller's buffer (wasmos_keyring_ca_store_t,
 * wasmos_driver_abi.h) before it reads a root from it. The header and the
 * table are checked as copies taken once, and the roots are read through the
 * checked copy of the table, so what is checked is what is used. */
#ifndef WASMOS_LIBTLS_CA_STORE_H
#define WASMOS_LIBTLS_CA_STORE_H

#include <stdint.h>
#include <string.h>

#include "wasmos_driver_abi.h"
#include "wasmos_status.h"

/* Copies the header of the `written` bytes at `store` into `header` and
 * checks it: the version this library reads, a size of exactly `written`, and
 * a table of `count` entries, at least one, inside it. Returns the count, or
 * WASMOS_ERR_TLS_NO_TRUST for a store that is not one. */
static inline int32_t tls_ca_store_header(const uint8_t* store, uint32_t written,
                                          wasmos_keyring_ca_store_t* header) {
    const uint32_t table = (uint32_t)sizeof(wasmos_keyring_ca_store_t);
    const uint32_t entry = (uint32_t)sizeof(wasmos_keyring_ca_root_t);
    if (store == NULL || header == NULL || written < table) {
        return WASMOS_ERR_TLS_NO_TRUST;
    }
    memcpy(header, store, sizeof(*header));
    if (header->version != WASMOS_KEYRING_CA_STORE_VERSION || header->size != written ||
        header->count == 0u || header->count > (written - table) / entry ||
        header->count > (uint32_t)INT32_MAX) {
        return WASMOS_ERR_TLS_NO_TRUST;
    }
    return (int32_t)header->count;
}

/* Checks `count` table entries already copied out of a store of `written`
 * bytes whose header tls_ca_store_header accepted: every entry a non-empty
 * run of DER after the table and inside the store. The store is accepted or
 * refused whole, before any root is used. Returns 0, or
 * WASMOS_ERR_TLS_NO_TRUST. */
static inline int32_t tls_ca_store_check_table(const wasmos_keyring_ca_root_t* roots,
                                               uint32_t count, uint32_t written) {
    const uint32_t der_from = (uint32_t)sizeof(wasmos_keyring_ca_store_t) +
                              count * (uint32_t)sizeof(wasmos_keyring_ca_root_t);
    for (uint32_t i = 0; i < count; ++i) {
        if (roots[i].length == 0u || roots[i].offset < der_from || roots[i].offset > written ||
            roots[i].length > written - roots[i].offset) {
            return WASMOS_ERR_TLS_NO_TRUST;
        }
    }
    return 0;
}

#endif
