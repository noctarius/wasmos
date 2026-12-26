/* tls_facade.c - the TLS client of libtls.wlp (wasmos/tls.h): the wasm side,
 * which calls the session functions libtls.nlib.yaml bridges
 * (abi/generated/nlib/libtls/libtls.h) and loads the system trust store from
 * the keyring on the caller's event loop, into a buffer the caller's process
 * owns. */
#include "wasmos/tls.h"

#include <stdlib.h>
#include <string.h>

#include "libtls.h"
#include "libtls_facade.h"
#include "tls_ca_store.h"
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
#define TRUST_ROOTS 2  /* the keyring is asked for its roots */
#define TRUST_RETRY 3  /* asked again, with a buffer of the size it answered */
#define TRUST_LOADED 4 /* answered from what an earlier load added */

/* The first buffer a load lends the keyring, in bytes: room for the roots of
 * the bundle the build installs with headroom, so one request is the rule.
 * A store larger than TRUST_MAX_CAPACITY is not asked for: the keyring reads
 * a bundle of at most 1 MiB, and its store is never larger than the bundle
 * and a header. */
#define TRUST_FIRST_CAPACITY (192u * 1024u)
#define TRUST_MAX_CAPACITY (2u * 1024u * 1024u)

/* How many roots the trust store took from the keyring: 0 until a load added
 * one, which no later load asks the keyring again for. */
static int32_t g_system_roots;

/* What a load in flight holds besides the caller's record: the keyring's
 * endpoint and the buffer lent it. wasmos_tls_trust_load_t keeps the layout
 * of libtls.wlp's first release, which callers allocate, so the library
 * allocates this beside it: the start allocates it, names it as the record's
 * reply predicate user (load->request.user), and the finish frees it. */
typedef struct {
    wasmos_tls_trust_load_t* load;
    int32_t keyring;   /* the keyring's endpoint, once looked up */
    int32_t buffer;    /* the transfer buffer the roots are written into, -1 for none */
    int32_t grant;     /* the keyring's WRITE borrow on it */
    uint32_t capacity; /* its size in bytes */
} trust_lent_t;

/* The buffer a load's roots are written into: `capacity` bytes the process
 * owns, lent to the keyring WRITE. 0, or the code acquiring or lending failed
 * with (nothing held then). */
static int32_t trust_lend(trust_lent_t* load, uint32_t capacity) {
    load->buffer = wasmos_xfer_buffer_acquire((int32_t)capacity);
    if (load->buffer < 0) {
        const int32_t rc = load->buffer;
        load->buffer = -1;
        return rc;
    }
    load->grant = wasmos_xfer_buffer_borrow(load->keyring, load->buffer, WASMOS_BUFFER_GRANT_WRITE);
    if (load->grant < 0) {
        const int32_t rc = load->grant;
        (void)wasmos_xfer_buffer_release(load->buffer);
        load->buffer = -1;
        return rc;
    }
    load->capacity = capacity;
    return 0;
}

/* Releases a load's buffer, which revokes the keyring's borrow with it, so
 * the load holds no grant afterwards either. */
static void trust_unlend(trust_lent_t* load) {
    if (load != NULL && load->buffer >= 0) {
        (void)wasmos_xfer_buffer_release(load->buffer);
        load->buffer = -1;
        load->grant = -1;
    }
}

/* Sends KEYRING_IPC_CA_ROOTS_REQ for the load's buffer on its record; a send
 * that fails rejects the future itself. */
static int32_t trust_ask(trust_lent_t* load) {
    (void)wasmos_sys_wasm_ipc_future_send(load->load->request.loop,
                                          &load->load->request,
                                          load->keyring,
                                          load->load->reply_endpoint,
                                          KEYRING_IPC_CA_ROOTS_REQ,
                                          load->buffer,
                                          0,
                                          (int32_t)load->capacity,
                                          0,
                                          NULL);
    return WASMOS_SYS_IPC_FUTURE_RESENT;
}

/* The reply predicate of a load's record: the process manager's answer sends
 * the keyring request on the same record, an answer that the buffer is too
 * small sends it again once with one of the size answered, and the keyring's
 * answer with the store written settles it (wasmos/libsys.h,
 * WASMOS_SYS_IPC_FUTURE_RESENT). */
