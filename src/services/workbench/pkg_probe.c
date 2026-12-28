/* pkg_probe.c - the capability kinds, or the start through the asset table,
 * of one package, read asynchronously (pkg_probe.h). */
#include "pkg_probe.h"
#include <stdlib.h>
#include <string.h>
#include "wasmos/wap_meta.h"

/* The most of a package's start the probe reads to reach its capability
 * records; a package with more before them is not one the packer makes. */
#define PROBE_MAX_BYTES 65536u
/* The farthest an asset table may start, and the most it may hold, that an
 * assets probe reads (the scan's limits, app_scan.c). */
#define PROBE_MAX_ASSET_OFFSET WASMOS_APP_MAX_ASSET_BYTES
#define PROBE_CHUNK 4096
/* A request fs-manager refused as WASMOS_ERR_FS_CLIENT_INFLIGHT -- the scan
 * shares this process's cap of 16 plain-IPC requests in flight,
 * docs/architecture/33-completion-ports.md, "Plain IPC" -- is sent again after
 * a pause, a bounded number of times, as the scan does. WASMOS_ERR_FS_BUSY is
 * final. */
#define PROBE_INFLIGHT_RETRIES 8
#define PROBE_INFLIGHT_PAUSE_TICKS 10

typedef enum { PROBE_OPEN, PROBE_READ, PROBE_CLOSE } probe_step_t;

typedef struct probe {
    struct probe* next; /* every probe in flight, for pkg_probe_tick */
    wasmos_sys_event_loop_t* loop;
    int32_t reply_endpoint;
    int32_t fs_endpoint;
    pkg_probe_done_fn done;
    pkg_probe_assets_fn assets_done; /* set for an assets probe, which reads on */
    void* user;
    uint32_t limit; /* the most bytes it reads */
    probe_step_t step;
    int32_t buffer; /* the transfer buffer, lent fs-manager READ|WRITE */
    int32_t grant;
    int32_t fd;
    uint8_t* bytes; /* what was read, from the start */
    uint32_t len, cap;
    uint32_t want; /* bytes the READ in flight asked for */
    int32_t status;
    uint32_t mask;
    /* The request in flight, to send again after FS_CLIENT_INFLIGHT or give up on. */
    int32_t request_id; /* 0 for none */
    int32_t type, a0, a1, a2, a3;
    int32_t sent_at;
    int32_t retry_at; /* tick to send it again at, 0 when not waiting */
    int32_t inflight_retries;
} probe_t;

static probe_t* g_probes;

static void probe_on_reply(void* user, const wasmos_ipc_message_t* msg);
static void probe_read(probe_t* p, uint32_t need);

static int32_t probe_resend(probe_t* p) {
    p->sent_at = wasmos_sched_ticks();
    p->retry_at = 0;
    return wasmos_sys_intent_send(p->loop,
                                  p->fs_endpoint,
                                  p->reply_endpoint,
                                  p->type,
                                  p->a0,
                                  p->a1,
                                  p->a2,
                                  p->a3,
                                  probe_on_reply,
                                  p,
                                  &p->request_id) == 0
               ? WASMOS_ERR_NONE
               : WASMOS_PEER_GONE;
}

/* TODO(#1062): this request goes to fs-manager as plain IPC, which fs-manager
 * serves only up to its client cap and refuses with WASMOS_FULL when its
 * queue is full; it moves to the fs channel (the libsys fs layer) in PR 4. */
static int32_t probe_send(probe_t* p, probe_step_t step, int32_t type, int32_t a0, int32_t a1,
                          int32_t a2, int32_t a3) {
    p->step = step;
    p->type = type;
    p->a0 = a0;
    p->a1 = a1;
    p->a2 = a2;
    p->a3 = a3;
    p->inflight_retries = 0;
    return probe_resend(p);
}

static void probe_unlink(probe_t* p) {
    for (probe_t** link = &g_probes; *link; link = &(*link)->next) {
        if (*link == p) {
            *link = p->next;
            return;
        }
    }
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
    probe_unlink(p);
    void* user = p->user;
    const int32_t st = p->status;
    const uint32_t m = p->mask;
    if (p->assets_done) {
        p->assets_done(user,
                       st,
                       m,
                       st == WASMOS_ERR_NONE ? p->bytes : NULL,
                       st == WASMOS_ERR_NONE ? p->len : 0);
        free(p->bytes);
        free(p);
        return;
    }
    free(p->bytes);
    pkg_probe_done_fn done = p->done;
    free(p);
    done(user, st, m);
}

/* An assets probe has read `p->len` bytes: finish once they reach the end of
 * the asset table and the capability records, else read on. */
static void probe_assets_step(probe_t* p, int at_end) {
    wasmos_wap_info_t info;
    if (p->len < (uint32_t)sizeof(wasmos_app_header_t)) {
        if (at_end)
            probe_finish(p, WASMOS_ERR_WORKBENCH_BAD_PACKAGE, 0);
        else
            probe_read(p, (uint32_t)sizeof(wasmos_app_header_t));
        return;
    }
    if (wasmos_wap_read_header(p->bytes, p->len, &info) != WASMOS_ERR_NONE ||
        info.asset_offset > PROBE_MAX_ASSET_OFFSET ||
        info.asset_size > WASMOS_APP_MAX_ASSET_BYTES) {
        probe_finish(p, WASMOS_ERR_WORKBENCH_BAD_PACKAGE, 0);
        return;
    }
    const uint32_t need = info.asset_count == 0 ? p->len : info.asset_offset + info.asset_size;
    if (p->len >= need) {
        /* The capability records may lie past the asset table's end: read on
         * to them. A package whose records do not parse is no package. */
        uint32_t mask = 0, needed = 0;
        const int32_t rc = wasmos_wap_cap_mask(p->bytes, p->len, &mask, &needed);
        if (rc == WASMOS_ERR_NONE)
            probe_finish(p, WASMOS_ERR_NONE, mask);
        else if (rc == WASMOS_ERR_PACKAGE_SHORT && needed > p->len && !at_end)
            probe_read(p, needed);
        else
            probe_finish(p, WASMOS_ERR_WORKBENCH_BAD_PACKAGE, 0);
    } else if (at_end) {
        probe_finish(p, WASMOS_ERR_WORKBENCH_BAD_PACKAGE, 0);
    } else {
        probe_read(p, need);
    }
}

