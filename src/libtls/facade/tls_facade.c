/* tls_facade.c - the TLS client of libtls.wlp (wasmos/tls.h): the wasm side,
 * which calls the session functions libtls.nlib.yaml bridges
 * (abi/generated/nlib/libtls/libtls.h) and loads the system trust store from
 * the keyring on the caller's event loop. */
#include "wasmos/tls.h"

#include <string.h>

#include "libtls.h"
#include "libtls_facade.h"
#include "wasmos/api.h"
#include "wasmos/ipc.h"
#include "wasmos/startup.h"
#include "wasmos_driver_abi.h"
#include "wasmos_opcodes.h"
#include "wasmos_status.h"

/* libtls_tls_info's items (tls_native.c). */
#define TLS_INFO_VERSION 1u
#define TLS_INFO_CIPHERSUITE 2u

int32_t wasmos_tls_trust_pem(const void* pem, uint32_t len) {
    int32_t value = 0;
    int32_t rc = libtls_ready();
    return rc ? rc : libtls_answer(libtls_trust_pem(pem, len, &value), value);
}

/* The stages of a system trust load (wasmos_tls_trust_load_t.stage). */
#define TRUST_IDLE 0
#define TRUST_LOOKUP 1 /* the process manager is asked for the keyring's endpoint */
#define TRUST_ROOTS 2  /* the keyring is asked for its CA store */
#define TRUST_LOADED 3 /* answered from the store this process mapped already */

/* The keyring's CA store in this process: whether it is mapped, and how many
 * of its roots the trust store took. The window and the certificates that
 * point into it stay for the life of the process; a process holds one borrow
 * on the store, so it is not asked for again. */
static int g_system_mapped;
static int32_t g_system_roots;

/* The reply predicate of a load's record: the process manager's answer sends
 * the keyring request on the same record, and the keyring's answer settles
 * it (wasmos/libsys.h, WASMOS_SYS_IPC_FUTURE_RESENT). */
static int32_t trust_reply(void* user, const wasmos_ipc_message_t* reply) {
    wasmos_tls_trust_load_t* load = user;
    if (load->stage == TRUST_LOOKUP) {
        if (reply->type != SVC_IPC_LOOKUP_RESP || reply->arg0 < 0) {
            return WASMOS_ERR_TLS_NO_TRUST; /* no keyring service is registered */
        }
        const int32_t keyring = reply->arg0;
        load->stage = TRUST_ROOTS;
        /* A send that fails rejects the future itself. */
        (void)wasmos_sys_wasm_ipc_future_send(load->request.loop,
                                              &load->request,
                                              keyring,
                                              load->reply_endpoint,
                                              KEYRING_IPC_CA_ROOTS_REQ,
                                              0,
                                              0,
                                              0,
                                              0,
                                              NULL);
        return WASMOS_SYS_IPC_FUTURE_RESENT;
    }
    if (reply->type == KEYRING_IPC_RESP) {
        return 0;
    }
    return reply->type == KEYRING_IPC_ERROR && reply->arg0 < 0 ? reply->arg0
                                                               : WASMOS_ERR_KEYRING_NO_REPLY;
}

wasmos_future_t* wasmos_tls_trust_system_async(wasmos_sys_event_loop_t* loop,
                                               wasmos_tls_trust_load_t* load,
                                               int32_t reply_endpoint) {
    if (loop == NULL || load == NULL || load->stage != TRUST_IDLE || reply_endpoint < 0) {
        return NULL;
    }
    wasmos_sys_wasm_ipc_future_init(&load->request, trust_reply, load);
    load->reply_endpoint = reply_endpoint;
    if (g_system_mapped) {
        load->stage = TRUST_LOADED;
        (void)wasmos_promise_resolve(&load->request.promise, 0);
        return &load->request.future;
    }
    int32_t name[4];
    wasmos_ipc_pack_name16("keyring", name);
    load->stage = TRUST_LOOKUP;
    return wasmos_sys_wasm_ipc_future_send(loop,
                                           &load->request,
                                           wasmos_startup_proc_endpoint(),
                                           reply_endpoint,
                                           SVC_IPC_LOOKUP_REQ,
                                           name[0],
                                           name[1],
                                           name[2],
                                           name[3],
                                           NULL);
}

