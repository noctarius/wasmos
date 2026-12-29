/* app_scan.c - see app_scan.h. */
#include "app_scan.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>

#include "wasmos/api.h"
#include "wasmos/ipc.h"
#include "wasmos/wap_meta.h"

/* Times a request fs-manager refused as WASMOS_ERR_FS_CLIENT_INFLIGHT (the one
 * retryable fs code: this process already has 16 plain-IPC requests in flight,
 * docs/architecture/33-completion-ports.md, "Plain IPC") is sent again, each
 * after a pause of SCAN_INFLIGHT_PAUSE_TICKS scheduler ticks, before the scan
 * fails. WASMOS_ERR_FS_BUSY is final. */
#define SCAN_FS_INFLIGHT_RETRIES 8
#define SCAN_INFLIGHT_PAUSE_TICKS 10

/* The packer places the asset table right after the header's own sections
 * (name, entry, dependencies, capabilities, hints, regions), which are small,
 * and bounds the table by WASMOS_APP_MAX_ASSET_BYTES; a header naming a table
 * further out than that is not a package to read. */
#define SCAN_MAX_ASSET_OFFSET WASMOS_APP_MAX_ASSET_BYTES

typedef enum {
    SCAN_IDLE = 0,
    SCAN_CHDIR,   /* to the directory being listed */
    SCAN_LIST,    /* a READDIR chunk of it */
    SCAN_OPEN,    /* the package being read */
    SCAN_READ,    /* a chunk of its prefix */
    SCAN_CLOSE,   /* it */
    SCAN_LINK,    /* a desktop link, followed: whether it leads to a directory */
    SCAN_RESTORE, /* the working directory back to the VFS root */
} scan_step_t;

struct app_scan {
    wasmos_sys_event_loop_t* loop;
    int32_t reply_endpoint;
    int32_t fs_endpoint;
    app_scan_done_fn done;
    void* user;
    app_scan_lookup_fn lookup; /* NULL: every package is read */
    void* lookup_user;

    scan_step_t step;
    int32_t request_id;       /* the intent in flight, 0 for none */
    int32_t sent_at;          /* scheduler tick it was sent at */
    int32_t inflight_retries; /* FS_CLIENT_INFLIGHT answers to the current request */
    int32_t retry_at;         /* tick to send it again at, 0 when not waiting */
    int32_t moved;            /* the working directory is not the root */
    int32_t status;           /* what the scan ends with once restored */

    int32_t buffer; /* the transfer buffer, -1 before it is acquired */
    int32_t grant;  /* fs-manager's READ|WRITE borrow of it */
    int32_t cap;    /* its size */

    uint32_t what;     /* APP_SCAN_* */
    int apps_dropped;  /* app_scan_drop_apps: the search path is not wanted */
    uint32_t steps;    /* answers taken since app_scan_create (app_scan_steps) */
    char* path;        /* the search path, empty when the apps are not asked for */
    size_t path_at;    /* where the next directory starts in it */
    char* desktop_dir; /* the desktop directory, NULL when not asked for */
    int in_desktop;    /* the directory being scanned is the desktop */
    char dir[256];     /* the directory being scanned */
    int32_t cursor;    /* READDIR cursor in it, 0 once listed */
    char** names;      /* its packages, listed but not yet read */
    uint32_t names_count, names_cap, names_at;

    char file[512];  /* the package being read */
    int32_t fd;      /* it, open; -1 for none */
    uint8_t* prefix; /* the bytes read from it */
    uint32_t prefix_len, prefix_cap;
    uint32_t need; /* bytes of prefix it takes: the header, then the table's end */
    uint32_t want; /* bytes the READ in flight asked for */
    int header_read;
    uint32_t link_at; /* the desktop entry SCAN_LINK asks about */

    app_catalog_t catalog;
    desktop_listing_t desktop;
};

