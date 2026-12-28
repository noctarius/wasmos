/* filechooser - the system file chooser: one dialog, shown for any app that
 * asks (docs/architecture/20-graphics-framebuffer-and-compositor.md, "File
 * Chooser").
 *
 * A libui window that lives as long as the process and is opened INVISIBLE.
 * The service registers the name "filechooser" with the window's own
 * endpoint, so FILECHOOSER_IPC_OPEN_REQ arrives on the window's loop beside
 * the compositor's events and every request this process makes: fs-manager's
 * answers, the registry's. Nothing here waits for a reply; each request
 * records what its answer belongs to and returns to the loop.
 *
 * A request is the client's: a wasmos_filechooser_request_t and its strings in
 * a buffer the client owns and lends READ|WRITE. The descriptor and strings
 * are copied out when the request arrives, and the answer -- the chosen path,
 * NUL-terminated, a path list of one -- is written back into the client's
 * region at result_off, after which the reply is sent. Requests are served
 * one at a time, in arrival order: the dialog shows for the first, the rest
 * wait. A requester that ends (its endpoint hangs up) withdraws its requests;
 * if the dialog is showing for it, the dialog hides.
 *
 * The dialog: an Up button and the current directory, the directory's
 * entries (folders first, then the files the request's filters allow), a
 * name field, and Cancel / Open. A symbolic link carries the link arrow
 * (UI_BADGE_LINK) and shows as what it leads to: a STAT that follows it,
 * before the listing shows, decides whether it is a folder; one that leads
 * nowhere is a file. A double click opens a folder or chooses a
 * file; a single click on a file puts its name in the field. Enter or Open
 * takes the field: a path naming a directory opens it (CHDIR), anything else
 * is chosen as a file if STAT finds it.
 * With WASMOS_FILECHOOSER_FLAG_DIRECTORY, Open with an empty field chooses
 * the directory shown. Cancel or the window's close button answers
 * FILECHOOSER.CANCELLED; the window hides and the process stays.
 *
 * The working directory is fs-manager's, per connection: a CHDIR moves it and
 * answers with the canonical path, READDIR lists it in chunks into a buffer
 * this process owns.
 *
 * What the dialog does is logged ("[filechooser] ..."): a request shown, a
 * directory listed (with how many of its entries are folders), a typed path taken and whether it
 * was found, a path chosen, a request cancelled. Tests observe those lines. */
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>

#include "wasmos/api.h"
#include "wasmos/gfx_ipc.h"
#include "wasmos/ipc.h"
#include "wasmos/libui.h"
#include "wasmos/startup.h"
#include "wasmos_driver_abi.h"

#define FC_W 520
#define FC_H 380
#define FC_PATH_MAX 256
#define FC_TITLE_MAX 48
#define FC_FILTER_MAX 128
#define FC_ROW_H 24
#define FC_ICON_PX 16
#define FC_BAR_H 40
#define FC_FIELD_H 30
#define FC_BUTTONS_H 40
#define FC_BUTTON_W 90
#define FC_LIST_H (FC_H - FC_BAR_H - FC_FIELD_H - FC_BUTTONS_H - 4 * 8)
/* Attempts of a request fs-manager refused as WASMOS_ERR_FS_CLIENT_INFLIGHT,
 * the one retryable fs code: this process already has 16 plain-IPC requests
 * in flight (docs/architecture/33-completion-ports.md, "Plain IPC").
 * WASMOS_ERR_FS_BUSY is final. */
#define FC_FS_INFLIGHT_RETRIES 8
/* Requests one client may have waiting at a time. */
#define FC_REQUESTS_PER_CLIENT 4

/* Explorer's palette (src/utils/explorer/explorer.c). */
#define COLOR_WINDOW 0xFF121821u
#define COLOR_BAR 0xFF171E29u
#define COLOR_FIELD 0xFF0E131Au
#define COLOR_BORDER 0xFF2A3546u
#define COLOR_HOVER 0xFF232D3Cu
#define COLOR_SELECTED 0xFF2A4E7Eu
#define COLOR_TEXT 0xFFE4EAF2u
#define COLOR_MUTED 0xFF8798ADu
#define COLOR_ACCENT 0xFF2F6FB5u
#define COLOR_ICON_FOLDER 0xFF5B9BE6u
#define COLOR_ICON_FILE 0xFF8798ADu

static ui_context_t g_ctx;
static int32_t g_proc_endpoint = -1;
static int32_t g_fs_endpoint = -1;
static int g_window_ready;

/* Component ids. */
static int32_t g_up_id, g_path_id, g_list_id, g_name_id, g_status_id, g_cancel_id, g_open_id;

/* --- Requests ------------------------------------------------------------------ */

typedef struct fc_request {
    struct fc_request* next;
    int32_t source;     /* the requester's endpoint: the reply goes there */
    int32_t request_id; /* its OPEN's id */
    int32_t buffer;     /* its buffer, lent READ|WRITE */
    int32_t offset;     /* the request region within it */
    int32_t size;
    uint32_t flags;
    uint32_t parent_window;
    uint32_t result_off;
    uint32_t result_cap;
    char title[FC_TITLE_MAX];
    char filters[FC_FILTER_MAX];
    char start[FC_PATH_MAX];
} fc_request_t;

/* Waiting requests, oldest first; the head is the one the dialog shows for
 * while g_showing. */
static fc_request_t* g_queue = NULL;
static int g_showing;

#define FC_LOG(...) printf(__VA_ARGS__)