/* Maps the keyring's CA store, `size` bytes behind READ borrow `borrow`,
 * read-only into linear memory and adds every root of its table
 * (wasmos_keyring_ca_store_t) to the trust store where it lies. The native
 * code reads the window through the facade's view of linear memory
 * (docs/architecture/41-dynamic-libraries.md, "Memory"), which each call
 * extends over the root it is given. A root that lies outside the store or
 * does not parse is skipped. Returns the roots added, NO_TRUST for none, or
 * the code the mapping or a call failed with. */
static int32_t trust_system_add(int32_t borrow, uint32_t size) {
    const int32_t at = wasmos_xfer_buffer_map_borrow(borrow, WASMOS_BUFFER_GRANT_READ);
    if (at < 0) {
        return at;
    }
    g_system_mapped = 1;
    const uint8_t* store = (const uint8_t*)(uintptr_t)at;
    wasmos_keyring_ca_store_t header;
    if (size < sizeof(header)) {
        return WASMOS_ERR_TLS_NO_TRUST;
    }
    memcpy(&header, store, sizeof(header));
    const uint32_t table = (uint32_t)sizeof(header);
    if (header.version != WASMOS_KEYRING_CA_STORE_VERSION || header.size > size ||
        header.size < table ||
        header.count > (header.size - table) / (uint32_t)sizeof(wasmos_keyring_ca_root_t)) {
        return WASMOS_ERR_TLS_NO_TRUST;
    }
    const uint32_t der_from = table + header.count * (uint32_t)sizeof(wasmos_keyring_ca_root_t);
    for (uint32_t i = 0; i < header.count; ++i) {
        wasmos_keyring_ca_root_t root;
        memcpy(&root, store + table + i * (uint32_t)sizeof(root), sizeof(root));
        if (root.length == 0u || root.offset < der_from || root.offset > header.size ||
            root.length > header.size - root.offset) {
            continue;
        }
        int32_t value = 0;
        const int32_t rc =
            libtls_answer(libtls_trust_der_nocopy(store + root.offset, root.length, &value), value);
        if (rc > 0) {
            g_system_roots += rc;
        } else if (rc != WASMOS_ERR_TLS_NO_TRUST) {
            return rc;
        }
    }
    return g_system_roots > 0 ? g_system_roots : WASMOS_ERR_TLS_NO_TRUST;
}

int32_t wasmos_tls_trust_system_finish(wasmos_tls_trust_load_t* load) {
    int32_t status = 0;
    uintptr_t value = 0;
    if (load == NULL || load->stage == TRUST_IDLE ||
        !wasmos_future_poll(&load->request.future, &status, &value)) {
        /* Not settled: the request stays in flight. */
        return WASMOS_ERR_CRYPTO_BAD_ARGS;
    }
    const int32_t stage = load->stage;
    load->stage = TRUST_IDLE;
    if (stage == TRUST_LOADED) {
        return g_system_roots > 0 ? g_system_roots : WASMOS_ERR_TLS_NO_TRUST;
    }
    if (status == WASMOS_ERR_KEYRING_NO_CA_ROOTS ||
        (stage == TRUST_ROOTS && status == WASMOS_PEER_GONE)) {
        /* The keyring holds no root, or has ended. */
        return WASMOS_ERR_TLS_NO_TRUST;
    }
    if (status != 0) {
        return status;
    }
    const int32_t rc = libtls_ready();
    if (rc != 0) {
        return rc;
    }
    const wasmos_ipc_message_t* reply = wasmos_sys_wasm_ipc_future_reply(&load->request);
    return trust_system_add(reply->arg1, (uint32_t)reply->arg2);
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