app_scan_t* app_scan_create(void) {
    app_scan_t* s = (app_scan_t*)calloc(1, sizeof(*s));
    if (s) {
        s->buffer = -1;
        s->fd = -1;
    }
    return s;
}

int32_t app_scan_set_lookup(app_scan_t* scan, app_scan_lookup_fn lookup, void* user) {
    if (!scan)
        return WASMOS_INVAL;
    if (scan->step != SCAN_IDLE)
        return WASMOS_AGAIN;
    scan->lookup = lookup;
    scan->lookup_user = user;
    return WASMOS_ERR_NONE;
}

int app_scan_busy(const app_scan_t* scan) {
    return scan && scan->step != SCAN_IDLE;
}

/* The search path was dropped and the scan is still in it: a reply moves on to
 * the desktop directory or the root rather than further into it. */
static int in_dropped_path(const app_scan_t* s) {
    return s->apps_dropped && !s->in_desktop;
}

static void on_reply(void* user, const wasmos_ipc_message_t* msg);
static void next_package(app_scan_t* s);
static void package_add(app_scan_t* s, const uint8_t* prefix, uint32_t len);
static void next_link(app_scan_t* s);
static void next_directory(app_scan_t* s);

static void names_clear(app_scan_t* s) {
    for (uint32_t i = 0; i < s->names_count; ++i)
        free(s->names[i]);
    s->names_count = 0;
    s->names_at = 0;
}

/* Close the package open without waiting for the answer, which the loop then
 * drops as unclaimed. */
static void drop_fd(app_scan_t* s) {
    if (s->fd >= 0)
        (void)wasmos_ipc_send(
            s->fs_endpoint, s->reply_endpoint, FS_IPC_CLOSE_REQ, 0, s->fd, 0, 0, 0);
    s->fd = -1;
}

/* End the scan: release what it holds and report. */
static void finish(app_scan_t* s, int32_t status) {
    drop_fd(s);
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
    free(s->desktop_dir);
    s->desktop_dir = NULL;
    s->in_desktop = 0;
    s->step = SCAN_IDLE;
    s->request_id = 0;
    s->retry_at = 0;
    app_scan_result_t out;
    out.what = s->what;
    out.catalog = s->catalog;
    out.desktop = s->desktop;
    memset(&s->catalog, 0, sizeof(s->catalog));
    memset(&s->desktop, 0, sizeof(s->desktop));
    if (status != WASMOS_ERR_NONE) {
        app_catalog_clear(&out.catalog);
        desktop_listing_clear(&out.desktop);
    } else {
        app_catalog_sort(&out.catalog);
        app_catalog_sort(&out.desktop.packages);
    }
    s->done(s->user, &out, status);
}

void desktop_listing_clear(desktop_listing_t* listing) {
    if (!listing)
        return;
    for (uint32_t i = 0; i < listing->count; ++i)
        free(listing->items[i].name);
    free(listing->items);
    app_catalog_clear(&listing->packages);
    memset(listing, 0, sizeof(*listing));
}

/* Send `type` with the step's arguments; the reply comes back to on_reply.
 * A failed send leaves no intent in flight. */
/* TODO(#1062): this request goes to fs-manager as plain IPC, which fs-manager
 * serves only up to its client cap and refuses with WASMOS_FULL when its
 * queue is full; it moves to the fs channel (the libsys fs layer) in PR 4. */
static int32_t send(app_scan_t* s, scan_step_t step, int32_t type, int32_t a0, int32_t a1,
                    int32_t a2, int32_t a3) {
    s->step = step;
    s->sent_at = wasmos_sched_ticks();
    s->retry_at = 0;
    if (wasmos_sys_intent_send(s->loop,
                               s->fs_endpoint,
                               s->reply_endpoint,
                               type,
                               a0,
                               a1,
                               a2,
                               a3,
                               on_reply,
                               s,
                               &s->request_id) != 0) {
        s->request_id = 0;
        return WASMOS_PEER_GONE;
    }
    return WASMOS_ERR_NONE;
}

