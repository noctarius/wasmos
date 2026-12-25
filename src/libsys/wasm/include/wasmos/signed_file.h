/* signed_file.h - client side of PROC_IPC_SIGNED_FILE_READ: the payload of
 * the signed file at a filesystem path (wasmos_signed_file_format.h), handed
 * over by the process manager once it has checked the container and verified
 * the signature with the keys packages are checked with
 * (docs/architecture/09-process-and-ipc.md, "Signed File Read"). What the
 * caller reads is exactly what was verified: the process manager copies the
 * payload out of the bytes it judged.
 *
 * A request lives in a transfer buffer the CLIENT owns:
 * wasmos_signed_file_prepare acquires it -- the descriptor
 * (wasmos_signed_file_desc_t), the path, then a data area of the size asked
 * for -- writes the first two and lends it READ|WRITE to the process manager;
 * wasmos_signed_file_args gives the request's arguments, which the caller
 * sends as an intent (the process manager answers once it has read the file,
 * and this tree adds no synchronous request/reply). wasmos_signed_file_result
 * reads the answer, wasmos_signed_file_payload the payload, and
 * wasmos_signed_file_release gives the buffer back, which revokes the grant. */
#ifndef WASMOS_SIGNED_FILE_H
#define WASMOS_SIGNED_FILE_H

#include <stdint.h>
#include <string.h>

#include "wasmos/api.h"
#include "wasmos/ipc.h"
#include "wasmos_driver_abi.h"
#include "wasmos_signed_file_format.h"

typedef struct {
    int32_t bid;
    uint32_t size;     /* of the whole region */
    uint32_t data_off; /* where the data area starts in it */
    uint32_t data_cap;
} wasmos_signed_file_t;

static inline void wasmos_signed_file_release(wasmos_signed_file_t* r) {
    if (r->bid > 0)
        (void)wasmos_xfer_buffer_release(r->bid);
    r->bid = -1;
}

/* Build a request to `proc_endpoint` for the signed file of `kind`
 * (WASMOS_SIGNED_FILE_KIND_*) at `path` (absolute, NUL-terminated,
 * 1..SPAWN_WATCH_PATH_MAX bytes), with room for a payload of `data_cap` bytes
 * (at most WASMOS_SIGNED_FILE_MAX_PAYLOAD). WASMOS_ERR_NONE,
 * WASMOS_ERR_PROC_PM_SIGNED_FILE_BAD_DESC for a path of no valid length or a
 * data area past the limit, or WASMOS_ERR_PROC_PM_CALLER_FSBUF when the buffer
 * could not be acquired, filled or lent (it is released then). */
static inline int32_t wasmos_signed_file_prepare(wasmos_signed_file_t* r, int32_t proc_endpoint,
                                                 const char* path, uint32_t kind,
                                                 uint32_t data_cap) {
    wasmos_signed_file_desc_t d;
    const uint32_t path_len = (uint32_t)strlen(path);
    r->bid = -1;
    if (path_len == 0u || path_len > SPAWN_WATCH_PATH_MAX ||
        data_cap > WASMOS_SIGNED_FILE_MAX_PAYLOAD)
        return WASMOS_ERR_PROC_PM_SIGNED_FILE_BAD_DESC;
    memset(&d, 0, sizeof(d));
    d.version = SIGNED_FILE_DESC_VERSION;
    d.path_off = (uint32_t)sizeof(d);
    d.path_len = path_len;
    d.kind = kind;
    d.data_off = (d.path_off + path_len + 7u) & ~7u;
    d.data_cap = data_cap;
    r->data_off = d.data_off;
    r->data_cap = data_cap;
    r->size = d.data_off + data_cap;
    r->bid = wasmos_xfer_buffer_acquire((int32_t)r->size);
    if (r->bid <= 0 || wasmos_xfer_buffer_write(r->bid, &d, (int32_t)sizeof(d), 0) != 0 ||
        wasmos_xfer_buffer_write(r->bid, path, (int32_t)path_len, (int32_t)d.path_off) != 0 ||
        wasmos_xfer_buffer_borrow(
            proc_endpoint, r->bid, WASMOS_BUFFER_GRANT_READ | WASMOS_BUFFER_GRANT_WRITE) <= 0) {
        wasmos_signed_file_release(r);
        return WASMOS_ERR_PROC_PM_CALLER_FSBUF;
    }
    return WASMOS_ERR_NONE;
}

/* The arguments of PROC_IPC_SIGNED_FILE_READ for a prepared request. */
static inline void wasmos_signed_file_args(const wasmos_signed_file_t* r, int32_t* a0, int32_t* a1,
                                           int32_t* a2) {
    *a0 = r->bid;
    *a1 = 0;
    *a2 = (int32_t)r->size;
}

/* Read the process manager's answer `reply` to the request: on success the
 * reply fields of the descriptor in `out` (trust, payload_size, key_id) and
 * WASMOS_ERR_NONE. On WASMOS_ERR_PROC_PM_SIGNED_FILE_TOO_LARGE `out`'s
 * payload_size says how large a data area to ask again with. Otherwise the
 * reply's code (WASMOS_ERR_PROC_PM_*), or
 * WASMOS_ERR_PROC_PM_SIGNED_FILE_BAD_REPLY for an answer that is neither
 * PROC_IPC_RESP nor PROC_IPC_ERROR, an error that carries no error code, or a
 * success whose trust or size disagrees with the descriptor's or whose payload
 * exceeds the data area. */
static inline int32_t wasmos_signed_file_result(const wasmos_signed_file_t* r,
                                                const wasmos_ipc_message_t* reply,
                                                wasmos_signed_file_desc_t* out) {
    memset(out, 0, sizeof(*out));
    if (reply->type == PROC_IPC_ERROR) {
        if (reply->arg1 == WASMOS_ERR_PROC_PM_SIGNED_FILE_TOO_LARGE &&
            wasmos_xfer_buffer_read(r->bid, out, (int32_t)sizeof(*out), 0) != 0)
            return WASMOS_ERR_PROC_PM_CALLER_FSBUF;
        return reply->arg1 < 0 ? reply->arg1 : WASMOS_ERR_PROC_PM_SIGNED_FILE_BAD_REPLY;
    }
    if (reply->type != PROC_IPC_RESP)
        return WASMOS_ERR_PROC_PM_SIGNED_FILE_BAD_REPLY;
    if (wasmos_xfer_buffer_read(r->bid, out, (int32_t)sizeof(*out), 0) != 0)
        return WASMOS_ERR_PROC_PM_CALLER_FSBUF;
    if (out->trust != (uint32_t)reply->arg0 || out->payload_size != (uint32_t)reply->arg1 ||
        out->payload_size > r->data_cap)
        return WASMOS_ERR_PROC_PM_SIGNED_FILE_BAD_REPLY;
    return WASMOS_ERR_NONE;
}

/* Copy `size` bytes of the verified payload, from its start, into `dst`.
 * WASMOS_ERR_NONE, or WASMOS_ERR_PROC_PM_CALLER_FSBUF. */
static inline int32_t wasmos_signed_file_payload(const wasmos_signed_file_t* r, void* dst,
                                                 uint32_t size) {
    if (size > r->data_cap ||
        (size > 0u &&
         wasmos_xfer_buffer_read(r->bid, dst, (int32_t)size, (int32_t)r->data_off) != 0))
        return WASMOS_ERR_PROC_PM_CALLER_FSBUF;
    return WASMOS_ERR_NONE;
}

#endif /* WASMOS_SIGNED_FILE_H */
