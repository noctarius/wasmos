/* filechooser_client.h - client side of the system file chooser
 * (docs/architecture/20-graphics-framebuffer-and-compositor.md, "File
 * Chooser"; the Zig face is src/libc/zig/filechooser.zig).
 *
 * A request lives in a transfer buffer the CLIENT owns:
 * wasmos_filechooser_prepare acquires it, writes the descriptor
 * (wasmos_filechooser_request_t) and its strings, and lends it READ|WRITE to
 * the service; wasmos_filechooser_args gives FILECHOOSER_IPC_OPEN_REQ's
 * arguments. The service answers when the user has chosen or cancelled -- a
 * deferred reply that can take minutes -- so the request is sent as an intent
 * and the caller returns to its loop. wasmos_filechooser_result reads the
 * answer and wasmos_filechooser_release gives the buffer back, which revokes
 * the service's grant. The service's endpoint is the name "filechooser". */
#ifndef WASMOS_FILECHOOSER_CLIENT_H
#define WASMOS_FILECHOOSER_CLIENT_H

#include <stdint.h>
#include <string.h>

#include "wasmos/api.h"
#include "wasmos/ipc.h"
#include "wasmos_driver_abi.h"

typedef struct {
    int32_t bid;
    uint32_t size;
    uint32_t result_off;
    uint32_t result_cap;
} wasmos_filechooser_t;

static inline void wasmos_filechooser_release(wasmos_filechooser_t* r) {
    if (r->bid > 0)
        (void)wasmos_xfer_buffer_release(r->bid);
    r->bid = -1;
}

/* Build a request for `service`: the dialog's `title`, `filters`
 * (';'-separated name suffixes, "" for every file), the directory to `start`
 * in ("" for the last one shown), WASMOS_FILECHOOSER_FLAG_* `flags`, the
 * caller's compositor window (`parent_window`, 0 for none) and room for
 * `result_cap` bytes of paths. 0, or a negative status with the buffer
 * released. */
static inline int32_t wasmos_filechooser_prepare(wasmos_filechooser_t* r, int32_t service,
                                                 const char* title, const char* filters,
                                                 const char* start, uint32_t flags,
                                                 int32_t parent_window, uint32_t result_cap) {
    wasmos_filechooser_request_t d;
    const uint32_t title_len = (uint32_t)strlen(title);
    const uint32_t filter_len = (uint32_t)strlen(filters);
    const uint32_t start_len = (uint32_t)strlen(start);
    int32_t rc;
    memset(&d, 0, sizeof(d));
    d.version = WASMOS_FILECHOOSER_VERSION;
    d.bytes = (uint16_t)sizeof(d);
    d.flags = flags;
    d.parent_window = (uint32_t)parent_window;
    d.title_off = (uint32_t)sizeof(d);
    d.title_len = title_len;
    d.filter_off = d.title_off + title_len;
    d.filter_len = filter_len;
    d.start_off = d.filter_off + filter_len;
    d.start_len = start_len;
    d.result_off = d.start_off + start_len;
    d.result_cap = result_cap;
    r->size = d.result_off + result_cap;
    r->result_off = d.result_off;
    r->result_cap = result_cap;
    r->bid = wasmos_xfer_buffer_acquire((int32_t)r->size);
    if (r->bid < 0) {
        rc = r->bid;
        r->bid = -1;
        return rc;
    }
    rc = wasmos_xfer_buffer_write(r->bid, &d, (int32_t)sizeof(d), 0);
    if (rc == 0 && title_len)
        rc = wasmos_xfer_buffer_write(r->bid, title, (int32_t)title_len, (int32_t)d.title_off);
    if (rc == 0 && filter_len)
        rc = wasmos_xfer_buffer_write(r->bid, filters, (int32_t)filter_len, (int32_t)d.filter_off);
    if (rc == 0 && start_len)
        rc = wasmos_xfer_buffer_write(r->bid, start, (int32_t)start_len, (int32_t)d.start_off);
    if (rc == 0) {
        const int32_t grant = wasmos_xfer_buffer_borrow(
            service, r->bid, WASMOS_BUFFER_GRANT_READ | WASMOS_BUFFER_GRANT_WRITE);
        rc = grant < 0 ? grant : 0;
    }
    if (rc != 0)
        wasmos_filechooser_release(r);
    return rc;
}

/* FILECHOOSER_IPC_OPEN_REQ's arguments: buffer, offset, size. */
static inline void wasmos_filechooser_args(const wasmos_filechooser_t* r, int32_t* a0, int32_t* a1,
                                           int32_t* a2) {
    *a0 = r->bid;
    *a1 = 0;
    *a2 = (int32_t)r->size;
}

/* The answer `reply`: 0 with the path list (absolute paths, each
 * NUL-terminated, back to back) copied into `out` and its length in
 * *out_bytes, or the packed WASMOS_ERR_FILECHOOSER_* code. A reply of another
 * type is FILECHOOSER.BAD_REQUEST. */
static inline int32_t wasmos_filechooser_result(const wasmos_filechooser_t* r,
                                                const wasmos_ipc_message_t* reply, char* out,
                                                uint32_t cap, uint32_t* out_bytes) {
    *out_bytes = 0;
    if (reply->type == FILECHOOSER_IPC_ERROR)
        return reply->arg0 < 0 ? (int32_t)reply->arg0 : WASMOS_ERR_FILECHOOSER_BAD_REQUEST;
    if (reply->type != FILECHOOSER_IPC_RESP || reply->arg2 <= 0)
        return WASMOS_ERR_FILECHOOSER_BAD_REQUEST;
    const uint32_t n = (uint32_t)reply->arg2;
    if (n > r->result_cap || n > cap)
        return WASMOS_ERR_FILECHOOSER_NO_ROOM;
    if (wasmos_xfer_buffer_read(r->bid, out, (int32_t)n, (int32_t)r->result_off) != 0)
        return WASMOS_ERR_FILECHOOSER_BAD_REQUEST;
    *out_bytes = n;
    return 0;
}

#endif /* WASMOS_FILECHOOSER_CLIENT_H */