/* Put `path` (NUL-terminated; empty names the root) in the buffer and send
 * `type` naming it. */
static int32_t send_path(app_scan_t* s, scan_step_t step, int32_t type, const char* path) {
    const int32_t len = (int32_t)strlen(path);
    if (len >= s->cap)
        return WASMOS_ERR_FS_PATH_TOO_LONG;
    if (len > 0 && wasmos_xfer_buffer_write(s->buffer, path, len, 0) != 0)
        return WASMOS_ERR_FS_BUFFER;
    return send(s, step, type, len, 0, s->buffer, s->grant);
}

static int32_t send_list(app_scan_t* s) {
    return send(s, SCAN_LIST, FS_IPC_READDIR_REQ, s->cursor, s->cap, s->buffer, s->grant);
}

static int32_t send_read(app_scan_t* s) {
    s->want = s->need - s->prefix_len;
    if (s->want > (uint32_t)s->cap)
        s->want = (uint32_t)s->cap;
    return send(s, SCAN_READ, FS_IPC_READ_REQ, s->fd, (int32_t)s->want, s->buffer, s->grant);
}

static int32_t send_close(app_scan_t* s) {
    return send(s, SCAN_CLOSE, FS_IPC_CLOSE_REQ, s->fd, 0, 0, 0);
}

/* The current step's request, again (after FS_CLIENT_INFLIGHT). */
static int32_t resend(app_scan_t* s) {
    switch (s->step) {
    case SCAN_CHDIR:
        return send_path(s, SCAN_CHDIR, FS_IPC_CHDIR_REQ, s->dir);
    case SCAN_LIST:
        return send_list(s);
    case SCAN_OPEN:
        return send_path(s, SCAN_OPEN, FS_IPC_OPEN_REQ, s->file);
    case SCAN_READ:
        return send_read(s);
    case SCAN_CLOSE:
        return send_close(s);
    case SCAN_LINK:
        return send_path(s, SCAN_LINK, FS_IPC_STAT_REQ, s->file);
    case SCAN_RESTORE:
        return send_path(s, SCAN_RESTORE, FS_IPC_CHDIR_REQ, "");
    case SCAN_IDLE:
        break;
    }
    return WASMOS_INVAL;
}

/* The scan cannot go on. It ends with `status`, after moving the working
 * directory back to the root when it is elsewhere and the filesystem still
 * takes requests. */
static void fail(app_scan_t* s, int32_t status) {
    if (s->moved && s->step != SCAN_RESTORE && s->buffer >= 0) {
        s->status = status;
        drop_fd(s);
        s->inflight_retries = 0;
        if (send_path(s, SCAN_RESTORE, FS_IPC_CHDIR_REQ, "") == WASMOS_ERR_NONE)
            return;
    }
    finish(s, status);
}

/* ---- packages ---------------------------------------------------------------- */

/* Whether `name` ends in ".wap", in any case: a FAT volume without long names
 * lists a file in capitals. */
static int ends_with_wap(const char* name, size_t len) {
    if (len <= 4)
        return 0;
    for (size_t i = 0; i < 4; ++i) {
        char c = name[len - 4 + i];
        if (c >= 'A' && c <= 'Z')
            c = (char)(c + ('a' - 'A'));
        if (c != ".wap"[i])
            return 0;
    }
    return 1;
}

/* Record one desktop entry: `len` bytes of `line`, a trailing "/" marking a
 * directory and a trailing "/@" a symbolic link, a file until the STAT that
 * follows it (SCAN_LINK) finds a directory. Names starting with '.' are not
 * shown. */
