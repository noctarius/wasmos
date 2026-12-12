/* app_scan.c - see app_scan.h. */
#include "app_scan.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "wasmos/api.h"
#include "wasmos/ipc.h"
#include "wasmos/wap_meta.h"
#include "wasmos_driver_abi.h"

/* Attempts of a request a backend refused as WASMOS_ERR_FS_BUSY, which
 * abi/errors.yaml marks retryable: it had no free op context. */
#define SCAN_FS_BUSY_RETRIES 8

typedef enum {
    SCAN_IDLE = 0,
    SCAN_CHDIR,   /* to the directory being listed */
    SCAN_LIST,    /* a READDIR chunk of it */
    SCAN_OPEN,    /* the package being read */
    SCAN_READ,    /* a chunk of its prefix */
    SCAN_CLOSE,   /* it */
    SCAN_RESTORE, /* the working directory back to the VFS root */
} scan_step_t;

struct app_scan {
    wasmos_sys_event_loop_t* loop;
    int32_t reply_endpoint;
    int32_t fs_endpoint;
    app_scan_done_fn done;
    void* user;

    scan_step_t step;
    int32_t request_id;   /* the intent in flight, 0 for none */
    int32_t sent_at;      /* scheduler tick it was sent at */
    int32_t busy_retries; /* FS_BUSY answers to the request in flight */

    int32_t buffer; /* the transfer buffer, -1 before it is acquired */
    int32_t grant;  /* fs-manager's READ|WRITE borrow of it */
    int32_t cap;    /* its size */

    char* path;     /* the search path */
    size_t path_at; /* where the next directory starts in it */
    char dir[256];  /* the directory being scanned */
    int32_t cursor; /* READDIR cursor in it, 0 once listed */
    char** names;   /* its packages, listed but not yet read */
    uint32_t names_count, names_cap, names_at;

    int32_t fd;      /* the package open, -1 for none */
    uint8_t* prefix; /* the bytes read from it */
    uint32_t prefix_len, prefix_cap;
    uint32_t need; /* bytes of prefix it takes: the header, then the table's end */
    int header_read;

    app_catalog_t catalog;
};

app_scan_t* app_scan_create(void) {
    app_scan_t* s = (app_scan_t*)calloc(1, sizeof(*s));
    if (s) {
        s->buffer = -1;
        s->fd = -1;
    }
    return s;
}

int app_scan_busy(const app_scan_t* scan) {
    return scan && scan->step != SCAN_IDLE;
}

static void on_reply(void* user, const wasmos_ipc_message_t* msg);
static void next_package(app_scan_t* s);
static void next_directory(app_scan_t* s);

static void names_clear(app_scan_t* s) {
    for (uint32_t i = 0; i < s->names_count; ++i)
        free(s->names[i]);
    s->names_count = 0;
    s->names_at = 0;
}

/* End the scan: release what it holds and report. */
static void finish(app_scan_t* s, int32_t status) {
    /* A package still open when the scan fails is closed without waiting for
     * the answer, which the loop then drops as unclaimed. */
    if (s->fd >= 0)
        (void)wasmos_ipc_send(
            s->fs_endpoint, s->reply_endpoint, FS_IPC_CLOSE_REQ, 0, s->fd, 0, 0, 0);
    s->fd = -1;
    if (s->buffer >= 0)
        (void)wasmos_xfer_buffer_release(s->buffer); /* also ends fs-manager's grant */
    s->buffer = -1;
    s->grant = 0;
    names_clear(s);
    free(s->names);
    s->names = NULL;
    s->names_cap = 0;
    free(s->prefix);
    s->prefix = NULL;
    s->prefix_cap = s->prefix_len = 0;
    free(s->path);
    s->path = NULL;
    s->step = SCAN_IDLE;
    s->request_id = 0;
    app_catalog_t out = s->catalog;
    memset(&s->catalog, 0, sizeof(s->catalog));
    if (status != WASMOS_ERR_NONE)
        app_catalog_clear(&out);
    else
        app_catalog_sort(&out);
    s->done(s->user, &out, status);
}

/* Send `type` with the step's arguments; the reply comes back to on_reply. */
static int32_t send(app_scan_t* s, scan_step_t step, int32_t type, int32_t a0, int32_t a1,
                    int32_t a2, int32_t a3) {
    s->step = step;
    s->sent_at = wasmos_sched_ticks();
    const int32_t rc = wasmos_sys_intent_send(s->loop,
                                              s->fs_endpoint,
                                              s->reply_endpoint,
                                              type,
                                              a0,
                                              a1,
                                              a2,
                                              a3,
                                              on_reply,
                                              s,
                                              &s->request_id);
    if (rc != 0)
        s->request_id = 0;
    return rc;
}

