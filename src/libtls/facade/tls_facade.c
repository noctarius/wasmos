/* tls_facade.c - the TLS client of libtls.wlp (wasmos/tls.h): the wasm side,
 * which calls the session functions libtls.nlib.yaml bridges
 * (abi/generated/nlib/libtls/libtls.h) and reads the system trust store
 * through fs-manager on the caller's event loop. */
#include "wasmos/tls.h"

#include <stdlib.h>
#include <string.h>

#include "libtls.h"
#include "libtls_facade.h"
#include "wasmos/api.h"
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

wasmos_future_t* wasmos_tls_trust_system_async(wasmos_sys_event_loop_t* loop,
                                               wasmos_tls_trust_load_t* load,
                                               int32_t reply_endpoint) {
    static const char path[] = WASMOS_TLS_SYSTEM_TRUST;
    const int32_t path_len = (int32_t)(sizeof(path) - 1u);
    if (loop == NULL || load == NULL || load->buffer_id > 0) {
        return NULL;
    }
    const int32_t fs_endpoint = wasmos_fs_endpoint();
    if (fs_endpoint < 0 || reply_endpoint < 0) {
        return NULL;
    }
    /* TODO(#1049): every process reads the whole bundle through fs-manager and
     * parses it itself, until keyring publishes the CA roots as a read-only
     * shared store that a process maps and parses in place. */
    /* The exchange is this process's request, so this process owns the
     * buffer: it lends fs-manager read and write over it, the path goes in
     * and the bundle comes back in the same object, fs-manager returns its
     * grant before it answers, and wasmos_tls_trust_system_finish releases it
     * (docs/architecture/12-dma-transfers.md, "The object / owner / borrow
     * model"). */
    const int32_t bid = wasmos_xfer_buffer_acquire((int32_t)WASMOS_TLS_TRUST_LOAD_CAP);
    if (bid < 0) {
        return NULL;
    }
    int32_t grant = -1;
    if (wasmos_xfer_buffer_write(bid, path, path_len, 0) != 0 ||
        (grant = wasmos_xfer_buffer_borrow(
             fs_endpoint, bid, WASMOS_BUFFER_GRANT_READ | WASMOS_BUFFER_GRANT_WRITE)) < 0) {
        (void)wasmos_xfer_buffer_release(bid);
        return NULL;
    }
    load->buffer_id = bid;
    wasmos_sys_wasm_fs_request_init(&load->request);
    wasmos_future_t* future = wasmos_sys_wasm_fs_request_send(loop,
                                                              &load->request,
                                                              fs_endpoint,
                                                              reply_endpoint,
                                                              FS_IPC_READ_PATH_REQ,
                                                              path_len,
                                                              (int32_t)WASMOS_TLS_TRUST_LOAD_CAP,
                                                              bid,
                                                              grant,
                                                              NULL);
    if (future == NULL) {
        (void)wasmos_xfer_buffer_release(bid);
        load->buffer_id = 0;
    }
    return future;
}

int32_t wasmos_tls_trust_system_finish(wasmos_tls_trust_load_t* load) {
    int32_t status = 0;
    uintptr_t value = 0;
    if (load == NULL || load->buffer_id <= 0) {
        return WASMOS_ERR_CRYPTO_BAD_ARGS;
    }
    const int32_t bid = load->buffer_id;
    int32_t rc;
    if (!wasmos_future_poll(&load->request.ipc.future, &status, &value)) {
        /* Not settled: the request stays in flight and the buffer lent. */
        return WASMOS_ERR_CRYPTO_BAD_ARGS;
    }
    const int32_t len =
        status == 0 ? (int32_t)wasmos_sys_wasm_fs_request_reply(&load->request)->arg0 : 0;
    if (status != 0) {
        rc = status;
    } else if (len < 0) {
        rc = len;
    } else if (len == 0) {
        rc = WASMOS_ERR_TLS_NO_TRUST;
    } else if ((uint32_t)len >= WASMOS_TLS_TRUST_LOAD_CAP) {
        /* The bundle filled the buffer, so its tail may be cut off. */
        rc = WASMOS_ERR_CRYPTO_BUFFER_TOO_SMALL;
    } else {
        uint8_t* pem = malloc((size_t)len);
        if (pem == NULL) {
            rc = WASMOS_ERR_CRYPTO_NO_MEMORY;
        } else {
            rc = wasmos_xfer_buffer_read(bid, pem, len, 0);
            if (rc >= 0) {
                rc = wasmos_tls_trust_pem(pem, (uint32_t)len);
            }
            free(pem);
        }
    }
    (void)wasmos_xfer_buffer_release(bid);
    load->buffer_id = 0;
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