static int32_t desktop_add(app_scan_t* s, const char* line, size_t len) {
    const uint8_t is_link = len >= 2 && line[len - 2] == '/' && line[len - 1] == '@';
    const uint8_t is_dir = !is_link && len > 0 && line[len - 1] == '/';
    if (is_link)
        len -= 2;
    else if (is_dir)
        --len;
    if (len == 0 || line[0] == '.')
        return WASMOS_ERR_NONE;
    desktop_listing_t* d = &s->desktop;
    if (d->count == d->capacity) {
        const uint32_t cap = d->capacity ? d->capacity * 2u : 16u;
        desktop_entry_t* grown = (desktop_entry_t*)realloc(d->items, cap * sizeof(*grown));
        if (!grown)
            return WASMOS_NOMEM;
        d->items = grown;
        d->capacity = cap;
    }
    char* name = (char*)malloc(len + 1u);
    if (!name)
        return WASMOS_NOMEM;
    memcpy(name, line, len);
    name[len] = '\0';
    d->items[d->count++] = (desktop_entry_t){name, is_dir, is_link};
    return WASMOS_ERR_NONE;
}

/* Keep the `*.wap` files of a READDIR chunk (`bytes` of lines: a name, a '/'
 * for a directory, a '\n'), and in the desktop directory every entry. */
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
        if (s->in_desktop) {
            const int32_t rc = desktop_add(s, line, len);
            if (rc != WASMOS_ERR_NONE) {
                free(text);
                return rc;
            }
        }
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
    while (s->names_at < s->names_count) {
        const char* name = s->names[s->names_at++];
        const int n = snprintf(s->file, sizeof(s->file), "%s/%s", s->dir, name);
        if (n <= 0 || (size_t)n >= sizeof(s->file))
            continue; /* a path this long is not a package to list */
        const uint8_t* known = NULL;
        uint32_t known_len = 0;
        if (s->lookup && !s->in_desktop && s->lookup(s->lookup_user, s->file, &known, &known_len)) {
            if (known_len > 0)
                package_add(s, known, known_len);
            continue;
        }
        s->prefix_len = 0;
        s->header_read = 0;
        s->need = (uint32_t)sizeof(wasmos_app_header_t);
        s->inflight_retries = 0;
        const int32_t rc = send_path(s, SCAN_OPEN, FS_IPC_OPEN_REQ, s->file);
        if (rc == WASMOS_ERR_NONE)
            return;
        if (rc != WASMOS_ERR_FS_PATH_TOO_LONG) {
            fail(s, rc);
            return;
        }
    }
    names_clear(s);
    if (s->cursor != 0) {
        s->inflight_retries = 0;
        const int32_t rc = send_list(s);
        if (rc != WASMOS_ERR_NONE)
            fail(s, rc);
        return;
    }
    if (s->in_desktop) {
        s->link_at = 0;
        next_link(s);
        return;
    }
    next_directory(s);
}

/* STAT, following it, the next desktop link from s->link_at on; once none is
 * left, move on. A link whose path does not fit stays a file. */
static void next_link(app_scan_t* s) {
    for (; s->link_at < s->desktop.count; ++s->link_at) {
        const desktop_entry_t* d = &s->desktop.items[s->link_at];
        if (!d->is_link)
            continue;
        const int n = snprintf(s->file, sizeof(s->file), "%s/%s", s->dir, d->name);
        if (n <= 0 || (size_t)n >= sizeof(s->file))
            continue;
        s->inflight_retries = 0;
        const int32_t rc = send_path(s, SCAN_LINK, FS_IPC_STAT_REQ, s->file);
        if (rc == WASMOS_ERR_NONE)
            return;
        if (rc != WASMOS_ERR_FS_PATH_TOO_LONG) {
            fail(s, rc);
            return;
        }
    }
    next_directory(s);
}

/* Done with the package open: close it, and move on when that is answered. */
static void close_package(app_scan_t* s) {
    s->inflight_retries = 0;
    const int32_t rc = send_close(s);
    if (rc != WASMOS_ERR_NONE)
        fail(s, rc);
}

/* Catalog the package s->file from `len` bytes of its prefix, when they hold
 * its whole asset table. A malformed package is skipped like an unreadable
 * one. */