static void fc_reply(const fc_request_t* r, int32_t code, int32_t paths, int32_t bytes) {
    if (code == 0)
        (void)wasmos_ipc_send(r->source,
                              g_ctx.event_endpoint,
                              FILECHOOSER_IPC_RESP,
                              r->request_id,
                              0,
                              paths,
                              bytes,
                              0);
    else
        (void)wasmos_ipc_send(
            r->source, g_ctx.event_endpoint, FILECHOOSER_IPC_ERROR, r->request_id, code, 0, 0, 0);
}

static void fc_refuse(const wasmos_ipc_message_t* msg, int32_t code) {
    (void)wasmos_ipc_send(
        msg->source, g_ctx.event_endpoint, FILECHOOSER_IPC_ERROR, msg->request_id, code, 0, 0, 0);
}

/* Copy a string of the request region into `out` (`cap` bytes, NUL appended).
 * 0, or -1 when it lies outside the region, is too long or cannot be read. */
static int fc_read_string(const fc_request_t* r, uint32_t off, uint32_t len, char* out,
                          size_t cap) {
    out[0] = '\0';
    if (len == 0)
        return 0;
    if (len >= cap || off > (uint32_t)r->size || len > (uint32_t)r->size - off)
        return -1;
    if (wasmos_xfer_buffer_read(r->buffer, out, (int32_t)len, r->offset + (int32_t)off) != 0)
        return -1;
    out[len] = '\0';
    return 0;
}

/* Take FILECHOOSER_IPC_OPEN_REQ apart: the buffer must be lent READ|WRITE by
 * the requester, and every region the descriptor names must lie inside it. */
static fc_request_t* fc_parse(const wasmos_ipc_message_t* msg, int32_t* code) {
    wasmos_filechooser_request_t d;
    fc_request_t* r;
    const int32_t buffer = msg->arg0;
    const int32_t offset = msg->arg1;
    const int32_t size = msg->arg2;
    const int32_t owner = wasmos_ipc_endpoint_owner(msg->source);
    *code = WASMOS_ERR_FILECHOOSER_BAD_REQUEST;
    /* The region must be addressable as offsets from 0 in 32 bits, so that
     * every offset inside it is too. */
    if (offset < 0 || size < (int32_t)sizeof(d) || (int64_t)offset + size > INT32_MAX ||
        owner <= 0 ||
        wasmos_xfer_buffer_lent_by(
            buffer, owner, WASMOS_BUFFER_GRANT_READ | WASMOS_BUFFER_GRANT_WRITE) != 0)
        return NULL;
    if (wasmos_xfer_buffer_read(buffer, &d, (int32_t)sizeof(d), offset) != 0 ||
        d.version != WASMOS_FILECHOOSER_VERSION || d.bytes != sizeof(d) ||
        (d.flags & ~WASMOS_FILECHOOSER_FLAG_DIRECTORY) != 0 || d.result_cap == 0 ||
        d.result_off > (uint32_t)size || d.result_cap > (uint32_t)size - d.result_off)
        return NULL;
    r = (fc_request_t*)calloc(1, sizeof(*r));
    if (!r) {
        *code = WASMOS_NOMEM;
        return NULL;
    }
    r->source = msg->source;
    r->request_id = msg->request_id;
    r->buffer = buffer;
    r->offset = offset;
    r->size = size;
    r->flags = d.flags;
    r->parent_window = d.parent_window;
    r->result_off = d.result_off;
    r->result_cap = d.result_cap;
    if (fc_read_string(r, d.title_off, d.title_len, r->title, sizeof(r->title)) != 0 ||
        fc_read_string(r, d.filter_off, d.filter_len, r->filters, sizeof(r->filters)) != 0 ||
        fc_read_string(r, d.start_off, d.start_len, r->start, sizeof(r->start)) != 0) {
        free(r);
        return NULL;
    }
    return r;
}

/* --- The directory shown ------------------------------------------------------- */

/* A symbolic link (`is_link`) is a folder when the STAT that follows it found
 * one (FS_NAV_LINK). */
typedef struct {
    char* name;
    int is_dir;
    int is_link;
} fc_entry_t;

static fc_entry_t* g_entries = NULL;
static int32_t g_entry_count = 0;
static int32_t g_entry_cap = 0;
static char g_cwd[FC_PATH_MAX] = "/";

static void fc_entries_clear(void) {
    for (int32_t i = 0; i < g_entry_count; ++i)
        free(g_entries[i].name);
    g_entry_count = 0;
}

static int fc_entries_add(const char* name, size_t len, int is_dir, int is_link) {
    if (g_entry_count == g_entry_cap) {
        int32_t cap = g_entry_cap ? g_entry_cap * 2 : 32;
        fc_entry_t* grown = (fc_entry_t*)realloc(g_entries, (size_t)cap * sizeof(*grown));
        if (!grown)
            return -1;
        g_entries = grown;
        g_entry_cap = cap;
    }
    char* copy = (char*)malloc(len + 1);
    if (!copy)
        return -1;
    memcpy(copy, name, len);
    copy[len] = '\0';
    g_entries[g_entry_count].name = copy;
    g_entries[g_entry_count].is_dir = is_dir;
    g_entries[g_entry_count].is_link = is_link;
    g_entry_count++;
    return 0;
}

static int fc_lower(int c) {
    return (c >= 'A' && c <= 'Z') ? c - 'A' + 'a' : c;
}

/* Folders first, then by name without regard to case. */
static int fc_entry_before(const fc_entry_t* a, const fc_entry_t* b) {
    if (a->is_dir != b->is_dir)
        return a->is_dir;
    const char* x = a->name;
    const char* y = b->name;
    while (*x && fc_lower(*x) == fc_lower(*y)) {
        x++;
        y++;
    }
    return fc_lower(*x) < fc_lower(*y);
}