/* Read up to `need` bytes from the start in all. */
static void probe_read(probe_t* p, uint32_t need) {
    if (need > p->limit) {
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
    p->request_id = 0;
    if (msg->type == FS_IPC_ERROR && msg->arg0 == WASMOS_ERR_FS_CLIENT_INFLIGHT &&
        ++p->inflight_retries <= PROBE_INFLIGHT_RETRIES) {
        /* Sent again by pkg_probe_tick once the pause is over. */
        p->retry_at = wasmos_sched_ticks() + PROBE_INFLIGHT_PAUSE_TICKS;
        if (p->retry_at == 0)
            p->retry_at = 1;
        return;
    }
    switch (p->step) {
    case PROBE_OPEN:
        if (!ok) {
            probe_finish(p, WASMOS_ERR_WORKBENCH_BAD_PACKAGE, 0);
            return;
        }
        p->fd = msg->arg0;
        if (p->assets_done)
            probe_assets_step(p, 0);
        else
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
        if (p->assets_done) {
            /* A read shorter than asked is the end of the file. */
            probe_assets_step(p, (uint32_t)got < p->want);
            return;
        }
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

static int32_t probe_start(wasmos_sys_event_loop_t* loop, int32_t reply_endpoint,
                           int32_t fs_endpoint, const char* path, pkg_probe_done_fn done,
                           pkg_probe_assets_fn assets_done, void* user) {
    const size_t path_len = path ? strlen(path) : 0;
    if (!loop || (!done && !assets_done) || fs_endpoint < 0 || path_len == 0 || path[0] != '/' ||
        path_len >= (size_t)PROBE_CHUNK)
        return WASMOS_INVAL;
    probe_t* p = (probe_t*)calloc(1, sizeof(*p));
    if (!p)
        return WASMOS_NOMEM;
    p->loop = loop;
    p->reply_endpoint = reply_endpoint;
    p->fs_endpoint = fs_endpoint;
    p->done = done;
    p->assets_done = assets_done;
    p->limit = assets_done ? PROBE_MAX_ASSET_OFFSET + WASMOS_APP_MAX_ASSET_BYTES : PROBE_MAX_BYTES;
    p->user = user;
    p->fd = -1;
    p->buffer = wasmos_xfer_buffer_acquire(PROBE_CHUNK);
    p->grant = p->buffer >= 0
                   ? wasmos_xfer_buffer_borrow(fs_endpoint,
                                               p->buffer,
                                               WASMOS_BUFFER_GRANT_READ | WASMOS_BUFFER_GRANT_WRITE)
                   : -1;
    int32_t rc = p->buffer < 0   ? p->buffer
                 : p->grant <= 0 ? (p->grant < 0 ? p->grant : WASMOS_ERR_XFER_BUFFER_INTERNAL)
                                 : WASMOS_ERR_NONE;
    if (rc == WASMOS_ERR_NONE &&
        wasmos_xfer_buffer_write(p->buffer, path, (int32_t)path_len, 0) != 0)
        rc = WASMOS_ERR_FS_BUFFER;
    if (rc == WASMOS_ERR_NONE)
        rc = probe_send(p, PROBE_OPEN, FS_IPC_OPEN_REQ, (int32_t)path_len, 0, p->buffer, p->grant);
    if (rc != WASMOS_ERR_NONE) {
        if (p->buffer >= 0)
            (void)wasmos_xfer_buffer_release(p->buffer);
        free(p);
        return rc;
    }
    p->next = g_probes;
    g_probes = p;
    return WASMOS_ERR_NONE;
}

int32_t pkg_probe_start(wasmos_sys_event_loop_t* loop, int32_t reply_endpoint, int32_t fs_endpoint,
                        const char* path, pkg_probe_done_fn done, void* user) {
    return probe_start(loop, reply_endpoint, fs_endpoint, path, done, NULL, user);
}

int32_t pkg_probe_assets_start(wasmos_sys_event_loop_t* loop, int32_t reply_endpoint,
                               int32_t fs_endpoint, const char* path, pkg_probe_assets_fn done,
                               void* user) {
    return probe_start(loop, reply_endpoint, fs_endpoint, path, NULL, done, user);
}

void pkg_probe_tick(int32_t now_ticks, int32_t stall_ticks) {
    probe_t* p = g_probes;
    while (p) {
        probe_t* next = p->next;
        if (p->retry_at != 0 && now_ticks - p->retry_at >= 0) {
            if (probe_resend(p) != WASMOS_ERR_NONE)
                probe_finish(p, WASMOS_PEER_GONE, 0);
        } else if (p->request_id != 0 && now_ticks - p->sent_at > stall_ticks) {
            /* The filesystem stopped answering: give the request up, and the
             * file with it (a CLOSE would not be answered either). */
            wasmos_sys_intent_cancel(p->loop, p->request_id);
            p->request_id = 0;
            p->fd = -1;
            probe_finish(p, WASMOS_TIMEOUT, 0);
        }
        p = next;
    }
}