static void package_add(app_scan_t* s, const uint8_t* prefix, uint32_t len) {
    wasmos_wap_info_t info;
    if (wasmos_wap_read_header(prefix, len, &info) != WASMOS_ERR_NONE || info.asset_count == 0 ||
        info.asset_offset > SCAN_MAX_ASSET_OFFSET || info.asset_size > WASMOS_APP_MAX_ASSET_BYTES ||
        len < info.asset_offset + info.asset_size)
        return;
    app_catalog_t* catalog = s->in_desktop ? &s->desktop.packages : &s->catalog;
    const uint32_t first = catalog->count;
    (void)app_catalog_add_package(
        catalog, s->file, prefix + info.asset_offset, info.asset_size, info.asset_count);
    /* The capability records precede the asset table, so the prefix holds
     * them: what the workbench decides a launch by (#557). */
    uint32_t mask = 0;
    const int known = wasmos_wap_cap_mask(prefix, len, &mask, NULL) == WASMOS_ERR_NONE;
    for (uint32_t i = first; i < catalog->count; ++i) {
        catalog->items[i].cap_mask = mask;
        catalog->items[i].caps_known = (uint8_t)known;
    }
}

/* The package open has its whole prefix: catalog it and close it. */
static void package_read(app_scan_t* s) {
    package_add(s, s->prefix, s->prefix_len);
    close_package(s);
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
        s->inflight_retries = 0;
        const int32_t rc = send_path(s, SCAN_CHDIR, FS_IPC_CHDIR_REQ, s->dir);
        if (rc == WASMOS_ERR_NONE)
            return;
        if (rc != WASMOS_ERR_FS_PATH_TOO_LONG) {
            fail(s, rc);
            return;
        }
    }
    /* The search path is done: the desktop directory last, when asked for. */
    if (s->desktop_dir && !s->in_desktop) {
        const size_t len = strlen(s->desktop_dir);
        s->in_desktop = 1;
        if (len > 0 && s->desktop_dir[0] == '/' && len < sizeof(s->dir)) {
            memcpy(s->dir, s->desktop_dir, len + 1u);
            s->cursor = 0;
            s->inflight_retries = 0;
            const int32_t rc = send_path(s, SCAN_CHDIR, FS_IPC_CHDIR_REQ, s->dir);
            if (rc == WASMOS_ERR_NONE)
                return;
            if (rc != WASMOS_ERR_FS_PATH_TOO_LONG) {
                fail(s, rc);
                return;
            }
        }
    }
    /* Every directory is done: leave the VFS root as the working directory. */
    s->status = WASMOS_ERR_NONE;
    s->inflight_retries = 0;
    const int32_t rc = send_path(s, SCAN_RESTORE, FS_IPC_CHDIR_REQ, "");
    if (rc != WASMOS_ERR_NONE)
        finish(s, rc);
}

/* ---- replies ---------------------------------------------------------------------- */