static void fc_entries_sort(void) {
    for (int32_t i = 1; i < g_entry_count; ++i) {
        fc_entry_t e = g_entries[i];
        int32_t j = i;
        while (j > 0 && fc_entry_before(&e, &g_entries[j - 1])) {
            g_entries[j] = g_entries[j - 1];
            j--;
        }
        g_entries[j] = e;
    }
}

/* Whether `name` ends with one of the ';'-separated suffixes in `filters`
 * (case does not matter); every name does when there are none. */
static int fc_filter_match(const char* filters, const char* name) {
    const size_t n = strlen(name);
    const char* p = filters;
    if (!*filters)
        return 1;
    while (*p) {
        const char* end = strchr(p, ';');
        const size_t len = end ? (size_t)(end - p) : strlen(p);
        if (len > 0 && len <= n) {
            size_t i = 0;
            while (i < len && fc_lower(name[n - len + i]) == fc_lower(p[i]))
                i++;
            if (i == len)
                return 1;
        }
        if (!end)
            break;
        p = end + 1;
    }
    return 0;
}

/* --- fs-manager ----------------------------------------------------------------- */

typedef enum {
    FS_IDLE,
    FS_NAV_CHDIR, /* move to the directory to show */
    FS_NAV_LIST,  /* list it */
    FS_NAV_LINK,  /* STAT, following it, link g_link_index of the listing */
    FS_TRY_CHDIR, /* the typed path: a directory? */
    FS_TRY_STAT,  /* the typed path: a file? */
    FS_RESTORE,   /* back to the directory shown */
} fc_fs_step_t;

static fc_fs_step_t g_step = FS_IDLE;
static int32_t g_fs_request_id = 0x40000000;
static int32_t g_fs_inflight = 0;
static int32_t g_fs_inflight_tries = 0;
static int32_t g_fs_buffer = -1;
static int32_t g_list_grant = -1;
static int32_t g_list_cap = 0;
static int32_t g_list_cursor = 0;
static char g_step_path[FC_PATH_MAX];
static char* g_stream = NULL;
static int32_t g_stream_len = 0;
static int32_t g_stream_cap = 0;
static int g_stream_failed = 0;
static int32_t g_link_index = 0;

static void fc_fs_release(void) {
    if (g_fs_buffer >= 0) {
        (void)wasmos_xfer_buffer_release(g_fs_buffer);
        g_fs_buffer = -1;
    }
}

/* CHDIR or STAT naming `path` in a buffer this process owns, lent READ|WRITE
 * (fs-manager writes CHDIR's canonical path back into it). */
/* TODO(#1062): this request goes to fs-manager as plain IPC, which fs-manager
 * serves only up to its client cap and refuses with WASMOS_FULL when its
 * queue is full; it moves to the fs channel (the libsys fs layer) in PR 4. */
static int32_t fc_fs_send_path(int32_t type, const char* path) {
    size_t len = strlen(path);
    int32_t grant, rc;
    if (len >= FC_PATH_MAX)
        return WASMOS_ERR_FS_PATH_TOO_LONG;
    if (type == FS_IPC_CHDIR_REQ && strcmp(path, "/") == 0)
        len = 0;
    g_fs_buffer = wasmos_xfer_buffer_acquire(FC_PATH_MAX);
    if (g_fs_buffer < 0) {
        rc = g_fs_buffer;
        g_fs_buffer = -1;
        return rc;
    }
    rc = len > 0 ? wasmos_xfer_buffer_write(g_fs_buffer, path, (int32_t)len, 0) : 0;
    grant = rc == 0
                ? wasmos_xfer_buffer_borrow(g_fs_endpoint,
                                            g_fs_buffer,
                                            WASMOS_BUFFER_GRANT_READ | WASMOS_BUFFER_GRANT_WRITE)
                : rc;
    if (grant < 0) {
        fc_fs_release();
        return grant;
    }
    g_fs_inflight = g_fs_request_id++;
    rc = wasmos_ipc_send(g_fs_endpoint,
                         g_ctx.event_endpoint,
                         type,
                         g_fs_inflight,
                         (int32_t)len,
                         0,
                         g_fs_buffer,
                         grant);
    if (rc != 0) {
        fc_fs_release();
        g_fs_inflight = 0;
    }
    return rc;
}

/* The chunk of the working directory's listing at g_list_cursor, into a
 * buffer held for the whole listing and lent WRITE. */
static int32_t fc_fs_send_readdir(void) {
    int32_t rc;
    if (g_fs_buffer < 0) {
        g_list_cap = wasmos_xfer_buffer_size();
        g_fs_buffer = g_list_cap > 0 ? wasmos_xfer_buffer_acquire(g_list_cap) : WASMOS_NOMEM;
        if (g_fs_buffer < 0) {
            rc = g_fs_buffer;
            g_fs_buffer = -1;
            return rc;
        }
        g_list_grant =
            wasmos_xfer_buffer_borrow(g_fs_endpoint, g_fs_buffer, WASMOS_BUFFER_GRANT_WRITE);
        if (g_list_grant < 0) {
            rc = g_list_grant;
            fc_fs_release();
            return rc;
        }
    }
    g_fs_inflight = g_fs_request_id++;
    rc = wasmos_ipc_send(g_fs_endpoint,
                         g_ctx.event_endpoint,
                         FS_IPC_READDIR_REQ,
                         g_fs_inflight,
                         g_list_cursor,
                         g_list_cap,
                         g_fs_buffer,
                         g_list_grant);
    if (rc != 0) {
        fc_fs_release();
        g_fs_inflight = 0;
    }
    return rc;
}

