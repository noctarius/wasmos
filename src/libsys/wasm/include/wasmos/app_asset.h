/* app_asset.h - client side of PROC_IPC_APP_ASSET: the raw bytes of an asset
 * of a running process's package (its app.manifest, or the icon the manifest
 * names), for showing a process by its app's name and icon
 * (docs/architecture/13-runtime-and-packaging.md, "App Manifest").
 *
 * A request lives in a transfer buffer the CLIENT owns: wasmos_app_asset_prepare
 * acquires it, writes the descriptor (wasmos_app_asset_desc_t) and the asset's
 * name, and lends it READ|WRITE to the process manager;
 * wasmos_app_asset_args gives the request's arguments, which the caller sends
 * as an intent (the process manager answers from its loop, and this tree adds
 * no synchronous request/reply). wasmos_app_asset_result reads the answer and
 * wasmos_app_asset_release gives the buffer back, which revokes the grant.
 *
 * The bytes are the package's, untrusted and undecoded: a manifest is checked
 * with wasmos_cbor_validate (wasmos/wap_meta.h) before it is read. */
#ifndef WASMOS_APP_ASSET_H
#define WASMOS_APP_ASSET_H

#include <stdint.h>
#include <string.h>

#include "wasmos/api.h"
#include "wasmos/ipc.h"
#include "wasmos_driver_abi.h"

typedef struct {
    int32_t bid;
    uint32_t size;
    uint32_t data_off;
    uint32_t data_cap;
} wasmos_app_asset_t;

static inline void wasmos_app_asset_release(wasmos_app_asset_t* r) {
    if (r->bid > 0)
        (void)wasmos_xfer_buffer_release(r->bid);
    r->bid = -1;
}

/* Build a request to `proc_endpoint` for the asset `name` (NUL-terminated,
 * 1..63 bytes) of process `pid`, with room for `data_cap` bytes of it.
 * WASMOS_ERR_NONE, WASMOS_ERR_PROC_PM_ASSET_BAD_DESC for a name of no valid
 * length or a data_cap no buffer can hold, or WASMOS_ERR_PROC_PM_CALLER_FSBUF
 * when the buffer could not be
 * acquired, filled or lent (it is released then). */
static inline int32_t wasmos_app_asset_prepare(wasmos_app_asset_t* r, int32_t proc_endpoint,
                                               uint32_t pid, const char* name, uint32_t data_cap) {
    wasmos_app_asset_desc_t d;
    const uint32_t name_len = (uint32_t)strlen(name);
    r->bid = -1;
    if (name_len == 0u || name_len > 63u || data_cap > 0x7fffffffu - sizeof(d) - 64u)
        return WASMOS_ERR_PROC_PM_ASSET_BAD_DESC;
    memset(&d, 0, sizeof(d));
    d.version = WASMOS_APP_ASSET_DESC_VERSION;
    d.pid = pid;
    d.name_off = (uint32_t)sizeof(d);
    d.name_len = name_len;
    d.data_off = d.name_off + 64u;
    d.data_cap = data_cap;
    r->data_off = d.data_off;
    r->data_cap = data_cap;
    r->size = d.data_off + data_cap;
    r->bid = wasmos_xfer_buffer_acquire((int32_t)r->size);
    if (r->bid <= 0 || wasmos_xfer_buffer_write(r->bid, &d, (int32_t)sizeof(d), 0) != 0 ||
        wasmos_xfer_buffer_write(r->bid, name, (int32_t)name_len, (int32_t)d.name_off) != 0 ||
        wasmos_xfer_buffer_borrow(
            proc_endpoint, r->bid, WASMOS_BUFFER_GRANT_READ | WASMOS_BUFFER_GRANT_WRITE) <= 0) {
        wasmos_app_asset_release(r);
        return WASMOS_ERR_PROC_PM_CALLER_FSBUF;
    }
    return WASMOS_ERR_NONE;
}

/* The arguments of PROC_IPC_APP_ASSET for a prepared request. */
static inline void wasmos_app_asset_args(const wasmos_app_asset_t* r, int32_t* a0, int32_t* a1,
                                         int32_t* a2) {
    *a0 = r->bid;
    *a1 = 0;
    *a2 = (int32_t)r->size;
}

/* Read the process manager's answer `reply` to the request: on success the
 * asset's WASMOS_APP_ASSET_FORMAT_* `format`, its `size`, and its bytes copied
 * to `out` (which must hold data_cap bytes; NULL to copy nothing) and
 * WASMOS_ERR_NONE. Otherwise the reply's code (WASMOS_ERR_PROC_PM_*; for
 * _ASSET_TOO_LARGE `size` is set to the asset's size, so a request with that
 * much room succeeds), or WASMOS_ERR_PROC_PM_ASSET_BAD_REPLY for an answer
 * that is neither or reports more than data_cap bytes. */
static inline int32_t wasmos_app_asset_result(const wasmos_app_asset_t* r,
                                              const wasmos_ipc_message_t* reply, uint32_t* format,
                                              uint32_t* size, void* out) {
    wasmos_app_asset_desc_t d;
    *format = 0;
    *size = 0;
    if (reply->type != PROC_IPC_RESP && reply->type != PROC_IPC_ERROR)
        return WASMOS_ERR_PROC_PM_ASSET_BAD_REPLY;
    const int32_t code = reply->type == PROC_IPC_RESP ? WASMOS_ERR_NONE : reply->arg1;
    if (code != WASMOS_ERR_NONE && code != WASMOS_ERR_PROC_PM_ASSET_TOO_LARGE)
        return code;
    if (wasmos_xfer_buffer_read(r->bid, &d, (int32_t)sizeof(d), 0) != 0)
        return WASMOS_ERR_PROC_PM_CALLER_FSBUF;
    *size = d.size;
    if (code != WASMOS_ERR_NONE)
        return code;
    if (d.size > r->data_cap)
        return WASMOS_ERR_PROC_PM_ASSET_BAD_REPLY;
    *format = d.format;
    if (out && d.size > 0u &&
        wasmos_xfer_buffer_read(r->bid, out, (int32_t)d.size, (int32_t)r->data_off) != 0)
        return WASMOS_ERR_PROC_PM_CALLER_FSBUF;
    return WASMOS_ERR_NONE;
}

#endif /* WASMOS_APP_ASSET_H */