static void on_reply(void* user, const wasmos_ipc_message_t* msg) {
    app_scan_t* s = (app_scan_t*)user;
    const int ok = msg->type == FS_IPC_RESP && msg->arg0 >= 0;
    s->request_id = 0;
    s->steps++;
    if (msg->type == FS_IPC_ERROR && msg->arg0 == WASMOS_ERR_FS_CLIENT_INFLIGHT) {
        if (++s->inflight_retries > SCAN_FS_INFLIGHT_RETRIES) {
            fail(s, WASMOS_ERR_FS_CLIENT_INFLIGHT);
            return;
        }
        /* Sent again by app_scan_tick once the pause is over; nothing in the
         * buffer the request names has changed. */
        s->retry_at = wasmos_sched_ticks() + SCAN_INFLIGHT_PAUSE_TICKS;
        if (s->retry_at == 0)
            s->retry_at = 1;
        return;
    }
    s->inflight_retries = 0;
    switch (s->step) {
    case SCAN_CHDIR:
        if (!ok) {
            next_directory(s); /* a directory that is not there is skipped */
            return;
        }
        s->moved = 1;
        if (in_dropped_path(s)) {
            next_directory(s);
            return;
        }
        if (s->in_desktop)
            s->desktop.found = 1;
        if (send_list(s) != WASMOS_ERR_NONE)
            fail(s, WASMOS_PEER_GONE);
        return;
    case SCAN_LIST: {
        if (in_dropped_path(s)) {
            next_directory(s);
            return;
        }
        if (!ok || msg->arg1 < 0 || msg->arg1 > s->cap) {
            names_clear(s);
            next_directory(s); /* a directory that cannot be listed is skipped */
            return;
        }
        const int32_t rc = take_listing(s, msg->arg1);
        if (rc != WASMOS_ERR_NONE) {
            fail(s, rc);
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
        if (in_dropped_path(s) || prefix_reserve(s, s->need) != WASMOS_ERR_NONE) {
            close_package(s); /* dropped, or memory is short for even its header */
            return;
        }
        if (send_read(s) != WASMOS_ERR_NONE)
            fail(s, WASMOS_PEER_GONE);
        return;
    case SCAN_READ: {
        if (in_dropped_path(s)) {
            close_package(s);
            return;
        }
        const int32_t got = ok ? msg->arg0 : 0;
        if (got <= 0 || (uint32_t)got > s->want ||
            wasmos_xfer_buffer_read(s->buffer, s->prefix + s->prefix_len, got, 0) != 0) {
            close_package(s); /* short, failed or oversized: not a package to list */
            return;
        }
        s->prefix_len += (uint32_t)got;
        if (s->prefix_len < s->need) {
            if (send_read(s) != WASMOS_ERR_NONE)
                fail(s, WASMOS_PEER_GONE);
            return;
        }
        if (!s->header_read) {
            wasmos_wap_info_t info;
            s->header_read = 1;
            if (wasmos_wap_read_header(s->prefix, s->prefix_len, &info) != WASMOS_ERR_NONE ||
                info.asset_count == 0 || info.asset_offset > SCAN_MAX_ASSET_OFFSET ||
                info.asset_size > WASMOS_APP_MAX_ASSET_BYTES) {
                close_package(s); /* no app manifest, or not a sane package */
                return;
            }
            s->need = info.asset_offset + info.asset_size;
            if (s->prefix_len < s->need) {
                if (prefix_reserve(s, s->need) != WASMOS_ERR_NONE) {
                    close_package(s); /* skipped: its assets do not fit */
                    return;
                }
                if (send_read(s) != WASMOS_ERR_NONE)
                    fail(s, WASMOS_PEER_GONE);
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
    case SCAN_LINK:
        /* A link that leads nowhere stays a file: opening it reports why. */
        if (ok && ((uint32_t)msg->arg1 & S_IFMT) == S_IFDIR)
            s->desktop.items[s->link_at].is_dir = 1;
        s->link_at++;
        next_link(s);
        return;
    case SCAN_RESTORE:
        if (ok)
            s->moved = 0;
        finish(s, s->status != WASMOS_ERR_NONE ? s->status : (ok ? WASMOS_ERR_NONE : msg->arg0));
        return;
    case SCAN_IDLE:
        return;
    }
}

/* ---- control ----------------------------------------------------------------------- */

int32_t app_scan_start(app_scan_t* scan, wasmos_sys_event_loop_t* loop, int32_t reply_endpoint,
                       int32_t fs_endpoint, uint32_t what, const char* app_path,
                       const char* desktop_dir, app_scan_done_fn done, void* user) {
    if (!scan || !loop || !done || fs_endpoint < 0 ||
        (what & (APP_SCAN_APPS | APP_SCAN_DESKTOP)) == 0 || ((what & APP_SCAN_APPS) && !app_path) ||
        ((what & APP_SCAN_DESKTOP) && !desktop_dir))
        return WASMOS_INVAL;
    if (scan->step != SCAN_IDLE)
        return WASMOS_AGAIN;
    scan->loop = loop;
    scan->reply_endpoint = reply_endpoint;
    scan->fs_endpoint = fs_endpoint;
    scan->done = done;
    scan->user = user;
    scan->what = what;
    scan->apps_dropped = 0;
    scan->path = strdup((what & APP_SCAN_APPS) ? app_path : "");
    scan->path_at = 0;
    scan->desktop_dir = (what & APP_SCAN_DESKTOP) ? strdup(desktop_dir) : NULL;
    scan->in_desktop = 0;
    scan->fd = -1;
    scan->status = WASMOS_ERR_NONE;
    if (!scan->path || ((what & APP_SCAN_DESKTOP) && !scan->desktop_dir)) {
        free(scan->path);
        free(scan->desktop_dir);
        scan->path = NULL;
        scan->desktop_dir = NULL;
        return WASMOS_NOMEM;
    }
    scan->cap = wasmos_xfer_buffer_size();
    scan->buffer = scan->cap > 0 ? wasmos_xfer_buffer_acquire(scan->cap) : WASMOS_NOMEM;
    if (scan->buffer < 0) {
        const int32_t rc = scan->buffer;
        scan->buffer = -1;
        free(scan->path);
        free(scan->desktop_dir);
        scan->path = NULL;
        scan->desktop_dir = NULL;
        return rc;
    }
    scan->grant = wasmos_xfer_buffer_borrow(
        fs_endpoint, scan->buffer, WASMOS_BUFFER_GRANT_READ | WASMOS_BUFFER_GRANT_WRITE);
    if (scan->grant < 0) {
        const int32_t rc = scan->grant;
        (void)wasmos_xfer_buffer_release(scan->buffer);
        scan->buffer = -1;
        free(scan->path);
        free(scan->desktop_dir);
        scan->path = NULL;
        scan->desktop_dir = NULL;
        return rc;
    }
    /* From here every outcome is reported through `done`. */
    scan->step = SCAN_CHDIR; /* not idle while the first request is set up */
    next_directory(scan);
    return WASMOS_ERR_NONE;
}

uint32_t app_scan_steps(const app_scan_t* scan) {
    return scan ? scan->steps : 0u;
}

void app_scan_drop_apps(app_scan_t* scan) {
    if (!scan || scan->step == SCAN_IDLE || !(scan->what & APP_SCAN_APPS) || scan->in_desktop)
        return;
    scan->what &= ~APP_SCAN_APPS;
    scan->apps_dropped = 1;
    scan->path_at = strlen(scan->path);
    names_clear(scan);
    scan->cursor = 0;
    app_catalog_clear(&scan->catalog);
}

void app_scan_tick(app_scan_t* scan, int32_t now_ticks, int32_t stall_ticks) {
    if (!scan || scan->step == SCAN_IDLE)
        return;
    if (scan->retry_at != 0) {
        if (now_ticks - scan->retry_at < 0)
            return;
        if (in_dropped_path(scan) && (scan->step == SCAN_CHDIR || scan->step == SCAN_LIST ||
                                      scan->step == SCAN_OPEN || scan->step == SCAN_READ)) {
            /* The search path was dropped while the request waited: it is not
             * asked again. A package the READ was for is still closed. */
            scan->retry_at = 0;
            scan->inflight_retries = 0;
            if (scan->step == SCAN_READ)
                close_package(scan);
            else
                next_directory(scan);
            return;
        }
        const int32_t rc = resend(scan);
        if (rc != WASMOS_ERR_NONE)
            fail(scan, rc);
        return;
    }
    if (scan->request_id == 0 || now_ticks - scan->sent_at <= stall_ticks)
        return;
    /* The filesystem stopped answering: nothing more is asked of it, so the
     * working directory stays where the scan left it. */
    wasmos_sys_intent_cancel(scan->loop, scan->request_id);
    scan->request_id = 0;
    finish(scan, WASMOS_TIMEOUT);
}