static int32_t fc_fs_issue(void) {
    switch (g_step) {
    case FS_NAV_CHDIR:
    case FS_TRY_CHDIR:
    case FS_RESTORE:
        return fc_fs_send_path(FS_IPC_CHDIR_REQ, g_step_path);
    case FS_TRY_STAT:
    case FS_NAV_LINK:
        return fc_fs_send_path(FS_IPC_STAT_REQ, g_step_path);
    case FS_NAV_LIST:
        return fc_fs_send_readdir();
    case FS_IDLE:
        break;
    }
    return 0;
}

static void fc_set_status(const char* text) {
    ui_component_set_text(&g_ctx, g_status_id, text);
    ui_mark_dirty(&g_ctx);
}

static void fc_fs_advance(int32_t code, int32_t r0, int32_t r1);

static void fc_fs_start(fc_fs_step_t step, const char* path) {
    g_step = step;
    str_copy(g_step_path, sizeof(g_step_path), path);
    g_fs_inflight_tries = 0;
    if (step == FS_NAV_LIST) {
        g_list_cursor = 0;
        g_stream_len = 0;
        g_stream_failed = 0;
    }
    const int32_t rc = fc_fs_issue();
    if (rc != 0) {
        /* A filesystem that takes no request now takes none for the links
         * after this one either: they show as files, and the listing shows
         * without a further request (no recursion per link). */
        if (step == FS_NAV_LINK)
            g_link_index = g_entry_count;
        fc_fs_advance(rc, 0, 0);
    }
}

/* --- The dialog ------------------------------------------------------------------ */

static void fc_join(char* out, size_t cap, const char* dir, const char* name) {
    if (name[0] == '/') {
        str_copy(out, cap, name);
        return;
    }
    snprintf(out, cap, "%s%s%s", dir, strcmp(dir, "/") == 0 ? "" : "/", name);
}

static void fc_parent(char* out, size_t cap, const char* path) {
    str_copy(out, cap, path);
    char* slash = strrchr(out, '/');
    if (!slash || slash == out)
        str_copy(out, cap, "/");
    else
        *slash = '\0';
}

static void fc_list_rebuild(void) {
    const fc_request_t* r = g_queue;
    const int dirs_only = r && (r->flags & WASMOS_FILECHOOSER_FLAG_DIRECTORY);
    int32_t row = 0;
    ui_component_collection_clear(&g_ctx, g_list_id);
    for (int32_t i = 0; i < g_entry_count; ++i) {
        const fc_entry_t* e = &g_entries[i];
        if (!e->is_dir && (dirs_only || (r && !fc_filter_match(r->filters, e->name))))
            continue;
        if (ui_component_list_append(&g_ctx, g_list_id, e->name) == row) {
            (void)ui_component_list_set_icon(&g_ctx,
                                             g_list_id,
                                             row,
                                             e->is_dir ? UI_ICON_FOLDER : UI_ICON_FILE_MUSIC,
                                             e->is_dir ? COLOR_ICON_FOLDER : COLOR_ICON_FILE);
            if (e->is_link)
                (void)ui_component_list_set_badge(&g_ctx, g_list_id, row, UI_BADGE_LINK);
        }
        row++;
    }
    ui_mark_dirty(&g_ctx);
}

/* The listing row `index` names, as an entry (the list holds only the entries
 * the filters allow, in order). */
static const fc_entry_t* fc_row_entry(int32_t index) {
    const fc_request_t* r = g_queue;
    const int dirs_only = r && (r->flags & WASMOS_FILECHOOSER_FLAG_DIRECTORY);
    int32_t row = 0;
    for (int32_t i = 0; i < g_entry_count; ++i) {
        const fc_entry_t* e = &g_entries[i];
        if (!e->is_dir && (dirs_only || (r && !fc_filter_match(r->filters, e->name))))
            continue;
        if (row == index)
            return e;
        row++;
    }
    return NULL;
}

/* A navigation asked for while another fs request is in flight starts when
 * that one ends. */
static char g_nav_pending[FC_PATH_MAX];

static void fc_navigate(const char* path) {
    if (g_step != FS_IDLE) {
        str_copy(g_nav_pending, sizeof(g_nav_pending), path);
        return;
    }
    fc_set_status("");
    fc_fs_start(FS_NAV_CHDIR, path);
}

/* Hide the dialog and serve the next request, if any. */
static void fc_finish(void);

/* Answer the request the dialog shows with `path` (or `code` when non-zero). */
static void fc_answer(int32_t code, const char* path) {
    fc_request_t* r = g_queue;
    if (!r || !g_showing)
        return;
    if (code == 0) {
        const size_t len = strlen(path) + 1;
        if (len > r->result_cap) {
            code = WASMOS_ERR_FILECHOOSER_NO_ROOM;
        } else if (wasmos_xfer_buffer_write(
                       r->buffer, path, (int32_t)len, r->offset + (int32_t)r->result_off) != 0) {
            code = WASMOS_ERR_FILECHOOSER_BAD_REQUEST;
        } else {
            fc_reply(r, 0, 1, (int32_t)len);
            FC_LOG("[filechooser] chose %s\n", path);
        }
    }
    if (code != 0) {
        fc_reply(r, code, 0, 0);
        FC_LOG("[filechooser] %s (%d)\n",
               code == WASMOS_ERR_FILECHOOSER_CANCELLED ? "cancelled" : "failed",
               (int)code);
    }
    fc_finish();
}

/* Take what the name field says (or, empty, the directory shown in directory
 * mode). */
static void fc_submit(void) {
    const fc_request_t* r = g_queue;
    char path[FC_PATH_MAX];
    if (!r || !g_showing || g_step != FS_IDLE)
        return;
    const char* text = ui_component_get_text(&g_ctx, g_name_id);
    if (!text || !*text) {
        if (r->flags & WASMOS_FILECHOOSER_FLAG_DIRECTORY)
            fc_answer(0, g_cwd);
        return;
    }
    fc_join(path, sizeof(path), g_cwd, text);
    FC_LOG("[filechooser] taking %s\n", path);
    /* A directory opens, in either mode; what CHDIR refuses is tried as a
     * file. */
    fc_fs_start(FS_TRY_CHDIR, path);
}

