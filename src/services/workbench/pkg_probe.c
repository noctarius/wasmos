/* pkg_probe.c - the capability kinds, or the start through the asset table,
 * of one package, read asynchronously (pkg_probe.h). */
#include "pkg_probe.h"
#include <fcntl.h>
#include <stdlib.h>
#include <string.h>
#include "wasmos/wap_meta.h"

/* The most of a package's start the probe reads to reach its capability
 * records; a package with more before them is not one the packer makes. */
#define PROBE_MAX_BYTES 65536u
/* The farthest an asset table may start, and the most it may hold, that an
 * assets probe reads (the scan's limits, app_scan.c). */
#define PROBE_MAX_ASSET_OFFSET WASMOS_APP_MAX_ASSET_BYTES
/* The most one READ asks for: a slice of the loop's fs channel. */
#define PROBE_CHUNK WASMOS_SYS_FS_SLICE_MAX

typedef enum { PROBE_OPEN, PROBE_READ, PROBE_CLOSE } probe_step_t;

typedef struct probe {
    struct probe* next; /* every probe in flight, for pkg_probe_tick */
    wasmos_sys_event_loop_t* loop;
    int32_t fs_endpoint;
    pkg_probe_done_fn done;
    pkg_probe_assets_fn assets_done; /* set for an assets probe, which reads on */
    void* user;
    uint32_t limit; /* the most bytes it reads */
    probe_step_t step;
    int32_t fd;
    uint8_t* bytes; /* what was read, from the start */
    uint32_t len, cap;
    uint32_t want; /* bytes the READ in flight asked for */
    int32_t status;
    uint32_t mask;
    /* The request in flight, and the tick it was sent at. */
    wasmos_sys_wasm_fs_request_t req;
    int pending;
    int32_t sent_at;
} probe_t;

static probe_t* g_probes;

static void probe_on_done(void* user, wasmos_sys_wasm_fs_request_t* request, int32_t status);
static void probe_read(probe_t* p, uint32_t need);

/* Send `step`'s fd request (READ into the bytes read so far, or CLOSE). */
static int32_t probe_send_fd(probe_t* p, probe_step_t step, uint32_t opcode) {
    const wasmos_fs_fd_req_t rd = {.fd = (uint32_t)p->fd};
    const int32_t rc =
        wasmos_sys_wasm_fs_request_send_cb(p->loop,
                                           &p->req,
                                           p->fs_endpoint,
                                           opcode,
                                           &rd,
                                           (uint32_t)sizeof(rd),
                                           step == PROBE_READ ? p->bytes + p->len : NULL,
                                           step == PROBE_READ ? p->want : 0u,
                                           probe_on_done,
                                           p);
    if (rc == WASMOS_ERR_NONE) {
        p->step = step;
        p->pending = 1;
        p->sent_at = wasmos_sched_ticks();
    }
    return rc;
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
    if (p->fd >= 0 && probe_send_fd(p, PROBE_CLOSE, FS_IPC_CLOSE_REQ) == WASMOS_ERR_NONE)
        return;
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
    const int32_t rc = probe_send_fd(p, PROBE_READ, FS_IPC_READ_REQ);
    if (rc != WASMOS_ERR_NONE)
        probe_finish(p, rc, 0);
}

/* The request in flight ended (wasmos_sys_wasm_fs_done_fn). A request
 * pkg_probe_tick cancelled is ended there. */
static void probe_on_done(void* user, wasmos_sys_wasm_fs_request_t* request, int32_t status) {
    probe_t* p = (probe_t*)user;
    const int ok = status == 0 && request->reply.arg0 >= 0;
    if (status == WASMOS_ERR_CHAN_CANCELLED)
        return;
    p->pending = 0;
    switch (p->step) {
    case PROBE_OPEN:
        if (!ok) {
            probe_finish(p, WASMOS_ERR_WORKBENCH_BAD_PACKAGE, 0);
            return;
        }
        p->fd = request->reply.arg0;
        if (p->assets_done)
            probe_assets_step(p, 0);
        else
            probe_read(p, (uint32_t)sizeof(wasmos_app_header_t) + WASMOS_APP_CAPS_READ_SLACK);
        return;
    case PROBE_READ: {
        const int32_t got = ok ? request->reply.arg0 : 0;
        if (got <= 0 || (uint32_t)got > p->want) {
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

static int32_t probe_start(wasmos_sys_event_loop_t* loop, int32_t fs_endpoint, const char* path,
                           pkg_probe_done_fn done, pkg_probe_assets_fn assets_done, void* user) {
    const size_t path_len = path ? strlen(path) : 0;
    if (!loop || (!done && !assets_done) || fs_endpoint < 0 || path_len == 0 || path[0] != '/')
        return WASMOS_INVAL;
    probe_t* p = (probe_t*)calloc(1, sizeof(*p));
    if (!p)
        return WASMOS_NOMEM;
    p->loop = loop;
    p->fs_endpoint = fs_endpoint;
    p->done = done;
    p->assets_done = assets_done;
    p->limit = assets_done ? PROBE_MAX_ASSET_OFFSET + WASMOS_APP_MAX_ASSET_BYTES : PROBE_MAX_BYTES;
    p->user = user;
    p->fd = -1;
    /* Listed and pending before the send: a send made outside every callback
     * may run other requests' callbacks (wasmos/libsys.h, the callback form),
     * and those find the probe as it is once taken. */
    p->step = PROBE_OPEN;
    p->pending = 1;
    p->sent_at = wasmos_sched_ticks();
    p->next = g_probes;
    g_probes = p;
    const int32_t rc = wasmos_sys_wasm_fs_path_send_cb(
        loop, &p->req, fs_endpoint, FS_IPC_OPEN_REQ, path, O_RDONLY, NULL, 0, probe_on_done, p);
    if (rc != WASMOS_ERR_NONE) {
        probe_unlink(p);
        free(p);
        return rc;
    }
    return WASMOS_ERR_NONE;
}

int32_t pkg_probe_start(wasmos_sys_event_loop_t* loop, int32_t fs_endpoint, const char* path,
                        pkg_probe_done_fn done, void* user) {
    return probe_start(loop, fs_endpoint, path, done, NULL, user);
}

int32_t pkg_probe_assets_start(wasmos_sys_event_loop_t* loop, int32_t fs_endpoint, const char* path,
                               pkg_probe_assets_fn done, void* user) {
    return probe_start(loop, fs_endpoint, path, NULL, done, user);
}

/* A probe's end runs its owner's callback, which may start another probe
 * whose send replaces the loop's fs channel and so ends and frees other
 * probes inside it (wasmos/libsys.h, the callback form): after each end the
 * walk starts over from the list's head. Each pass ends one stalled probe,
 * and a probe started meanwhile has not stalled, so the walk ends. */
void pkg_probe_tick(int32_t now_ticks, int32_t stall_ticks) {
    probe_t* p = g_probes;
    while (p) {
        if (p->pending && now_ticks - p->sent_at > stall_ticks) {
            /* The filesystem stopped answering: give the request up, and the
             * file with it (a CLOSE would not be answered either). */
            wasmos_sys_wasm_fs_request_cancel(&p->req);
            p->pending = 0;
            p->fd = -1;
            probe_finish(p, WASMOS_TIMEOUT, 0);
            p = g_probes;
            continue;
        }
        p = p->next;
    }
}
