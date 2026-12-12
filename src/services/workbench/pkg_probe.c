/* pkg_probe.c - the capability kinds of one package, read asynchronously
 * (pkg_probe.h). */
#include "pkg_probe.h"
#include <stdlib.h>
#include <string.h>
#include "wasmos/wap_meta.h"

/* The most of a package's start the probe reads to reach its capability
 * records; a package with more before them is not one the packer makes. */
#define PROBE_MAX_BYTES 65536u
#define PROBE_CHUNK 4096

typedef enum { PROBE_OPEN, PROBE_READ, PROBE_CLOSE } probe_step_t;

typedef struct {
    wasmos_sys_event_loop_t* loop;
    int32_t reply_endpoint;
    int32_t fs_endpoint;
    pkg_probe_done_fn done;
    void* user;
    probe_step_t step;
    int32_t buffer; /* the transfer buffer, lent fs-manager READ|WRITE */
    int32_t grant;
    int32_t fd;
    uint8_t* bytes; /* what was read, from the start */
    uint32_t len, cap;
    uint32_t want; /* bytes the READ in flight asked for */
    int32_t status;
    uint32_t mask;
} probe_t;

static void probe_on_reply(void* user, const wasmos_ipc_message_t* msg);

static int32_t probe_send(probe_t* p, probe_step_t step, int32_t type, int32_t a0, int32_t a1,
                          int32_t a2, int32_t a3) {
    p->step = step;
    return wasmos_sys_intent_send(p->loop,
                                  p->fs_endpoint,
                                  p->reply_endpoint,
                                  type,
                                  a0,
                                  a1,
                                  a2,
                                  a3,
                                  probe_on_reply,
                                  p,
                                  NULL) == 0
               ? WASMOS_ERR_NONE
               : WASMOS_PEER_GONE;
}

/* The answer is known: close the file if it is open (the close's answer ends
 * the probe), else end now. */
static void probe_finish(probe_t* p, int32_t status, uint32_t mask) {
    p->status = status;
    p->mask = mask;
    if (p->fd >= 0 &&
        probe_send(p, PROBE_CLOSE, FS_IPC_CLOSE_REQ, p->fd, 0, 0, 0) == WASMOS_ERR_NONE)
        return;
    if (p->buffer >= 0)
        (void)wasmos_xfer_buffer_release(p->buffer); /* also ends fs-manager's grant */
    free(p->bytes);
    pkg_probe_done_fn done = p->done;
    void* user = p->user;
    const int32_t st = p->status;
    const uint32_t m = p->mask;
    free(p);
    done(user, st, m);
}

/* Read up to `need` bytes from the start in all. */
static void probe_read(probe_t* p, uint32_t need) {
    if (need > PROBE_MAX_BYTES) {
        probe_finish(p, WASMOS_ERR_WORKBENCH_BAD_PACKAGE, 0);
        return;
    }
    if (need > p->cap) {
        uint8_t* grown = (uint8_t*)realloc(p->bytes, need);
        if (!grown) {
            probe_finish(p, WASMOS_NOMEM, 0);
            return;
        }
        p->bytes = grown;
        p->cap = need;
    }
    p->want = need - p->len;
    if (p->want > (uint32_t)PROBE_CHUNK)
        p->want = (uint32_t)PROBE_CHUNK;
    if (probe_send(p, PROBE_READ, FS_IPC_READ_REQ, p->fd, (int32_t)p->want, p->buffer, p->grant) !=
        WASMOS_ERR_NONE)
        probe_finish(p, WASMOS_PEER_GONE, 0);
}

static void probe_on_reply(void* user, const wasmos_ipc_message_t* msg) {
    probe_t* p = (probe_t*)user;
    const int ok = msg->type == FS_IPC_RESP && msg->arg0 >= 0;
    switch (p->step) {
    case PROBE_OPEN:
        if (!ok) {
            probe_finish(p, WASMOS_ERR_WORKBENCH_BAD_PACKAGE, 0);
            return;
        }
        p->fd = msg->arg0;
        probe_read(p, (uint32_t)sizeof(wasmos_app_header_t) + WASMOS_APP_CAPS_READ_SLACK);
        return;
    case PROBE_READ: {
        const int32_t got = ok ? msg->arg0 : 0;
        if (got <= 0 || (uint32_t)got > p->want ||
            wasmos_xfer_buffer_read(p->buffer, p->bytes + p->len, got, 0) != 0) {
            probe_finish(p, WASMOS_ERR_WORKBENCH_BAD_PACKAGE, 0);
            return;
        }
        p->len += (uint32_t)got;
        uint32_t mask = 0, needed = 0;
        const int32_t rc = wasmos_wap_cap_mask(p->bytes, p->len, &mask, &needed);
        if (rc == WASMOS_ERR_NONE) {
            probe_finish(p, WASMOS_ERR_NONE, mask);
        } else if (rc == WASMOS_ERR_PACKAGE_SHORT && (uint32_t)got == p->want) {
            /* More to read: as far as the reader asked, or a chunk further
             * when what it asked for is in already. */
            probe_read(p, needed > p->len ? needed : p->len + (uint32_t)PROBE_CHUNK);
        } else {
            /* A short read is the end of the file: the records it promises are
             * not there. */
            probe_finish(p, WASMOS_ERR_WORKBENCH_BAD_PACKAGE, 0);
        }
        return;
    }
    case PROBE_CLOSE:
        p->fd = -1;
        probe_finish(p, p->status, p->mask);
        return;
    }
}

int32_t pkg_probe_start(wasmos_sys_event_loop_t* loop, int32_t reply_endpoint, int32_t fs_endpoint,
                        const char* path, pkg_probe_done_fn done, void* user) {
    const size_t path_len = path ? strlen(path) : 0;
    if (!loop || !done || fs_endpoint < 0 || path_len == 0 || path[0] != '/' ||
        path_len >= (size_t)PROBE_CHUNK)
        return WASMOS_INVAL;
    probe_t* p = (probe_t*)calloc(1, sizeof(*p));
    if (!p)
        return WASMOS_NOMEM;
    p->loop = loop;
    p->reply_endpoint = reply_endpoint;
    p->fs_endpoint = fs_endpoint;
    p->done = done;
    p->user = user;
    p->fd = -1;
    p->buffer = wasmos_xfer_buffer_acquire(PROBE_CHUNK);
    p->grant = p->buffer > 0
                   ? wasmos_xfer_buffer_borrow(fs_endpoint,
                                               p->buffer,
                                               WASMOS_BUFFER_GRANT_READ | WASMOS_BUFFER_GRANT_WRITE)
                   : -1;
    int32_t rc = p->buffer > 0 && p->grant > 0 ? WASMOS_ERR_NONE
                 : p->buffer <= 0              ? (p->buffer < 0 ? p->buffer : WASMOS_NOMEM)
                                               : (p->grant < 0 ? p->grant : WASMOS_NOMEM);
    if (rc == WASMOS_ERR_NONE &&
        wasmos_xfer_buffer_write(p->buffer, path, (int32_t)path_len, 0) != 0)
        rc = WASMOS_ERR_FS_BUFFER;
    if (rc == WASMOS_ERR_NONE)
        rc = probe_send(p, PROBE_OPEN, FS_IPC_OPEN_REQ, (int32_t)path_len, 0, p->buffer, p->grant);
    if (rc != WASMOS_ERR_NONE) {
        if (p->buffer > 0)
            (void)wasmos_xfer_buffer_release(p->buffer);
        free(p);
        return rc;
    }
    return WASMOS_ERR_NONE;
}