/* Put `path` (`len` bytes, no NUL) in the buffer and send `type` naming it. */
static int32_t send_path(app_scan_t* s, scan_step_t step, int32_t type, const char* path,
                         int32_t len) {
    if (len >= s->cap)
        return WASMOS_ERR_FS_PATH_TOO_LONG;
    if (len > 0 && wasmos_xfer_buffer_write(s->buffer, path, len, 0) != 0)
        return WASMOS_ERR_FS_BUFFER;
    return send(s, step, type, len, 0, s->buffer, s->grant);
}

static int32_t send_read(app_scan_t* s) {
    uint32_t want = s->need - s->prefix_len;
    if (want > (uint32_t)s->cap)
        want = (uint32_t)s->cap;
    return send(s, SCAN_READ, FS_IPC_READ_REQ, s->fd, (int32_t)want, s->buffer, s->grant);
}

static int32_t send_close(app_scan_t* s) {
    return send(s, SCAN_CLOSE, FS_IPC_CLOSE_REQ, s->fd, 0, 0, 0);
}

/* The scan cannot go on: the filesystem refused a send. */
static void fail_send(app_scan_t* s, int32_t rc) {
    finish(s, rc < 0 ? rc : WASMOS_PEER_GONE);
}

/* ---- packages ---------------------------------------------------------------- */

static int ends_with_wap(const char* name, size_t len) {
    return len > 4 && memcmp(name + len - 4, ".wap", 4) == 0;
}

/* Keep the `*.wap` files of a READDIR chunk (`bytes` of lines: a name, a '/'
 * for a directory, a '\n'). */
static int32_t take_listing(app_scan_t* s, int32_t bytes) {
    char* text = (char*)malloc((size_t)bytes + 1u);
    if (!text)
        return WASMOS_NOMEM;
    if (bytes > 0 && wasmos_xfer_buffer_read(s->buffer, text, bytes, 0) != 0) {
        free(text);
        return WASMOS_ERR_FS_BUFFER;
    }
    text[bytes] = '\0';
    for (char* line = text; *line;) {
        char* end = strchr(line, '\n');
        const size_t len = end ? (size_t)(end - line) : strlen(line);
        if (ends_with_wap(line, len)) {
            if (s->names_count == s->names_cap) {
                const uint32_t cap = s->names_cap ? s->names_cap * 2u : 32u;
                char** grown = (char**)realloc(s->names, cap * sizeof(char*));
                if (!grown) {
                    free(text);
                    return WASMOS_NOMEM;
                }
                s->names = grown;
                s->names_cap = cap;
            }
            char* name = (char*)malloc(len + 1u);
            if (!name) {
                free(text);
                return WASMOS_NOMEM;
            }
            memcpy(name, line, len);
            name[len] = '\0';
            s->names[s->names_count++] = name;
        }
        if (!end)
            break;
        line = end + 1;
    }
    free(text);
    return WASMOS_ERR_NONE;
}

static int32_t prefix_reserve(app_scan_t* s, uint32_t size) {
    if (size <= s->prefix_cap)
        return WASMOS_ERR_NONE;
    uint8_t* grown = (uint8_t*)realloc(s->prefix, size);
    if (!grown)
        return WASMOS_NOMEM;
    s->prefix = grown;
    s->prefix_cap = size;
    return WASMOS_ERR_NONE;
}

/* Open the next listed package of the directory, or list on / move on. */
static void next_package(app_scan_t* s) {
    char full[512];
    while (s->names_at < s->names_count) {
        const char* name = s->names[s->names_at++];
        const size_t dl = strlen(s->dir);
        const size_t nl = strlen(name);
        if (dl + 1 + nl >= sizeof(full) || dl + 1 + nl >= (size_t)s->cap)
            continue;
        memcpy(full, s->dir, dl);
        full[dl] = '/';
        memcpy(full + dl + 1, name, nl + 1);
        s->prefix_len = 0;
        s->header_read = 0;
        s->need = (uint32_t)sizeof(wasmos_app_header_t);
        s->busy_retries = 0;
        const int32_t rc = send_path(s, SCAN_OPEN, FS_IPC_OPEN_REQ, full, (int32_t)(dl + 1 + nl));
        if (rc == 0)
            return;
        if (rc != WASMOS_ERR_FS_PATH_TOO_LONG) {
            fail_send(s, rc);
            return;
        }
    }
    names_clear(s);
    if (s->cursor != 0) {
        s->busy_retries = 0;
        if (send(s, SCAN_LIST, FS_IPC_READDIR_REQ, s->cursor, s->cap, s->buffer, s->grant) != 0)
            fail_send(s, WASMOS_PEER_GONE);
        return;
    }
    next_directory(s);
}

