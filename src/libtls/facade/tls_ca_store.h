/* tls_ca_store.h - the check libtls.wlp's system trust load makes of the CA
 * store the keyring wrote into the caller's buffer (wasmos_keyring_ca_store_t,
 * wasmos_driver_abi.h) before it reads a root from it. */
#ifndef WASMOS_LIBTLS_CA_STORE_H
#define WASMOS_LIBTLS_CA_STORE_H

#include <stdint.h>
#include <string.h>

#include "wasmos_driver_abi.h"
#include "wasmos_status.h"

/* Root `i` of the table of a store tls_ca_store_check accepted. */
static inline wasmos_keyring_ca_root_t tls_ca_store_root(const uint8_t* store, uint32_t i) {
    wasmos_keyring_ca_root_t root;
    memcpy(&root,
           store + sizeof(wasmos_keyring_ca_store_t) + i * sizeof(wasmos_keyring_ca_root_t),
           sizeof(root));
    return root;
}

/* Checks the `written` bytes at `store` as a whole: a header of the version
 * this library reads whose size is exactly `written`, a table of `count`
 * entries inside it, and every entry a non-empty run of DER after the table
 * and inside the store. The store is accepted or refused whole, before any
 * root is used. Returns the count of roots, or WASMOS_ERR_TLS_NO_TRUST for a
 * store that is not one. */
static inline int32_t tls_ca_store_check(const uint8_t* store, uint32_t written) {
    const uint32_t table = (uint32_t)sizeof(wasmos_keyring_ca_store_t);
    const uint32_t entry = (uint32_t)sizeof(wasmos_keyring_ca_root_t);
    wasmos_keyring_ca_store_t header;
    if (store == NULL || written < table) {
        return WASMOS_ERR_TLS_NO_TRUST;
    }
    memcpy(&header, store, sizeof(header));
    if (header.version != WASMOS_KEYRING_CA_STORE_VERSION || header.size != written ||
        header.count == 0u || header.count > (written - table) / entry ||
        header.count > (uint32_t)INT32_MAX) {
        return WASMOS_ERR_TLS_NO_TRUST;
    }
    const uint32_t der_from = table + header.count * entry;
    for (uint32_t i = 0; i < header.count; ++i) {
        const wasmos_keyring_ca_root_t root = tls_ca_store_root(store, i);
        if (root.length == 0u || root.offset < der_from || root.offset > written ||
            root.length > written - root.offset) {
            return WASMOS_ERR_TLS_NO_TRUST;
        }
    }
    return (int32_t)header.count;
}

#endif