static void fc_fs_step_done(int32_t code, int32_t r1, fc_fs_step_t step);

/* STAT the next link of the listing from `from` on (FS_NAV_LINK); once none
 * is left, show the listing, a link to a folder among the folders. */
static void fc_links_next(int32_t from) {
    char path[FC_PATH_MAX];
    for (g_link_index = from; g_link_index < g_entry_count; ++g_link_index) {
        if (g_entries[g_link_index].is_link) {
            fc_join(path, sizeof(path), g_cwd, g_entries[g_link_index].name);
            fc_fs_start(FS_NAV_LINK, path);
            return;
        }
    }
    int32_t folders = 0;
    for (int32_t i = 0; i < g_entry_count; ++i)
        folders += g_entries[i].is_dir ? 1 : 0;
    fc_entries_sort();
    ui_component_set_text(&g_ctx, g_path_id, g_cwd);
    fc_list_rebuild();
    FC_LOG("[filechooser] showing %s (%d entries, %d folders)\n",
           g_cwd,
           (int)g_entry_count,
           (int)folders);
}

static void fc_fs_advance(int32_t code, int32_t r0, int32_t r1) {
    const fc_fs_step_t step = g_step;
    (void)r0;
    g_step = FS_IDLE;
    g_fs_inflight = 0;
    fc_fs_step_done(code, r1, step);
    if (g_step == FS_IDLE && g_nav_pending[0]) {
        char path[FC_PATH_MAX];
        str_copy(path, sizeof(path), g_nav_pending);
        g_nav_pending[0] = '\0';
        fc_navigate(path);
    }
}

static void fc_fs_step_done(int32_t code, int32_t r1, fc_fs_step_t step) {
    char path[FC_PATH_MAX];
    switch (step) {
    case FS_NAV_CHDIR:
    case FS_TRY_CHDIR:
        if (code == 0) {
            /* fs-manager answers with the canonical path it moved to. */
            if (r1 > 0 && r1 < FC_PATH_MAX &&
                wasmos_xfer_buffer_read(g_fs_buffer, g_step_path, r1, 0) == 0)
                g_step_path[r1] = '\0';
            fc_fs_release();
            ui_component_set_text(&g_ctx, g_name_id, "");
            str_copy(path, sizeof(path), g_step_path);
            fc_fs_start(FS_NAV_LIST, path);
            break;
        }
        fc_fs_release();
        if (step == FS_TRY_CHDIR) {
            str_copy(path, sizeof(path), g_step_path);
            fc_fs_start(FS_TRY_STAT, path);
            break;
        }
        fc_set_status("Cannot open that folder");
        fc_fs_start(FS_RESTORE, g_cwd);
        break;
    case FS_NAV_LIST:
        fc_fs_release();
        if (code != 0 || g_stream_failed) {
            fc_set_status("Cannot list that folder");
            fc_fs_start(FS_RESTORE, g_cwd);
            break;
        }
        str_copy(g_cwd, sizeof(g_cwd), g_step_path);
        fc_entries_clear();
        for (int32_t at = 0; at < g_stream_len;) {
            int32_t end = at;
            while (end < g_stream_len && g_stream[end] != '\n')
                end++;
            int32_t len = end - at;
            /* A trailing "/" marks a directory and a trailing "/@" a symbolic
             * link, a file until its STAT finds a folder. */
            const int is_link =
                len >= 2 && g_stream[at + len - 2] == '/' && g_stream[at + len - 1] == '@';
            const int is_dir = !is_link && len > 0 && g_stream[at + len - 1] == '/';
            if (is_link)
                len -= 2;
            else if (is_dir)
                len--;
            if (len > 0 && !(len == 1 && g_stream[at] == '.') &&
                !(len == 2 && g_stream[at] == '.' && g_stream[at + 1] == '.'))
                (void)fc_entries_add(g_stream + at, (size_t)len, is_dir, is_link);
            at = end + 1;
        }
        fc_links_next(0);
        break;
    case FS_NAV_LINK:
        fc_fs_release();
        /* A link that leads nowhere stays a file: choosing it fails. */
        if (code == 0 && g_link_index < g_entry_count && ((uint32_t)r1 & S_IFMT) == S_IFDIR)
            g_entries[g_link_index].is_dir = 1;
        fc_links_next(g_link_index + 1);
        break;
    case FS_TRY_STAT:
        fc_fs_release();
        if (code == 0 && !(g_queue && (g_queue->flags & WASMOS_FILECHOOSER_FLAG_DIRECTORY))) {
            str_copy(path, sizeof(path), g_step_path);
            fc_answer(0, path);
            break;
        }
        FC_LOG("[filechooser] %s %s\n", code == 0 ? "not a folder:" : "not found:", g_step_path);
        fc_set_status(code == 0 ? "Choose a folder" : "No such file or folder");
        break;
    case FS_RESTORE:
        fc_fs_release();
        break;
    case FS_IDLE:
        break;
    }
}