/* The package open has its whole prefix: catalog it and close it. */
static void package_read(app_scan_t* s) {
    char full[512];
    wasmos_wap_info_t info;
    if (wasmos_wap_read_header(s->prefix, s->prefix_len, &info) == WASMOS_ERR_NONE &&
        info.asset_count > 0 && s->prefix_len >= info.asset_offset + info.asset_size) {
        const char* name = s->names[s->names_at - 1];
        const int n = snprintf(full, sizeof(full), "%s/%s", s->dir, name);
        if (n > 0 && (size_t)n < sizeof(full)) {
            /* A malformed package is skipped like an unreadable one. */
            (void)app_catalog_add_package(&s->catalog,
                                          full,
                                          s->prefix + info.asset_offset,
                                          info.asset_size,
                                          info.asset_count);
        }
    }
    if (send_close(s) != 0)
        fail_send(s, WASMOS_PEER_GONE);
}

/* ---- directories ---------------------------------------------------------------- */

static void next_directory(app_scan_t* s) {
    while (s->path[s->path_at]) {
        const char* start = s->path + s->path_at;
        const char* colon = strchr(start, ':');
        const size_t len = colon ? (size_t)(colon - start) : strlen(start);
        s->path_at += len + (colon ? 1u : 0u);
        /* Only absolute directories: a relative one would follow this
         * process's working directory, which the scan itself moves. */
        if (len == 0 || start[0] != '/' || len >= sizeof(s->dir))
            continue;
        memcpy(s->dir, start, len);
        s->dir[len] = '\0';
        for (size_t end = len; end > 1 && s->dir[end - 1] == '/'; --end)
            s->dir[end - 1] = '\0';
        s->cursor = 0;
        s->busy_retries = 0;
        const int32_t rc =
            send_path(s, SCAN_CHDIR, FS_IPC_CHDIR_REQ, s->dir, (int32_t)strlen(s->dir));
        if (rc == 0)
            return;
        if (rc != WASMOS_ERR_FS_PATH_TOO_LONG) {
            fail_send(s, rc);
            return;
        }
    }
    /* Every directory is done: leave the VFS root as the working directory. */
    s->busy_retries = 0;
    if (send_path(s, SCAN_RESTORE, FS_IPC_CHDIR_REQ, "", 0) != 0)
        finish(s, WASMOS_ERR_NONE);
}

/* ---- replies ---------------------------------------------------------------------- */

