/* app_verify.h - client side of PROC_IPC_APP_VERIFY: how far the kernel trusts
 * the package at a filesystem path (APP_TRUST_*), its size and the key its
 * signature names, without starting it. The answer is the signature check every
 * start of the package makes (docs/architecture/10-capability-and-policy.md,
 * "Signed Packages"); it holds for the bytes read, and the kernel verifies again
 * on every start, so it is fit for showing a package, never for admitting one.
 *
 * A request lives in a transfer buffer the CLIENT owns:
 * wasmos_app_verify_prepare acquires it, writes the descriptor
 * (wasmos_app_verify_desc_t) and the path, and lends it READ|WRITE to the
 * process manager; wasmos_app_verify_args gives the request's arguments, which
 * the caller sends as an intent (the process manager answers once it has read
 * the package, and this tree adds no synchronous request/reply).
 * wasmos_app_verify_result reads the answer and wasmos_app_verify_release gives
 * the buffer back, which revokes the grant. */
#ifndef WASMOS_APP_VERIFY_H
#define WASMOS_APP_VERIFY_H

#include <stdint.h>
#include <string.h>

#include "wasmos/api.h"
#include "wasmos/ipc.h"
#include "wasmos_driver_abi.h"

typedef struct {
    int32_t bid;
    uint32_t size;
} wasmos_app_verify_t;

static inline void wasmos_app_verify_release(wasmos_app_verify_t* r) {
    if (r->bid > 0)
        (void)wasmos_xfer_buffer_release(r->bid);
    r->bid = -1;
}

/* Build a request to `proc_endpoint` about the package at `path` (absolute,
 * NUL-terminated, 1..SPAWN_WATCH_PATH_MAX bytes). WASMOS_ERR_NONE,
 * WASMOS_ERR_PROC_PM_VERIFY_BAD_DESC for a path of no valid length, or
 * WASMOS_ERR_PROC_PM_CALLER_FSBUF when the buffer could not be acquired, filled
 * or lent (it is released then). */
static inline int32_t wasmos_app_verify_prepare(wasmos_app_verify_t* r, int32_t proc_endpoint,
                                                const char* path) {
    wasmos_app_verify_desc_t d;
    const uint32_t path_len = (uint32_t)strlen(path);
    r->bid = -1;
    if (path_len == 0u || path_len > SPAWN_WATCH_PATH_MAX)
        return WASMOS_ERR_PROC_PM_VERIFY_BAD_DESC;
    memset(&d, 0, sizeof(d));
    d.version = APP_VERIFY_DESC_VERSION;
    d.path_off = (uint32_t)sizeof(d);
    d.path_len = path_len;
    r->size = d.path_off + path_len;
    r->bid = wasmos_xfer_buffer_acquire((int32_t)r->size);
    if (r->bid <= 0 || wasmos_xfer_buffer_write(r->bid, &d, (int32_t)sizeof(d), 0) != 0 ||
        wasmos_xfer_buffer_write(r->bid, path, (int32_t)path_len, (int32_t)d.path_off) != 0 ||
        wasmos_xfer_buffer_borrow(
            proc_endpoint, r->bid, WASMOS_BUFFER_GRANT_READ | WASMOS_BUFFER_GRANT_WRITE) <= 0) {
        wasmos_app_verify_release(r);
        return WASMOS_ERR_PROC_PM_CALLER_FSBUF;
    }
    return WASMOS_ERR_NONE;
}

/* The arguments of PROC_IPC_APP_VERIFY for a prepared request. */
static inline void wasmos_app_verify_args(const wasmos_app_verify_t* r, int32_t* a0, int32_t* a1,
                                          int32_t* a2) {
    *a0 = r->bid;
    *a1 = 0;
    *a2 = (int32_t)r->size;
}

/* Read the process manager's answer `reply` to the request: on success the
 * reply fields of the descriptor in `out` (trust, size, key_id) and
 * WASMOS_ERR_NONE. Otherwise the reply's code (WASMOS_ERR_PROC_PM_*), or
 * WASMOS_ERR_PROC_PM_VERIFY_BAD_REPLY for an answer that is neither
 * PROC_IPC_RESP nor PROC_IPC_ERROR, an error that carries no error code, or a
 * success whose trust level disagrees with the descriptor's. */
static inline int32_t wasmos_app_verify_result(const wasmos_app_verify_t* r,
                                               const wasmos_ipc_message_t* reply,
                                               wasmos_app_verify_desc_t* out) {
    memset(out, 0, sizeof(*out));
    if (reply->type == PROC_IPC_ERROR)
        return reply->arg1 < 0 ? reply->arg1 : WASMOS_ERR_PROC_PM_VERIFY_BAD_REPLY;
    if (reply->type != PROC_IPC_RESP)
        return WASMOS_ERR_PROC_PM_VERIFY_BAD_REPLY;
    if (wasmos_xfer_buffer_read(r->bid, out, (int32_t)sizeof(*out), 0) != 0)
        return WASMOS_ERR_PROC_PM_CALLER_FSBUF;
    if (out->trust != (uint32_t)reply->arg0)
        return WASMOS_ERR_PROC_PM_VERIFY_BAD_REPLY;
    return WASMOS_ERR_NONE;
}

/* A short name of an APP_TRUST_* level, for listings and logs. */
static inline const char* wasmos_app_trust_name(uint32_t trust) {
    switch (trust) {
    case APP_TRUST_UNSIGNED:
        return "unsigned";
    case APP_TRUST_SYSTEM:
        return "system";
    case APP_TRUST_PUBLISHER:
        return "publisher";
    case APP_TRUST_INVALID:
        return "invalid";
    case APP_TRUST_ALLOWED:
        return "allowed";
    default:
        return "unknown";
    }
}

#endif /* WASMOS_APP_VERIFY_H */