/* A chunk of a listing arrived. 1 when the next chunk is in flight. */
static int fc_list_take(int32_t bytes, int32_t next) {
    if (bytes < 0 || bytes > g_list_cap) {
        g_stream_failed = 1;
    } else if (bytes > 0) {
        if (g_stream_len + bytes > g_stream_cap) {
            int32_t cap = g_stream_cap ? g_stream_cap : 1024;
            while (cap < g_stream_len + bytes)
                cap *= 2;
            char* grown = (char*)realloc(g_stream, (size_t)cap);
            if (!grown) {
                g_stream_failed = 1;
            } else {
                g_stream = grown;
                g_stream_cap = cap;
            }
        }
        if (!g_stream_failed &&
            wasmos_xfer_buffer_read(g_fs_buffer, g_stream + g_stream_len, bytes, 0) != 0)
            g_stream_failed = 1;
        if (!g_stream_failed)
            g_stream_len += bytes;
    }
    if (!g_stream_failed && next > 0) {
        g_list_cursor = next;
        if (fc_fs_send_readdir() == 0)
            return 1;
        g_stream_failed = 1;
    }
    return 0;
}

static void fc_on_fs(void* user, const wasmos_ipc_message_t* msg) {
    (void)user;
    /* The window's endpoint is public (the service's name): an answer counts
     * only from fs-manager. */
    if (g_step == FS_IDLE || msg->request_id != g_fs_inflight ||
        (int32_t)msg->source != g_fs_endpoint)
        return;
    if (g_step == FS_NAV_LIST && msg->type == FS_IPC_RESP && msg->arg0 == 0 &&
        fc_list_take(msg->arg1, msg->arg3))
        return;
    if (msg->arg0 == WASMOS_ERR_FS_CLIENT_INFLIGHT &&
        ++g_fs_inflight_tries < FC_FS_INFLIGHT_RETRIES) {
        fc_fs_release();
        if (fc_fs_issue() == 0)
            return;
    }
    const int counts = g_step == FS_TRY_STAT || g_step == FS_NAV_LINK;
    if (msg->type == FS_IPC_RESP && (counts ? msg->arg0 >= 0 : msg->arg0 == 0)) {
        fc_fs_advance(0, msg->arg0, msg->arg1);
        return;
    }
    fc_fs_advance(msg->arg0 < 0 ? msg->arg0 : WASMOS_ERR_FS_BACKEND_IPC, 0, 0);
}

/* --- Showing and hiding ------------------------------------------------------------ */

static void fc_show_next(void) {
    fc_request_t* r = g_queue;
    if (!r || g_showing || !g_window_ready)
        return;
    g_showing = 1;
    (void)ui_window_set_title(&g_ctx, r->title[0] ? r->title : "Open");
    ui_component_set_text(&g_ctx, g_name_id, "");
    fc_set_status("");
    /* Shown, made transient for the requester's window (which centres it
     * there), and given the keyboard, in that order. */
    (void)ui_window_set_flags(&g_ctx, 0);
    if (r->parent_window)
        (void)ui_window_set_parent(&g_ctx, (int32_t)r->parent_window);
    (void)ui_window_focus(&g_ctx);
    (void)ui_component_focus(&g_ctx, g_name_id);
    FC_LOG("[filechooser] open %s\n", r->title[0] ? r->title : "Open");
    fc_navigate(r->start[0] ? r->start : g_cwd);
}

static void fc_finish(void) {
    fc_request_t* r = g_queue;
    if (r) {
        g_queue = r->next;
        free(r);
    }
    g_showing = 0;
    /* Hidden while still transient, so the compositor hands the focus back
     * to the requester's window; then the link goes. */
    (void)ui_window_set_flags(&g_ctx, GFX_WINDOW_FLAG_INVISIBLE);
    (void)ui_window_set_parent(&g_ctx, 0);
    fc_show_next();
}

static void fc_on_open(void* user, const wasmos_ipc_message_t* msg) {
    (void)user;
    int32_t code;
    int32_t waiting = 0;
    for (const fc_request_t* q = g_queue; q; q = q->next)
        waiting += q->source == msg->source;
    /* One client cannot fill the service's memory, or the user's screen,
     * with dialogs. */
    if (waiting >= FC_REQUESTS_PER_CLIENT) {
        fc_refuse(msg, WASMOS_ERR_FILECHOOSER_BUSY);
        return;
    }
    fc_request_t* r = fc_parse(msg, &code);
    if (!r) {
        fc_refuse(msg, code);
        return;
    }
    /* The requester's end arrives as a hangup on this endpoint (doc 09,
     * "Peer Hangup"), which withdraws its requests. */
    (void)wasmos_ipc_peer_await(g_ctx.event_endpoint, msg->source);
    fc_request_t** tail = &g_queue;
    while (*tail)
        tail = &(*tail)->next;
    *tail = r;
    fc_show_next();
}

/* A requester ended: its waiting requests go, and if the dialog shows for it,
 * the dialog hides. fs-manager ending ends the listing in flight. */
static void fc_on_hangup(ui_context_t* ctx, const wasmos_ipc_message_t* msg) {
    (void)ctx;
    const int32_t gone = msg->arg0;
    if (g_fs_endpoint >= 0 && gone == g_fs_endpoint) {
        g_step = FS_IDLE;
        g_fs_inflight = 0;
        g_nav_pending[0] = '\0';
        fc_fs_release();
        g_fs_endpoint = wasmos_fs_endpoint();
        return;
    }
    fc_request_t** link = g_queue ? &g_queue->next : &g_queue;
    while (*link) {
        if ((*link)->source == gone) {
            fc_request_t* dead = *link;
            *link = dead->next;
            free(dead);
        } else {
            link = &(*link)->next;
        }
    }
    if (g_queue && g_queue->source == gone) {
        FC_LOG("[filechooser] withdrawn\n");
        if (g_showing) {
            fc_finish();
        } else {
            fc_request_t* dead = g_queue;
            g_queue = dead->next;
            free(dead);
        }
    }
}

/* --- Actions ------------------------------------------------------------------------ */