static void on_reply(void* user, const wasmos_ipc_message_t* msg) {
    app_scan_t* s = (app_scan_t*)user;
    const int ok = msg->type == FS_IPC_RESP && msg->arg0 >= 0;
    s->request_id = 0;
    if (msg->type == FS_IPC_ERROR && msg->arg0 == WASMOS_ERR_FS_BUSY &&
        ++s->busy_retries <= SCAN_FS_BUSY_RETRIES) {
        /* The same request again; nothing in the buffer has changed. */
        switch (s->step) {
        case SCAN_CHDIR:
            (void)send_path(s, SCAN_CHDIR, FS_IPC_CHDIR_REQ, s->dir, (int32_t)strlen(s->dir));
            break;
        case SCAN_LIST:
            (void)send(s, SCAN_LIST, FS_IPC_READDIR_REQ, s->cursor, s->cap, s->buffer, s->grant);
            break;
        case SCAN_OPEN:
            s->names_at--;
            next_package(s);
            break;
        case SCAN_READ:
            (void)send_read(s);
            break;
        case SCAN_CLOSE:
            (void)send_close(s);
            break;
        case SCAN_RESTORE:
            (void)send_path(s, SCAN_RESTORE, FS_IPC_CHDIR_REQ, "", 0);
            break;
        case SCAN_IDLE:
            break;
        }
        if (s->request_id == 0 && s->step != SCAN_IDLE)
            fail_send(s, WASMOS_PEER_GONE);
        return;
    }
    s->busy_retries = 0;
    switch (s->step) {
    case SCAN_CHDIR:
        if (!ok) {
            next_directory(s); /* a directory that is not there is skipped */
            return;
        }
        if (send(s, SCAN_LIST, FS_IPC_READDIR_REQ, 0, s->cap, s->buffer, s->grant) != 0)
            fail_send(s, WASMOS_PEER_GONE);
        return;
    case SCAN_LIST: {
        if (!ok) {
            names_clear(s);
            next_directory(s);
            return;
        }
        const int32_t rc = take_listing(s, msg->arg1);
        if (rc != WASMOS_ERR_NONE) {
            finish(s, rc);
            return;
        }
        s->cursor = msg->arg3; /* 0 once the directory is listed to its end */
        next_package(s);
        return;
    }
    case SCAN_OPEN:
        if (!ok) {
            next_package(s); /* an unreadable package is skipped */
            return;
        }
        s->fd = msg->arg0;
        if (prefix_reserve(s, s->need) != WASMOS_ERR_NONE || send_read(s) != 0)
            fail_send(s, WASMOS_NOMEM);
        return;
    case SCAN_READ: {
        const int32_t got = ok ? msg->arg0 : 0;
        if (got <= 0 ||
            wasmos_xfer_buffer_read(s->buffer, s->prefix + s->prefix_len, got, 0) != 0) {
            if (send_close(s) != 0) /* short or failed: not a package to list */
                fail_send(s, WASMOS_PEER_GONE);
            return;
        }
        s->prefix_len += (uint32_t)got;
        if (s->prefix_len < s->need) {
            if (send_read(s) != 0)
                fail_send(s, WASMOS_PEER_GONE);
            return;
        }
        if (!s->header_read) {
            wasmos_wap_info_t info;
            s->header_read = 1;
            if (wasmos_wap_read_header(s->prefix, s->prefix_len, &info) != WASMOS_ERR_NONE ||
                info.asset_count == 0) {
                if (send_close(s) != 0) /* no app manifest: nothing to read */
                    fail_send(s, WASMOS_PEER_GONE);
                return;
            }
            s->need = info.asset_offset + info.asset_size;
            if (s->prefix_len < s->need) {
                if (prefix_reserve(s, s->need) != WASMOS_ERR_NONE || send_read(s) != 0)
                    fail_send(s, WASMOS_NOMEM);
                return;
            }
        }
        package_read(s);
        return;
    }
    case SCAN_CLOSE:
        s->fd = -1;
        next_package(s);
        return;
    case SCAN_RESTORE:
        finish(s, WASMOS_ERR_NONE);
        return;
    case SCAN_IDLE:
        return;
    }
}

/* ---- control ----------------------------------------------------------------------- */

int32_t app_scan_start(app_scan_t* scan, wasmos_sys_event_loop_t* loop, int32_t reply_endpoint,
                       int32_t fs_endpoint, const char* app_path, app_scan_done_fn done,
                       void* user) {
    if (!scan || !loop || !done || !app_path || fs_endpoint < 0)
        return WASMOS_INVAL;
    if (scan->step != SCAN_IDLE)
        return WASMOS_AGAIN;
    scan->loop = loop;
    scan->reply_endpoint = reply_endpoint;
    scan->fs_endpoint = fs_endpoint;
    scan->done = done;
    scan->user = user;
    scan->path = strdup(app_path);
    scan->path_at = 0;
    scan->fd = -1;
    if (!scan->path)
        return WASMOS_NOMEM;
    scan->cap = wasmos_xfer_buffer_size();
    scan->buffer = scan->cap > 0 ? wasmos_xfer_buffer_acquire(scan->cap) : WASMOS_NOMEM;
    if (scan->buffer < 0) {
        const int32_t rc = scan->buffer;
        scan->buffer = -1;
        free(scan->path);
        scan->path = NULL;
        return rc;
    }
    scan->grant = wasmos_xfer_buffer_borrow(
        fs_endpoint, scan->buffer, WASMOS_BUFFER_GRANT_READ | WASMOS_BUFFER_GRANT_WRITE);
    if (scan->grant < 0) {
        const int32_t rc = scan->grant;
        (void)wasmos_xfer_buffer_release(scan->buffer);
        scan->buffer = -1;
        free(scan->path);
        scan->path = NULL;
        return rc;
    }
    /* From here every failure is reported through `done`. */
    scan->step = SCAN_RESTORE; /* not idle while the first request is set up */
    next_directory(scan);
    return WASMOS_ERR_NONE;
}

void app_scan_check_stall(app_scan_t* scan, int32_t now_ticks, int32_t limit_ticks) {
    if (!scan || scan->step == SCAN_IDLE || scan->request_id == 0)
        return;
    if (now_ticks - scan->sent_at <= limit_ticks)
        return;
    wasmos_sys_intent_cancel(scan->loop, scan->request_id);
    scan->request_id = 0;
    finish(scan, WASMOS_TIMEOUT);
}