static int32_t trust_reply(void* user, const wasmos_ipc_message_t* reply) {
    trust_lent_t* load = user;
    if (load->load->stage == TRUST_LOOKUP) {
        if (reply->type != SVC_IPC_LOOKUP_RESP || reply->arg0 < 0) {
            return WASMOS_ERR_TLS_NO_TRUST; /* no keyring service is registered */
        }
        /* Any process may register the name "keyring" while the keyring is
         * not running; the keyring's process alone holds keyring.register. An
         * endpoint that is gone by now is a keyring that ended: no trust, as
         * for no keyring at all. */
        const int32_t cap = wasmos_ipc_endpoint_has_cap(reply->arg0, WASMOS_CAP_KEYRING_REGISTER);
        if (cap == WASMOS_NOENT) {
            return WASMOS_ERR_TLS_NO_TRUST;
        }
        if (cap != 1) {
            return WASMOS_ERR_TLS_TRUST_SOURCE;
        }
        load->keyring = reply->arg0;
        const int32_t rc = trust_lend(load, TRUST_FIRST_CAPACITY);
        if (rc != 0) {
            return rc;
        }
        load->load->stage = TRUST_ROOTS;
        return trust_ask(load);
    }
    if (reply->type != KEYRING_IPC_RESP) {
        return reply->type == KEYRING_IPC_ERROR && reply->arg0 < 0 ? reply->arg0
                                                                   : WASMOS_ERR_KEYRING_NO_REPLY;
    }
    const uint32_t written = (uint32_t)reply->arg1;
    const uint32_t size = (uint32_t)reply->arg2;
    if (reply->arg1 > 0 && written == size && written <= load->capacity) {
        return 0;
    }
    if (reply->arg1 == 0 && load->load->stage == TRUST_ROOTS && size > load->capacity &&
        size <= TRUST_MAX_CAPACITY) {
        trust_unlend(load);
        const int32_t rc = trust_lend(load, size);
        if (rc != 0) {
            return rc;
        }
        load->load->stage = TRUST_RETRY;
        return trust_ask(load);
    }
    return WASMOS_ERR_TLS_NO_TRUST; /* a store that does not fit what was lent */
}