static void fc_on_up(ui_context_t* ctx, int32_t id, void* user) {
    (void)ctx;
    (void)id;
    (void)user;
    char path[FC_PATH_MAX];
    fc_parent(path, sizeof(path), g_cwd);
    fc_navigate(path);
}

static void fc_on_cancel(ui_context_t* ctx, int32_t id, void* user) {
    (void)ctx;
    (void)id;
    (void)user;
    fc_answer(WASMOS_ERR_FILECHOOSER_CANCELLED, NULL);
}

static void fc_on_open_button(ui_context_t* ctx, int32_t id, void* user) {
    (void)ctx;
    (void)id;
    (void)user;
    fc_submit();
}

static void fc_on_select(ui_context_t* ctx, int32_t id, int32_t index, void* user) {
    (void)ctx;
    (void)id;
    (void)user;
    /* While an fs request is in flight the entries may already be the next
     * directory's, which the rows do not show yet. */
    const fc_entry_t* e = g_step == FS_IDLE ? fc_row_entry(index) : NULL;
    if (e && !e->is_dir) {
        ui_component_set_text(&g_ctx, g_name_id, e->name);
        ui_mark_dirty(&g_ctx);
    }
}

static void fc_on_activate(ui_context_t* ctx, int32_t id, int32_t index, void* user) {
    (void)ctx;
    (void)id;
    (void)user;
    char path[FC_PATH_MAX];
    const fc_entry_t* e = fc_row_entry(index);
    if (!e || g_step != FS_IDLE)
        return;
    fc_join(path, sizeof(path), g_cwd, e->name);
    if (e->is_dir)
        fc_navigate(path);
    else
        fc_answer(0, path);
}

/* --- Registration ---------------------------------------------------------------- */

static int32_t g_register_buffer = -1;

static void fc_on_registered(void* user, const wasmos_ipc_message_t* msg) {
    (void)user;
    if (g_register_buffer >= 0) {
        (void)wasmos_xfer_buffer_release(g_register_buffer);
        g_register_buffer = -1;
    }
    if (msg->type != SVC_IPC_REGISTER_RESP || msg->arg0 < 0) {
        printf("[filechooser] cannot register (%d)\n", (int)msg->arg0);
        g_ctx.close_requested = 1;
        return;
    }
    FC_LOG("[filechooser] ready\n");
    fc_show_next();
}

/* Register the name "filechooser" for the window's endpoint, as an intent:
 * the registry's answer arrives on the window's loop. */
static void fc_register(void) {
    svc_register_desc_t desc;
    memset(&desc, 0, sizeof(desc));
    desc.version = WASMOS_SVC_REGISTER_DESC_VERSION;
    desc.service_endpoint = (uint32_t)g_ctx.event_endpoint;
    str_copy(desc.name, sizeof(desc.name), WASMOS_FILECHOOSER_NAME);
    g_register_buffer = wasmos_xfer_stage(&desc, (int32_t)sizeof(desc));
    if (g_register_buffer < 0 || wasmos_sys_intent_send(ui_loop(&g_ctx),
                                                        g_proc_endpoint,
                                                        g_ctx.event_endpoint,
                                                        SVC_IPC_REGISTER_DESC_REQ,
                                                        0,
                                                        (int32_t)sizeof(desc),
                                                        g_register_buffer,
                                                        0,
                                                        fc_on_registered,
                                                        NULL,
                                                        NULL) != 0) {
        printf("[filechooser] cannot register\n");
        g_ctx.close_requested = 1;
    }
}

static void fc_on_ready(ui_context_t* ctx, int32_t status, void* user) {
    (void)ctx;
    (void)user;
    if (status != WASMOS_ERR_NONE) {
        printf("[filechooser] cannot open the window: %s\n",
               wasmos_strerror((wasmos_error_code_t)status));
        return;
    }
    g_window_ready = 1;
    g_fs_endpoint = wasmos_fs_endpoint();
    fc_register();
}

/* --- Window -------------------------------------------------------------------------- */

static void fc_style_button(int32_t id, const char* text, uint32_t bg, int32_t width) {
    ui_component_t* c = ui_component_by_id(&g_ctx, id);
    c->preferred_h = width; /* a row reads preferred_h as the width */
    c->bg_color = bg;
    c->fg_color = COLOR_TEXT;
    c->border_px = 0;
    c->radius = 6;
    c->clickable = 1;
    if (text)
        ui_component_set_text(&g_ctx, id, text);
}

static int32_t fc_row(int32_t height, uint32_t bg) {
    const int32_t id = ui_component_create_row(&g_ctx);
    ui_component_t* c = ui_component_by_id(&g_ctx, id);
    if (!c)
        return -1;
    c->preferred_h = height;
    c->bg_color = bg;
    c->padding_px = 4;
    c->gap_px = 6;
    c->border_px = 0;
    return id;
}