wasmos_future_t* wasmos_tls_trust_system_async(wasmos_sys_event_loop_t* loop,
                                               wasmos_tls_trust_load_t* load,
                                               int32_t reply_endpoint) {
    if (loop == NULL || load == NULL || load->stage != TRUST_IDLE || reply_endpoint < 0) {
        return NULL;
    }
    load->reply_endpoint = reply_endpoint;
    if (g_system_roots > 0) {
        wasmos_sys_wasm_ipc_future_init(&load->request, trust_reply, NULL);
        load->stage = TRUST_LOADED;
        (void)wasmos_promise_resolve(&load->request.promise, 0);
        return &load->request.future;
    }
    trust_lent_t* lent = malloc(sizeof(*lent));
    wasmos_sys_wasm_ipc_future_init(&load->request, trust_reply, lent);
    load->stage = TRUST_LOOKUP;
    if (lent == NULL) {
        (void)wasmos_promise_reject(&load->request.promise, WASMOS_ERR_CRYPTO_NO_MEMORY);
        return &load->request.future;
    }
    lent->load = load;
    lent->keyring = -1;
    lent->buffer = -1;
    lent->grant = -1;
    lent->capacity = 0;
    int32_t name[4];
    wasmos_ipc_pack_name16("keyring", name);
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

/* Adds the roots of the `written` bytes of the store in the load's buffer.
 * The keyring's borrow is revoked first, so no request of the keyring writes
 * the buffer afterwards; a grant already inactive is one the kernel revoked
 * when the keyring ended, after its answer, and the store it wrote is whole.
 * The owner's window is mapped only while the roots are added. The header
 * and the table are copied out of it once, checked, and the roots read
 * through that copy: a keyring write already past its access check when the
 * unborrow runs still completes into the buffer, into frames the kernel holds
 * for the copy (docs/architecture/12-dma-transfers.md, xfer_buffer_write),
 * and can then change a root's bytes, never where one is read. The
 * native code reads each root through the facade's view of linear memory
 * (docs/architecture/41-dynamic-libraries.md, "Memory") and copies it into
 * the library heap. Returns the roots added, NO_TRUST for none, or the code
 * the buffer or a call failed with. */
static int32_t trust_system_add(trust_lent_t* load, uint32_t written) {
    int32_t rc = wasmos_xfer_buffer_unborrow(load->grant);
    if (rc != 0 && rc != WASMOS_ERR_XFER_BUFFER_INACTIVE_BORROW) {
        return rc;
    }
    load->grant = -1;
    const int32_t at = wasmos_xfer_buffer_map(load->buffer);
    if (at < 0) {
        return at;
    }
    const uint8_t* store = (const uint8_t*)(uintptr_t)at;
    wasmos_keyring_ca_store_t header;
    wasmos_keyring_ca_root_t* roots = NULL;
    int32_t count = tls_ca_store_header(store, written, &header);
    if (count > 0) {
        roots = malloc((size_t)count * sizeof(*roots));
        if (roots == NULL) {
            count = WASMOS_ERR_CRYPTO_NO_MEMORY;
        } else {
            memcpy(roots, store + sizeof(header), (size_t)count * sizeof(*roots));
            rc = tls_ca_store_check_table(roots, (uint32_t)count, written);
            count = rc != 0 ? rc : count;
        }
    }
    int32_t added = 0;
    rc = 0;
    for (int32_t i = 0; i < count && rc == 0; ++i) {
        int32_t value = 0;
        const int32_t one = libtls_answer(
            libtls_trust_der(store + roots[i].offset, roots[i].length, &value), value);
        if (one > 0) {
            added += one;
        } else if (one != WASMOS_ERR_TLS_NO_TRUST) {
            rc = one;
        }
    }
    free(roots);
    (void)wasmos_xfer_buffer_unmap(load->buffer);
    if (count < 0) {
        return count;
    }
    if (rc != 0) {
        return rc;
    }
    if (added == 0) {
        return WASMOS_ERR_TLS_NO_TRUST;
    }
    g_system_roots = added;
    return added;
}

int32_t wasmos_tls_trust_system_finish(wasmos_tls_trust_load_t* load) {
    int32_t status = 0;
    uintptr_t value = 0;
    if (load == NULL || load->stage == TRUST_IDLE) {
        return WASMOS_ERR_CRYPTO_BAD_ARGS;
    }
    if (!wasmos_future_poll(&load->request.future, &status, &value)) {
        /* Not settled: the request stays in flight. */
        return WASMOS_ERR_TLS_PENDING;
    }
    const int32_t stage = load->stage;
    trust_lent_t* lent = load->request.user;
    load->stage = TRUST_IDLE;
    int32_t rc;
    if (g_system_roots > 0) {
        rc = g_system_roots; /* this load, or another that finished first */
    } else if (stage == TRUST_LOADED) {
        rc = WASMOS_ERR_TLS_NO_TRUST;
    } else if (status == WASMOS_ERR_KEYRING_NO_CA_ROOTS ||
               (stage != TRUST_LOOKUP && status == WASMOS_PEER_GONE)) {
        rc = WASMOS_ERR_TLS_NO_TRUST; /* the keyring holds no root, or has ended */
    } else if (status != 0) {
        rc = status;
    } else if ((rc = libtls_ready()) == 0) {
        rc = trust_system_add(lent,
                              (uint32_t)wasmos_sys_wasm_ipc_future_reply(&load->request)->arg1);
    }
    trust_unlend(lent);
    free(lent);
    load->request.user = NULL;
    return rc;
}

void wasmos_tls_trust_system_cancel(wasmos_tls_trust_load_t* load) {
    if (load == NULL || load->stage == TRUST_IDLE) {
        return;
    }
    trust_lent_t* lent = load->request.user;
    /* The record stops tracking the answer before what it names is freed, so
     * trust_reply never runs again for it: a late answer goes to the loop's
     * handler for its type, or to its default handler when none is
     * registered (wasmos/libsys.h, wasmos_sys_wasm_ipc_future_cancel). A
     * record whose future settled already keeps its result. */
    wasmos_sys_wasm_ipc_future_cancel(&load->request, WASMOS_ERR_TLS_CANCELLED);
    load->request.user = NULL;
    load->stage = TRUST_IDLE;
    if (lent == NULL) {
        return; /* answered from an earlier load, or the record was never allocated */
    }
    /* The keyring's borrow is taken back before the buffer goes. An unborrow
     * refused as WASMOS_ERR_XFER_BUFFER_INACTIVE_BORROW names a grant the
     * kernel revoked when the keyring ended; the release revokes any borrow
     * still on the buffer in every case (docs/architecture/12-dma-transfers.md,
     * "release"). */
    if (lent->grant >= 0) {
        (void)wasmos_xfer_buffer_unborrow(lent->grant);
        lent->grant = -1;
    }
    trust_unlend(lent);
    free(lent);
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