static int fc_init_ui(void) {
    ui_component_t* c;
    if (ui_open_with_flags(
            &g_ctx, g_proc_endpoint, FC_W, FC_H, GFX_WINDOW_FLAG_INVISIBLE, fc_on_ready, NULL) != 0)
        return -1;
    (void)ui_window_set_title(&g_ctx, "Open");
    c = ui_component_by_id(&g_ctx, g_ctx.root_id);
    c->bg_color = COLOR_WINDOW;
    c->padding_px = 8;
    c->gap_px = 8;

    const int32_t bar = fc_row(FC_BAR_H, COLOR_BAR);
    g_up_id = ui_component_create_button(&g_ctx);
    g_path_id = ui_component_create_label(&g_ctx);
    g_list_id = ui_component_create_list_view(&g_ctx);
    g_name_id = ui_component_create_text_input(&g_ctx);
    const int32_t buttons = fc_row(FC_BUTTONS_H, COLOR_WINDOW);
    g_status_id = ui_component_create_label(&g_ctx);
    g_cancel_id = ui_component_create_button(&g_ctx);
    g_open_id = ui_component_create_button(&g_ctx);
    if (bar < 0 || buttons < 0 || g_up_id < 0 || g_path_id < 0 || g_list_id < 0 || g_name_id < 0 ||
        g_status_id < 0 || g_cancel_id < 0 || g_open_id < 0)
        return -1;
    ui_component_by_id(&g_ctx, bar)->radius = 8;

    fc_style_button(g_up_id, NULL, COLOR_BAR, 32);
    (void)ui_component_set_button_icon(&g_ctx, g_up_id, UI_ICON_ARROW_UP, FC_ICON_PX, COLOR_HOVER);
    c = ui_component_by_id(&g_ctx, g_path_id);
    c->bg_color = COLOR_BAR;
    c->fg_color = COLOR_TEXT;
    c->border_px = 0;
    ui_component_set_text(&g_ctx, g_path_id, g_cwd);

    c = ui_component_by_id(&g_ctx, g_list_id);
    c->preferred_h = FC_LIST_H;
    c->bg_color = COLOR_WINDOW;
    c->border_px = 1;
    c->border_color = COLOR_BORDER;
    c->radius = 8;
    c->padding_px = 4;
    ui_row_style_t s = ui_row_style_modern();
    s.row_h = FC_ROW_H;
    s.icon_px = FC_ICON_PX;
    s.bg = COLOR_WINDOW;
    s.header_bg = COLOR_WINDOW;
    s.selected_bg = COLOR_SELECTED;
    s.hover_bg = COLOR_HOVER;
    s.fg = COLOR_TEXT;
    s.muted_fg = COLOR_MUTED;
    s.separator = COLOR_BORDER;
    (void)ui_component_set_row_style(&g_ctx, g_list_id, &s);

    c = ui_component_by_id(&g_ctx, g_name_id);
    c->preferred_h = FC_FIELD_H;
    c->bg_color = COLOR_FIELD;
    c->fg_color = COLOR_TEXT;
    c->border_color = COLOR_BORDER;

    c = ui_component_by_id(&g_ctx, g_status_id);
    c->bg_color = COLOR_WINDOW;
    c->fg_color = COLOR_MUTED;
    c->border_px = 0;
    fc_style_button(g_cancel_id, "Cancel", COLOR_BAR, FC_BUTTON_W);
    fc_style_button(g_open_id, "Open", COLOR_ACCENT, FC_BUTTON_W);

    ui_component_set_button_action(&g_ctx, g_up_id, fc_on_up, NULL);
    ui_component_set_button_action(&g_ctx, g_cancel_id, fc_on_cancel, NULL);
    ui_component_set_button_action(&g_ctx, g_open_id, fc_on_open_button, NULL);
    (void)ui_component_set_submit_action(&g_ctx, g_name_id, fc_on_open_button, NULL);
    ui_component_set_list_view_select_action(&g_ctx, g_list_id, fc_on_select, NULL);
    ui_component_set_list_view_activate_action(&g_ctx, g_list_id, fc_on_activate, NULL);
    (void)ui_component_set_default_focus(&g_ctx, g_name_id);

    (void)ui_component_append_child(&g_ctx, g_ctx.root_id, bar);
    (void)ui_component_append_child(&g_ctx, bar, g_up_id);
    (void)ui_component_append_child(&g_ctx, bar, g_path_id);
    (void)ui_component_append_child(&g_ctx, g_ctx.root_id, g_list_id);
    (void)ui_component_append_child(&g_ctx, g_ctx.root_id, g_name_id);
    (void)ui_component_append_child(&g_ctx, g_ctx.root_id, buttons);
    (void)ui_component_append_child(&g_ctx, buttons, g_status_id);
    (void)ui_component_append_child(&g_ctx, buttons, g_cancel_id);
    (void)ui_component_append_child(&g_ctx, buttons, g_open_id);

    wasmos_sys_event_loop_t* loop = ui_loop(&g_ctx);
    g_ctx.on_hangup = fc_on_hangup;
    return (wasmos_sys_event_register(loop, FILECHOOSER_IPC_OPEN_REQ, fc_on_open, NULL) != 0 ||
            wasmos_sys_event_register(loop, FS_IPC_RESP, fc_on_fs, NULL) != 0 ||
            wasmos_sys_event_register(loop, FS_IPC_ERROR, fc_on_fs, NULL) != 0)
               ? -1
               : 0;
}

int main(void) {
    g_proc_endpoint = wasmos_startup_arg(0);
    if (g_proc_endpoint <= 0)
        return 1;
    if (fc_init_ui() != 0) {
        printf("[filechooser] cannot set up the window\n");
        ui_destroy(&g_ctx);
        return 1;
    }
    for (;;) {
        /* The window's close button cancels the dialog; the window stays. A
         * window that failed to open, or whose compositor ended, ends the
         * process for its supervisor to start again. */
        if (g_ctx.close_requested) {
            if (!g_window_ready || g_ctx.peer_gone)
                break;
            g_ctx.close_requested = 0;
            fc_answer(WASMOS_ERR_FILECHOOSER_CANCELLED, NULL);
        }
        if (ui_loop_drain(&g_ctx) != 0)
            break;
        (void)wasmos_sys_event_loop_poll(ui_loop(&g_ctx), 64);
    }
    /* Whatever still waits is answered: no dialog will show for it. */
    while (g_queue) {
        fc_reply(g_queue, WASMOS_ERR_FILECHOOSER_NO_WINDOW, 0, 0);
        fc_request_t* r = g_queue;
        g_queue = r->next;
        free(r);
    }
    ui_destroy(&g_ctx);
    return 1;
}
