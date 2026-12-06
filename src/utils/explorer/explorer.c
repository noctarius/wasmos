/* explorer - graphical file browser built on libui, for the gfx compositor.
 *
 * Usage: explorer [-v] [directory]
 *
 * Opens a window on `directory` (default: the VFS root; a relative one is
 * resolved against the inherited working directory) with a folder tree on
 * the left and the directory's entries on the right. Activating a folder opens
 * it, activating a `.wap` package starts it detached, and activating any other
 * file shows its size. -v also writes the status line to the console as
 * "explorer: <path>: <status>" once the frame showing it has been presented;
 * without it explorer produces no console output.
 * The proc endpoint comes from wasmos_startup_arg(0). Returns 0 once the window
 * is closed, 1 if the endpoints or the UI could not be created.
 *
 * Event model. explorer never blocks on a reply. It runs on the window's own
 * event loop (ui_loop): the compositor's events, libui's own replies, and the
 * answers to explorer's fs-manager and process-manager requests all arrive on
 * the window's endpoint, which those requests are sent from. Each pass of the
 * main loop repaints if anything changed and then parks on the loop. A request
 * records what its answer belongs to (its request id, from a range of its own,
 * and the step it serves) and returns to the loop; the answer, delivered to a
 * handler for its message type, advances the step machine. The window keeps
 * repainting and taking input while the filesystem or the process manager is
 * slow.
 *
 * Filesystem protocol (docs/architecture/18-filesystem-stack.md). fs-manager
 * owns the working directory: a READDIR lists it and a CHDIR moves it, so
 * this process's cwd IS the displayed directory whenever no navigation is in
 * flight, and an app started from the window inherits it. Only one fs request
 * is in flight at a time, because each step depends on the cwd the previous
 * one left behind. A navigation started while another is in flight supersedes
 * it: the remaining steps of the old one are dropped when its current request
 * is answered.
 */
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "wasmos/api.h"
#include "wasmos/ipc.h"
#include "wasmos/libui.h"
#include "wasmos/startup.h"
#include "wasmos_driver_abi.h"

/* Window content size in pixels. The window is not resizable, so the layout
 * constants below are expressed against it. */
#define EXPLORER_W 760
#define EXPLORER_H 480
#define EXPLORER_TOOLBAR_H 46
#define EXPLORER_STATUS_H 28
#define EXPLORER_BODY_H (EXPLORER_H - EXPLORER_TOOLBAR_H - EXPLORER_STATUS_H)
#define EXPLORER_SIDEBAR_W 210
#define EXPLORER_UP_W 64
#define EXPLORER_REFRESH_W 84
#define EXPLORER_OPEN_W 72
/* Longest absolute path, including the NUL. A CHDIR buffer is this size because
 * fs-manager writes the resolved working directory back into it. */
#define EXPLORER_PATH_MAX 256
/* Attempts of a request the backend refused as WASMOS_ERR_FS_BUSY, which
 * abi/errors.yaml marks retryable: the backend had no free op context. */
#define EXPLORER_FS_BUSY_RETRIES 8

/* Palette, 0xAARRGGBB. */
#define COLOR_WINDOW 0xFF121821u
#define COLOR_BAR 0xFF1A2230u
#define COLOR_FIELD 0xFF0E131Au
#define COLOR_BORDER 0xFF2C384Au
#define COLOR_BUTTON 0xFF263142u
#define COLOR_ACCENT 0xFF2F6FD0u
#define COLOR_TEXT 0xFFE4EAF2u
#define COLOR_MUTED 0xFF8798ADu
#define COLOR_LIST 0xFF1A283Bu

/* One parsed directory entry; `name` is malloc'd. */
typedef struct {
    char* name;
    int32_t is_dir;
} explorer_entry_t;

/* A growable array of entries. */
typedef struct {
    explorer_entry_t* items;
    int32_t count;
    int32_t cap;
} explorer_entries_t;

/* One row of the folder tree: the absolute path it opens and how deep the tree
 * view indents it. */
typedef struct {
    char path[EXPLORER_PATH_MAX];
    int32_t depth;
} explorer_tree_node_t;

/* What the fs request in flight is for.
 *   NAV_CHDIR    CHDIR to the navigation target.
 *   NAV_LIST     READDIR of the target, which becomes the file list.
 *   TREE_CHDIR   CHDIR to ancestor `tree_level` of the target.
 *   TREE_LIST    READDIR of that ancestor, which becomes one tree level.
 *   RESTORE      CHDIR back to the displayed directory.
 *   STAT         STAT of a file the user activated. */
typedef enum {
    STEP_IDLE = 0,
    STEP_NAV_CHDIR,
    STEP_NAV_LIST,
    STEP_TREE_CHDIR,
    STEP_TREE_LIST,
    STEP_RESTORE,
    STEP_STAT,
} explorer_step_t;

static ui_context_t g_ctx;
static int32_t g_toolbar_id = -1;
static int32_t g_up_id = -1;
static int32_t g_refresh_id = -1;
static int32_t g_open_id = -1;
static int32_t g_path_id = -1;
static int32_t g_body_id = -1;
static int32_t g_tree_id = -1;
static int32_t g_list_id = -1;
static int32_t g_status_id = -1;

static int32_t g_fs_endpoint = -1;
static int32_t g_proc_endpoint = -1;
static int32_t g_verbose = 0;

/* The directory the window shows. Changes only when a listing completes. */
static char g_current_path[EXPLORER_PATH_MAX] = "/";
static explorer_entries_t g_entries;

/* The fs request in flight. */
static explorer_step_t g_step = STEP_IDLE;
/* Request ids of explorer's own requests, from ranges well clear of the ids
 * libui's intents take on the same endpoint (UI_REQ_BASE upwards), so an answer
 * is never matched to one of libui's continuations. */
static int32_t g_fs_request_id = 0x40000000;
static int32_t g_fs_inflight_id = 0;
static int32_t g_fs_busy_tries = 0;
static int32_t g_fs_buffer = -1; /* the CHDIR/STAT path buffer, released on reply */
static char g_step_path[EXPLORER_PATH_MAX];

/* The navigation in progress: its target, the path fs-manager resolved it to,
 * the listing being streamed, and the tree levels gathered so far. */
static char g_nav_path[EXPLORER_PATH_MAX];
static char* g_stream = NULL;
static int32_t g_stream_len = 0;
static int32_t g_stream_cap = 0;
static explorer_entries_t g_nav_entries;
static explorer_entries_t* g_tree_levels = NULL; /* one per ancestor of g_nav_path */
static int32_t g_tree_level_count = 0;
static int32_t g_tree_level = 0;

/* Work requested while something it depends on was in flight, started by
 * explorer_run_queued. A navigation waits for the fs request in flight and for
 * a spawn in flight; a spawn waits for the fs session to be idle. Both because
 * the process manager copies this process's working directory when it creates
 * the process, after its asynchronous package read: the cwd must be the
 * displayed directory, and stay it, from the spawn request to its answer. */
static int32_t g_nav_queued = 0;
static char g_nav_queued_path[EXPLORER_PATH_MAX];
static int32_t g_spawn_queued = 0;
static char g_spawn_queued_path[EXPLORER_PATH_MAX];
/* Set when a READDIR stream could not be stored whole; the listing then fails
 * rather than showing a truncated one. */
static int32_t g_stream_failed = 0;
/* Set when the status line changed; -v prints it once a later frame is on
 * screen with all its text. g_status_frame is ui_context_t.frames_sent when it
 * changed: every frame numbered above it was rendered with the new status. */
static int32_t g_status_unprinted = 0;
static uint32_t g_status_frame = 0;

static explorer_tree_node_t* g_tree_nodes = NULL;
static int32_t g_tree_count = 0;
static int32_t g_tree_cap = 0;

/* The spawn in flight. The path buffer belongs to the request and is released
 * when the process manager answers. */
static int32_t g_spawn_inflight_id = 0;
static int32_t g_spawn_request_id = 0x50000000;
static int32_t g_spawn_buffer = -1;
static char g_spawn_name[EXPLORER_PATH_MAX];

static void explorer_set_status(const char* text) {
    ui_component_set_text(&g_ctx, g_status_id, text ? text : "");
    ui_mark_dirty(&g_ctx);
    g_status_unprinted = 1;
    g_status_frame = g_ctx.frames_sent;
}

/* -v: write the status line once a frame rendered after it was set has been
 * presented with all its text, so a reader of the console knows the window
 * displays it -- not a frame shown without its text because the text was late.
 * Only the latest status of a frame is printed. */
static void explorer_print_status(void) {
    ui_component_t* c = ui_component_by_id(&g_ctx, g_status_id);
    const ui_text_data_t* td = c ? (const ui_text_data_t*)c->component_data : NULL;
    if (!g_verbose || !g_status_unprinted ||
        (int32_t)(g_ctx.complete_frame - g_status_frame) <= 0) {
        return;
    }
    g_status_unprinted = 0;
    printf("explorer: %s: %s\n", g_current_path, (td && td->text) ? td->text : "");
}

static void explorer_set_statusf_error(const char* what, const char* path, int32_t code) {
    char line[EXPLORER_PATH_MAX + 96];
    snprintf(line,
             sizeof(line),
             "%s %s: %s",
             what,
             path,
             code < 0 ? wasmos_strerror((wasmos_error_code_t)code) : "no answer");
    explorer_set_status(line);
}

/* --- Paths --------------------------------------------------------------- */

static int explorer_path_join(char* out, size_t cap, const char* dir, const char* name) {
    int n = (strcmp(dir, "/") == 0) ? snprintf(out, cap, "/%s", name)
                                    : snprintf(out, cap, "%s/%s", dir, name);
    return (n > 0 && (size_t)n < cap) ? 0 : -1;
}

static void explorer_path_parent(char* out, size_t cap, const char* path) {
    size_t len = strlen(path);
    while (len > 1 && path[len - 1] != '/') {
        len--;
    }
    if (len <= 1) {
        str_copy(out, cap, "/");
        return;
    }
    (void)str_copy_bytes(out, cap, (const uint8_t*)path, len - 1);
}

/* The number of components of an absolute path: 0 for "/". */
static int32_t explorer_path_depth(const char* path) {
    int32_t depth = 0;
    for (const char* p = path; *p; ++p) {
        if (*p != '/' && (p == path || p[-1] == '/')) {
            depth++;
        }
    }
    return depth;
}

/* The ancestor of `path` with `level` components ("/" for level 0). */
static void explorer_path_prefix(char* out, size_t cap, const char* path, int32_t level) {
    int32_t seen = 0;
    size_t i = 0;
    if (level <= 0) {
        str_copy(out, cap, "/");
        return;
    }
    while (path[i] != '\0') {
        while (path[i] == '/') {
            i++;
        }
        if (path[i] == '\0') {
            break;
        }
        while (path[i] != '\0' && path[i] != '/') {
            i++;
        }
        if (++seen == level) {
            break;
        }
    }
    (void)str_copy_bytes(out, cap, (const uint8_t*)path, i);
}

static int explorer_ends_with(const char* s, const char* suffix) {
    size_t sl = strlen(s);
    size_t xl = strlen(suffix);
    return xl <= sl && memcmp(s + sl - xl, suffix, xl) == 0;
}

/* --- Entries ------------------------------------------------------------- */

static void explorer_entries_clear(explorer_entries_t* e) {
    for (int32_t i = 0; i < e->count; ++i) {
        free(e->items[i].name);
    }
    e->count = 0;
}

static void explorer_entries_free(explorer_entries_t* e) {
    explorer_entries_clear(e);
    free(e->items);
    e->items = NULL;
    e->cap = 0;
}

static int explorer_entries_add(explorer_entries_t* e, const char* name, size_t len,
                                int32_t is_dir) {
    char* copy;
    if (e->count == e->cap) {
        int32_t cap = e->cap ? e->cap * 2 : 32;
        explorer_entry_t* items = realloc(e->items, (size_t)cap * sizeof(*items));
        if (!items) {
            return -1;
        }
        e->items = items;
        e->cap = cap;
    }
    copy = malloc(len + 1);
    if (!copy) {
        return -1;
    }
    memcpy(copy, name, len);
    copy[len] = '\0';
    e->items[e->count].name = copy;
    e->items[e->count].is_dir = is_dir;
    e->count++;
    return 0;
}

static int explorer_name_cmp(const char* a, const char* b) {
    for (;; ++a, ++b) {
        int ca = (*a >= 'A' && *a <= 'Z') ? *a + 32 : *a;
        int cb = (*b >= 'A' && *b <= 'Z') ? *b + 32 : *b;
        if (ca != cb || ca == 0) {
            return ca - cb;
        }
    }
}

/* Folders first, then case-insensitive name order. */
static int explorer_entry_before(const explorer_entry_t* a, const explorer_entry_t* b) {
    if (a->is_dir != b->is_dir) {
        return a->is_dir;
    }
    return explorer_name_cmp(a->name, b->name) < 0;
}

/* Insertion sort: the guest libc has no qsort, and a directory listing is
 * short enough that the quadratic worst case does not matter. */
static void explorer_entries_sort(explorer_entries_t* e) {
    for (int32_t i = 1; i < e->count; ++i) {
        explorer_entry_t key = e->items[i];
        int32_t j = i - 1;
        while (j >= 0 && explorer_entry_before(&key, &e->items[j])) {
            e->items[j + 1] = e->items[j];
            j--;
        }
        e->items[j + 1] = key;
    }
}

/* Parse a READDIR listing: names separated by '\n' (or NUL), a folder marked
 * by a trailing '/'. "." and ".." are skipped. */
static int explorer_parse_listing(explorer_entries_t* out, const char* text, int32_t len,
                                  int32_t dirs_only) {
    int32_t start = 0;
    explorer_entries_clear(out);
    for (int32_t i = 0; i <= len; ++i) {
        if (i < len && text[i] != '\n' && text[i] != '\0') {
            continue;
        }
        if (i > start) {
            size_t name_len = (size_t)(i - start);
            int32_t is_dir = text[i - 1] == '/';
            if (is_dir) {
                name_len--;
            }
            if (name_len > 0 && (!dirs_only || is_dir) && !(name_len == 1 && text[start] == '.') &&
                !(name_len == 2 && text[start] == '.' && text[start + 1] == '.') &&
                explorer_entries_add(out, text + start, name_len, is_dir) != 0) {
                return -1;
            }
        }
        start = i + 1;
    }
    explorer_entries_sort(out);
    return 0;
}

/* --- Rendering the model into the widgets ---------------------------------- */

static void explorer_list_rebuild(void) {
    char line[EXPLORER_PATH_MAX + 2];
    ui_component_collection_clear(&g_ctx, g_list_id);
    for (int32_t i = 0; i < g_entries.count; ++i) {
        snprintf(line,
                 sizeof(line),
                 "%s%s",
                 g_entries.items[i].name,
                 g_entries.items[i].is_dir ? "/" : "");
        (void)ui_component_list_append(&g_ctx, g_list_id, line);
    }
}

static int explorer_tree_push(const char* path, int32_t depth) {
    if (g_tree_count == g_tree_cap) {
        int32_t cap = g_tree_cap ? g_tree_cap * 2 : 32;
        explorer_tree_node_t* nodes = realloc(g_tree_nodes, (size_t)cap * sizeof(*nodes));
        if (!nodes) {
            return -1;
        }
        g_tree_nodes = nodes;
        g_tree_cap = cap;
    }
    str_copy(g_tree_nodes[g_tree_count].path, EXPLORER_PATH_MAX, path);
    g_tree_nodes[g_tree_count].depth = depth;
    g_tree_count++;
    return 0;
}

/* Append the folders of level `level` (the children of the ancestor of
 * g_current_path with `level` components), expanding the one that lies on the
 * current path with the next level. The current directory's own children come
 * from the file list. */
static void explorer_tree_walk(const char* dir, int32_t level, int32_t depth) {
    const explorer_entries_t* lv = level < g_tree_level_count ? &g_tree_levels[level] : &g_entries;
    char next[EXPLORER_PATH_MAX];
    explorer_path_prefix(next, sizeof(next), g_current_path, level + 1);
    for (int32_t i = 0; i < lv->count; ++i) {
        char child[EXPLORER_PATH_MAX];
        if (!lv->items[i].is_dir ||
            explorer_path_join(child, sizeof(child), dir, lv->items[i].name) != 0) {
            continue;
        }
        if (explorer_tree_push(child, depth) != 0) {
            return;
        }
        if (level < g_tree_level_count && strcmp(child, next) == 0) {
            explorer_tree_walk(child, level + 1, depth + 1);
        }
    }
}

static void explorer_tree_rebuild(void) {
    ui_component_t* tree = ui_component_by_id(&g_ctx, g_tree_id);
    g_tree_count = 0;
    ui_component_collection_clear(&g_ctx, g_tree_id);
    (void)explorer_tree_push("/", 0);
    explorer_tree_walk("/", 0, 1);
    for (int32_t i = 0; i < g_tree_count; ++i) {
        const char* p = g_tree_nodes[i].path;
        const char* label = (strcmp(p, "/") == 0) ? "/" : strrchr(p, '/') + 1;
        (void)ui_component_tree_append(&g_ctx, g_tree_id, label, g_tree_nodes[i].depth);
    }
    if (tree && tree->type == UI_COMPONENT_TREE_VIEW && tree->component_data) {
        ui_tree_view_data_t* data = tree->component_data;
        data->list.selected = 0;
        for (int32_t i = 0; i < g_tree_count; ++i) {
            if (strcmp(g_tree_nodes[i].path, g_current_path) == 0) {
                data->list.selected = i;
            }
        }
    }
}

static void explorer_show_counts(void) {
    char line[96];
    int32_t dirs = 0;
    for (int32_t i = 0; i < g_entries.count; ++i) {
        dirs += g_entries.items[i].is_dir ? 1 : 0;
    }
    if (g_entries.count == 0) {
        explorer_set_status("Empty folder");
        return;
    }
    snprintf(line,
             sizeof(line),
             "%d item%s (%d folder%s, %d file%s)",
             (int)g_entries.count,
             g_entries.count == 1 ? "" : "s",
             (int)dirs,
             dirs == 1 ? "" : "s",
             (int)(g_entries.count - dirs),
             (g_entries.count - dirs) == 1 ? "" : "s");
    explorer_set_status(line);
}

/* The listing of g_nav_path is complete: make it the displayed directory. */
static void explorer_commit_listing(void) {
    char title[EXPLORER_PATH_MAX + 16];
    explorer_entries_t swap = g_entries;
    g_entries = g_nav_entries;
    g_nav_entries = swap;
    explorer_entries_clear(&g_nav_entries);
    str_copy(g_current_path, sizeof(g_current_path), g_nav_path);
    ui_component_set_text(&g_ctx, g_path_id, g_current_path);
    snprintf(title, sizeof(title), "Explorer - %s", g_current_path);
    (void)ui_window_set_title(&g_ctx, title);
    explorer_list_rebuild();
    explorer_show_counts();
}

/* --- The fs step machine ------------------------------------------------- */

static void explorer_fs_release_buffer(void) {
    if (g_fs_buffer >= 0) {
        (void)wasmos_xfer_buffer_release(g_fs_buffer);
        g_fs_buffer = -1;
    }
}

/* Send a request that names `path` in a transfer buffer this process owns and
 * lends fs-manager READ|WRITE (CHDIR, STAT). The buffer is sized for a whole
 * path because fs-manager writes CHDIR's resolved directory back into it, and
 * it stays held until the answer arrives: releasing it earlier would revoke the
 * grant mid-request. A zero-length CHDIR names the VFS root. */
static int32_t explorer_fs_send_path(int32_t type, const char* path) {
    size_t len = strlen(path);
    int32_t grant;
    int32_t rc;
    if (len >= EXPLORER_PATH_MAX || (int32_t)len >= wasmos_xfer_buffer_size()) {
        return WASMOS_ERR_FS_PATH_TOO_LONG;
    }
    if (type == FS_IPC_CHDIR_REQ && strcmp(path, "/") == 0) {
        len = 0;
    }
    g_fs_buffer = wasmos_xfer_buffer_acquire(EXPLORER_PATH_MAX);
    if (g_fs_buffer < 0) {
        rc = g_fs_buffer;
        g_fs_buffer = -1;
        return rc;
    }
    rc = len > 0 ? wasmos_xfer_buffer_write(g_fs_buffer, path, (int32_t)len, 0) : 0;
    if (rc != 0) {
        explorer_fs_release_buffer();
        return rc;
    }
    grant = wasmos_xfer_buffer_borrow(
        g_fs_endpoint, g_fs_buffer, WASMOS_BUFFER_GRANT_READ | WASMOS_BUFFER_GRANT_WRITE);
    if (grant < 0) {
        explorer_fs_release_buffer();
        return grant;
    }
    g_fs_inflight_id = g_fs_request_id++;
    rc = wasmos_ipc_send(g_fs_endpoint,
                         g_ctx.event_endpoint,
                         type,
                         g_fs_inflight_id,
                         (int32_t)len,
                         0,
                         g_fs_buffer,
                         grant);
    if (rc != 0) {
        explorer_fs_release_buffer();
        g_fs_inflight_id = 0;
    }
    return rc;
}

static int32_t explorer_fs_send_readdir(void) {
    int32_t rc;
    g_stream_len = 0;
    g_stream_failed = 0;
    g_fs_inflight_id = g_fs_request_id++;
    rc = wasmos_ipc_send(
        g_fs_endpoint, g_ctx.event_endpoint, FS_IPC_READDIR_REQ, g_fs_inflight_id, 0, 0, 0, 0);
    if (rc != 0) {
        g_fs_inflight_id = 0;
    }
    return rc;
}

/* Issue the request for `step`; g_step_path names its target. */
static int32_t explorer_fs_issue(explorer_step_t step) {
    g_step = step;
    switch (step) {
    case STEP_NAV_CHDIR:
    case STEP_TREE_CHDIR:
    case STEP_RESTORE:
        return explorer_fs_send_path(FS_IPC_CHDIR_REQ, g_step_path);
    case STEP_STAT:
        return explorer_fs_send_path(FS_IPC_STAT_REQ, g_step_path);
    case STEP_NAV_LIST:
    case STEP_TREE_LIST:
        return explorer_fs_send_readdir();
    case STEP_IDLE:
        break;
    }
    return 0;
}

static void explorer_fs_start(explorer_step_t step, const char* path) {
    int32_t rc;
    str_copy(g_step_path, sizeof(g_step_path), path);
    g_fs_busy_tries = 0;
    rc = explorer_fs_issue(step);
    if (rc != 0) {
        g_step = STEP_IDLE;
        explorer_set_statusf_error("Cannot reach the filesystem for", path, rc);
    }
}

static void explorer_tree_levels_reset(int32_t count) {
    for (int32_t i = 0; i < g_tree_level_count; ++i) {
        explorer_entries_free(&g_tree_levels[i]);
    }
    free(g_tree_levels);
    g_tree_levels = count > 0 ? calloc((size_t)count, sizeof(*g_tree_levels)) : NULL;
    g_tree_level_count = g_tree_levels ? count : 0;
}

/* Start navigating to `path`, or queue it behind the request in flight. */
static void explorer_navigate(const char* path) {
    char line[EXPLORER_PATH_MAX + 16];
    if (g_fs_endpoint < 0) {
        explorer_set_status("The filesystem service is not available");
        return;
    }
    if (g_step != STEP_IDLE || g_spawn_inflight_id != 0 || g_spawn_queued) {
        str_copy(g_nav_queued_path, sizeof(g_nav_queued_path), path);
        g_nav_queued = 1;
        return;
    }
    str_copy(g_nav_path, sizeof(g_nav_path), path);
    snprintf(line, sizeof(line), "Opening %s ...", path);
    ui_component_set_text(&g_ctx, g_status_id, line);
    ui_mark_dirty(&g_ctx);
    explorer_fs_start(STEP_NAV_CHDIR, path);
}

/* The tree level after `level` is needed, or the tree is done: then return the
 * session to the displayed directory. */
static void explorer_tree_next(int32_t level) {
    if (level < g_tree_level_count) {
        char ancestor[EXPLORER_PATH_MAX];
        g_tree_level = level;
        explorer_path_prefix(ancestor, sizeof(ancestor), g_current_path, level);
        explorer_fs_start(STEP_TREE_CHDIR, ancestor);
        return;
    }
    explorer_tree_rebuild();
    ui_mark_dirty(&g_ctx);
    if (g_tree_level_count > 0) {
        explorer_fs_start(STEP_RESTORE, g_current_path);
    } else {
        g_step = STEP_IDLE;
    }
}

/* The request in flight was answered (or failed with `code`); decide the next
 * step. `r1` is the reply's arg1. */
static void explorer_fs_advance(int32_t code, int32_t r0, int32_t r1) {
    explorer_step_t step = g_step;
    g_step = STEP_IDLE;
    g_fs_inflight_id = 0;

    /* A navigation queued meanwhile wins over whatever this one had left,
     * except a STAT, whose answer the user asked for; explorer_run_queued
     * starts it. Not while a spawn is queued: the chain must run to its
     * RESTORE first, or the spawn would start in whatever directory the tree
     * walk left behind. */
    if (g_nav_queued && step != STEP_STAT && !g_spawn_queued) {
        explorer_fs_release_buffer();
        return;
    }

    switch (step) {
    case STEP_NAV_CHDIR:
        if (code != 0) {
            explorer_fs_release_buffer();
            explorer_set_statusf_error("Cannot open", g_nav_path, code);
            /* fs-manager leaves the cwd where it was. That is the displayed
             * directory unless this navigation superseded one that had moved
             * it, so it is restored either way. */
            explorer_fs_start(STEP_RESTORE, g_current_path);
            break;
        }
        /* fs-manager answers with the canonical path it moved to. */
        if (r1 > 0 && r1 < EXPLORER_PATH_MAX &&
            wasmos_xfer_buffer_read(g_fs_buffer, g_nav_path, r1, 0) == 0) {
            g_nav_path[r1] = '\0';
        }
        explorer_fs_release_buffer();
        explorer_fs_start(STEP_NAV_LIST, g_nav_path);
        break;
    case STEP_NAV_LIST:
        if (code == 0 && explorer_parse_listing(&g_nav_entries, g_stream, g_stream_len, 0) != 0) {
            code = WASMOS_NOMEM;
        }
        if (code != 0) {
            explorer_set_statusf_error("Cannot list", g_nav_path, code);
            /* The cwd is the target now; take it back to what the window shows. */
            explorer_fs_start(STEP_RESTORE, g_current_path);
            break;
        }
        explorer_commit_listing();
        explorer_tree_levels_reset(explorer_path_depth(g_current_path));
        explorer_tree_next(0);
        break;
    case STEP_TREE_CHDIR:
        explorer_fs_release_buffer();
        if (code != 0) {
            explorer_tree_next(g_tree_level_count); /* draw what there is */
            break;
        }
        explorer_fs_start(STEP_TREE_LIST, g_step_path);
        break;
    case STEP_TREE_LIST:
        if (code == 0) {
            (void)explorer_parse_listing(&g_tree_levels[g_tree_level], g_stream, g_stream_len, 1);
        }
        explorer_tree_next(code == 0 ? g_tree_level + 1 : g_tree_level_count);
        break;
    case STEP_RESTORE:
        explorer_fs_release_buffer();
        break;
    case STEP_STAT: {
        char line[EXPLORER_PATH_MAX + 64];
        explorer_fs_release_buffer();
        if (code != 0) {
            explorer_set_statusf_error("Cannot read", g_step_path, code);
        } else {
            snprintf(
                line, sizeof(line), "%s - %u bytes", strrchr(g_step_path, '/') + 1, (unsigned)r0);
            explorer_set_status(line);
        }
        break;
    }
    case STEP_IDLE:
        break;
    }
}

static void explorer_stream_append(const wasmos_ipc_message_t* msg) {
    const int32_t args[4] = {msg->arg0, msg->arg1, msg->arg2, msg->arg3};
    if (g_stream_len + 4 > g_stream_cap) {
        int32_t cap = g_stream_cap ? g_stream_cap * 2 : 1024;
        char* grown = realloc(g_stream, (size_t)cap);
        if (!grown) {
            g_stream_failed = 1; /* the final RESP fails the listing */
            return;
        }
        g_stream = grown;
        g_stream_cap = cap;
    }
    for (int32_t i = 0; i < 4; ++i) {
        char c = (char)(args[i] & 0xFF);
        if (c != '\0') {
            g_stream[g_stream_len++] = c;
        }
    }
}

static void explorer_fs_on_message(const wasmos_ipc_message_t* msg) {
    if (msg->type == WASMOS_IPC_HANGUP) {
        g_fs_endpoint = -1;
        g_step = STEP_IDLE;
        g_fs_inflight_id = 0;
        explorer_fs_release_buffer();
        explorer_set_status("The filesystem service went away");
        return;
    }
    if (g_step == STEP_IDLE || msg->request_id != g_fs_inflight_id) {
        return; /* the answer to a request this process no longer waits for */
    }
    if (msg->type == FS_IPC_STREAM) {
        explorer_stream_append(msg);
        return;
    }
    if ((msg->type == FS_IPC_ERROR || msg->type == FS_IPC_RESP) &&
        msg->arg0 == WASMOS_ERR_FS_BUSY && ++g_fs_busy_tries < EXPLORER_FS_BUSY_RETRIES) {
        explorer_fs_release_buffer();
        if (explorer_fs_issue(g_step) == 0) {
            return;
        }
    }
    if (msg->type == FS_IPC_RESP && msg->arg0 == 0 && g_stream_failed &&
        (g_step == STEP_NAV_LIST || g_step == STEP_TREE_LIST)) {
        explorer_fs_advance(WASMOS_NOMEM, 0, 0);
        return;
    }
    if (msg->type == FS_IPC_RESP && (g_step == STEP_STAT ? msg->arg0 >= 0 : msg->arg0 == 0)) {
        explorer_fs_advance(0, msg->arg0, msg->arg1);
        return;
    }
    explorer_fs_advance(msg->arg0 < 0 ? msg->arg0 : WASMOS_ERR_FS_BACKEND_IPC, 0, 0);
}

/* --- Spawning ------------------------------------------------------------ */

/* Start the package at `path` detached: the process manager answers once the
 * process exists, reaps it when it exits, and nobody waits for it. The fs
 * session must be idle (see g_spawn_queued). */
static void explorer_spawn_now(const char* path) {
    char line[EXPLORER_PATH_MAX + 32];
    size_t len = strlen(path);
    int32_t rc;
    /* PROC_IPC_SPAWN_PATH takes the buffer id and the path length packed into
     * arg1 as (buffer_id << 12) | path_len (pm_handle_spawn_path), so a path
     * is limited to 0xFFF bytes. The process manager reads the buffer through
     * this process's ownership; no grant is involved. */
    if (len == 0 || len > 0xFFFu) {
        explorer_set_statusf_error("Cannot start", path, WASMOS_ERR_FS_PATH_TOO_LONG);
        return;
    }
    g_spawn_buffer = wasmos_xfer_buffer_acquire((int32_t)len + 1);
    if (g_spawn_buffer < 0) {
        explorer_set_statusf_error("Cannot start", path, g_spawn_buffer);
        g_spawn_buffer = -1;
        return;
    }
    rc = wasmos_xfer_buffer_write(g_spawn_buffer, path, (int32_t)len, 0);
    if (rc == 0) {
        rc = wasmos_ipc_send(g_proc_endpoint,
                             g_ctx.event_endpoint,
                             PROC_IPC_SPAWN_PATH,
                             g_spawn_request_id,
                             (int32_t)PROC_SPAWN_PATH_FLAG_DETACH,
                             (int32_t)(((uint32_t)g_spawn_buffer << 12) | (uint32_t)len),
                             0,
                             0);
    }
    if (rc != 0) {
        (void)wasmos_xfer_buffer_release(g_spawn_buffer);
        g_spawn_buffer = -1;
        explorer_set_statusf_error("Cannot start", path, rc);
        return;
    }
    g_spawn_inflight_id = g_spawn_request_id++;
    str_copy(g_spawn_name, sizeof(g_spawn_name), strrchr(path, '/') + 1);
    snprintf(line, sizeof(line), "Starting %s ...", g_spawn_name);
    ui_component_set_text(&g_ctx, g_status_id, line);
    ui_mark_dirty(&g_ctx);
}

/* Start the package at `path` now, or once the fs request in flight is done. */
static void explorer_spawn(const char* path) {
    char line[EXPLORER_PATH_MAX + 32];
    if (g_spawn_inflight_id != 0 || g_spawn_queued) {
        snprintf(line, sizeof(line), "Still starting %s ...", g_spawn_name);
        explorer_set_status(line);
        return;
    }
    if (g_step != STEP_IDLE) {
        str_copy(g_spawn_queued_path, sizeof(g_spawn_queued_path), path);
        str_copy(g_spawn_name, sizeof(g_spawn_name), strrchr(path, '/') + 1);
        g_spawn_queued = 1;
        return;
    }
    explorer_spawn_now(path);
}

static void explorer_proc_on_message(const wasmos_ipc_message_t* msg) {
    char line[EXPLORER_PATH_MAX + 64];
    if (g_spawn_inflight_id == 0 || msg->request_id != g_spawn_inflight_id) {
        return;
    }
    g_spawn_inflight_id = 0;
    (void)wasmos_xfer_buffer_release(g_spawn_buffer);
    g_spawn_buffer = -1;
    if (msg->type == PROC_IPC_RESP && msg->arg0 > 0) {
        snprintf(line, sizeof(line), "Started %s (pid %d)", g_spawn_name, (int)msg->arg0);
        explorer_set_status(line);
        return;
    }
    explorer_set_statusf_error("Cannot start",
                               g_spawn_name,
                               msg->type == PROC_IPC_ERROR && msg->arg1 < 0
                                   ? msg->arg1
                                   : WASMOS_ERR_PROC_SPAWN_SPAWN_FAILED);
}

/* --- UI actions ---------------------------------------------------------- */

static int32_t explorer_list_selected(void) {
    ui_component_t* list = ui_component_by_id(&g_ctx, g_list_id);
    if (!list || list->type != UI_COMPONENT_LIST_VIEW || !list->component_data) {
        return -1;
    }
    int32_t sel = ((ui_list_view_data_t*)list->component_data)->list.selected;
    return (sel >= 0 && sel < g_entries.count) ? sel : -1;
}

static void explorer_activate(int32_t index) {
    char path[EXPLORER_PATH_MAX];
    const explorer_entry_t* entry;
    if (index < 0 || index >= g_entries.count) {
        explorer_set_status("Select an item first");
        return;
    }
    entry = &g_entries.items[index];
    if (explorer_path_join(path, sizeof(path), g_current_path, entry->name) != 0) {
        explorer_set_statusf_error("Cannot open", entry->name, WASMOS_ERR_FS_PATH_TOO_LONG);
        return;
    }
    if (entry->is_dir) {
        explorer_navigate(path);
    } else if (explorer_ends_with(entry->name, ".wap")) {
        explorer_spawn(path);
    } else if (g_step == STEP_IDLE && g_fs_endpoint >= 0) {
        explorer_fs_start(STEP_STAT, path);
    }
}

static void explorer_on_open(ui_context_t* ctx, int32_t id, void* user) {
    (void)ctx;
    (void)id;
    (void)user;
    explorer_activate(explorer_list_selected());
}

static void explorer_on_up(ui_context_t* ctx, int32_t id, void* user) {
    char parent[EXPLORER_PATH_MAX];
    (void)ctx;
    (void)id;
    (void)user;
    explorer_path_parent(parent, sizeof(parent), g_current_path);
    explorer_navigate(parent);
}

static void explorer_on_refresh(ui_context_t* ctx, int32_t id, void* user) {
    (void)ctx;
    (void)id;
    (void)user;
    explorer_navigate(g_current_path);
}

static void explorer_on_list_activate(ui_context_t* ctx, int32_t id, int32_t index, void* user) {
    (void)ctx;
    (void)id;
    (void)user;
    explorer_activate(index);
}

static void explorer_on_tree_activate(ui_context_t* ctx, int32_t id, int32_t index, void* user) {
    (void)ctx;
    (void)id;
    (void)user;
    if (index >= 0 && index < g_tree_count) {
        explorer_navigate(g_tree_nodes[index].path);
    }
}

/* --- Window -------------------------------------------------------------- */

static void explorer_style_button(int32_t id, int32_t width, uint32_t bg, const char* text) {
    ui_component_t* c = ui_component_by_id(&g_ctx, id);
    if (!c) {
        return;
    }
    c->preferred_h = width; /* a row reads preferred_h as the width */
    c->bg_color = bg;
    c->fg_color = COLOR_TEXT;
    c->border_px = 1;
    c->border_color = COLOR_BORDER;
    c->clickable = 1;
    ui_component_set_text(&g_ctx, id, text);
}

/* The directory explorer was started on, opened once the window is ready. */
static const char* g_start_dir = "/";

/* The window finished opening: list the start directory, or, with -v, report a
 * window that could not open, which otherwise ends explorer without a trace.
 *
 * The first listing waits for this on purpose. A READDIR answers in stream
 * frames that can fill the window's endpoint, and while the window is opening
 * its process-manager requests (the gfx and font name watches) are still
 * waiting for answers the process manager sends only once: one that meets a
 * full queue is lost (docs/TASKS.md) and the window never opens. */
static void explorer_on_ready(ui_context_t* ctx, int32_t status, void* user) {
    (void)ctx;
    (void)user;
    if (status == WASMOS_ERR_NONE) {
        g_fs_endpoint = wasmos_fs_endpoint();
        explorer_navigate(g_start_dir);
        return;
    }
    if (g_verbose) {
        printf("explorer: cannot open the window: %s\n",
               wasmos_strerror((wasmos_error_code_t)status));
    }
}

static int explorer_init_ui(int32_t proc_endpoint) {
    ui_component_t* root;
    ui_component_t* c;

    if (ui_open(&g_ctx, proc_endpoint, EXPLORER_W, EXPLORER_H, explorer_on_ready, NULL) != 0) {
        return -1;
    }
    (void)ui_window_set_title(&g_ctx, "Explorer");
    root = ui_component_by_id(&g_ctx, g_ctx.root_id);
    if (!root) {
        return -1;
    }
    root->bg_color = COLOR_WINDOW;
    root->padding_px = 0;
    root->gap_px = 0;

    g_toolbar_id = ui_component_create_row(&g_ctx);
    g_up_id = ui_component_create_button(&g_ctx);
    g_refresh_id = ui_component_create_button(&g_ctx);
    g_open_id = ui_component_create_button(&g_ctx);
    g_path_id = ui_component_create_label(&g_ctx);
    g_body_id = ui_component_create_row(&g_ctx);
    g_tree_id = ui_component_create_tree_view(&g_ctx);
    g_list_id = ui_component_create_list_view(&g_ctx);
    g_status_id = ui_component_create_label(&g_ctx);
    if (g_toolbar_id < 0 || g_up_id < 0 || g_refresh_id < 0 || g_open_id < 0 || g_path_id < 0 ||
        g_body_id < 0 || g_tree_id < 0 || g_list_id < 0 || g_status_id < 0) {
        return -1;
    }

    /* Toolbar: navigation buttons, then the path field taking the rest. */
    c = ui_component_by_id(&g_ctx, g_toolbar_id);
    c->preferred_h = EXPLORER_TOOLBAR_H;
    c->bg_color = COLOR_BAR;
    c->padding_px = 8;
    c->gap_px = 6;
    c->border_px = 0;
    explorer_style_button(g_up_id, EXPLORER_UP_W, COLOR_BUTTON, "Up");
    explorer_style_button(g_refresh_id, EXPLORER_REFRESH_W, COLOR_BUTTON, "Refresh");
    explorer_style_button(g_open_id, EXPLORER_OPEN_W, COLOR_ACCENT, "Open");
    c = ui_component_by_id(&g_ctx, g_path_id);
    c->bg_color = COLOR_FIELD;
    c->fg_color = COLOR_TEXT;
    c->border_px = 1;
    c->border_color = COLOR_BORDER;
    c->padding_px = 10;
    ui_component_set_text(&g_ctx, g_path_id, g_current_path);

    /* Body: folder tree, then the entries taking the rest. The row's own fill
     * shows between them, so it carries the window colour. */
    c = ui_component_by_id(&g_ctx, g_body_id);
    c->preferred_h = EXPLORER_BODY_H;
    c->bg_color = COLOR_WINDOW;
    c->padding_px = 8;
    c->gap_px = 8;
    c->border_px = 0;
    c = ui_component_by_id(&g_ctx, g_tree_id);
    c->preferred_h = EXPLORER_SIDEBAR_W;
    c->bg_color = COLOR_LIST;
    c->border_px = 1;
    c->border_color = COLOR_BORDER;
    c->padding_px = 4;
    c = ui_component_by_id(&g_ctx, g_list_id);
    c->bg_color = COLOR_LIST;
    c->border_px = 1;
    c->border_color = COLOR_BORDER;
    c->padding_px = 4;

    c = ui_component_by_id(&g_ctx, g_status_id);
    c->preferred_h = EXPLORER_STATUS_H;
    c->bg_color = COLOR_BAR;
    c->fg_color = COLOR_MUTED;
    c->padding_px = 10;
    c->border_px = 0;

    ui_component_set_button_action(&g_ctx, g_up_id, explorer_on_up, NULL);
    ui_component_set_button_action(&g_ctx, g_refresh_id, explorer_on_refresh, NULL);
    ui_component_set_button_action(&g_ctx, g_open_id, explorer_on_open, NULL);
    ui_component_set_list_view_activate_action(&g_ctx, g_tree_id, explorer_on_tree_activate, NULL);
    ui_component_set_list_view_activate_action(&g_ctx, g_list_id, explorer_on_list_activate, NULL);

    (void)ui_component_append_child(&g_ctx, g_ctx.root_id, g_toolbar_id);
    (void)ui_component_append_child(&g_ctx, g_toolbar_id, g_up_id);
    (void)ui_component_append_child(&g_ctx, g_toolbar_id, g_refresh_id);
    (void)ui_component_append_child(&g_ctx, g_toolbar_id, g_open_id);
    (void)ui_component_append_child(&g_ctx, g_toolbar_id, g_path_id);
    (void)ui_component_append_child(&g_ctx, g_ctx.root_id, g_body_id);
    (void)ui_component_append_child(&g_ctx, g_body_id, g_tree_id);
    (void)ui_component_append_child(&g_ctx, g_body_id, g_list_id);
    (void)ui_component_append_child(&g_ctx, g_ctx.root_id, g_status_id);
    return 0;
}

/* Start queued work whose dependencies are no longer in flight. */
static void explorer_run_queued(void) {
    char path[EXPLORER_PATH_MAX];
    if (g_step != STEP_IDLE) {
        return;
    }
    if (g_spawn_queued && g_spawn_inflight_id == 0) {
        g_spawn_queued = 0;
        str_copy(path, sizeof(path), g_spawn_queued_path);
        explorer_spawn_now(path);
    }
    if (g_nav_queued && g_spawn_inflight_id == 0 && !g_spawn_queued) {
        g_nav_queued = 0;
        str_copy(path, sizeof(path), g_nav_queued_path);
        explorer_navigate(path);
    }
}

static void explorer_on_fs_message(void* user, const wasmos_ipc_message_t* msg) {
    (void)user;
    explorer_fs_on_message(msg);
}

static void explorer_on_proc_message(void* user, const wasmos_ipc_message_t* msg) {
    (void)user;
    explorer_proc_on_message(msg);
}

/* A peer of the window ended that is neither the compositor nor the font
 * service: fs-manager is the one explorer depends on. */
static void explorer_on_hangup(ui_context_t* ctx, const wasmos_ipc_message_t* msg) {
    (void)ctx;
    if (g_fs_endpoint >= 0 && msg->arg0 == g_fs_endpoint) {
        explorer_fs_on_message(msg);
    }
}

/* The answers to explorer's own requests reach it through the window's loop,
 * by message type. */
static int explorer_register_handlers(void) {
    wasmos_sys_event_loop_t* loop = ui_loop(&g_ctx);
    g_ctx.on_hangup = explorer_on_hangup;
    return (wasmos_sys_event_register(loop, FS_IPC_STREAM, explorer_on_fs_message, NULL) != 0 ||
            wasmos_sys_event_register(loop, FS_IPC_RESP, explorer_on_fs_message, NULL) != 0 ||
            wasmos_sys_event_register(loop, FS_IPC_ERROR, explorer_on_fs_message, NULL) != 0 ||
            wasmos_sys_event_register(loop, PROC_IPC_RESP, explorer_on_proc_message, NULL) != 0 ||
            wasmos_sys_event_register(loop, PROC_IPC_ERROR, explorer_on_proc_message, NULL) != 0)
               ? -1
               : 0;
}

int main(void) {
    char arg_buf[EXPLORER_PATH_MAX + 8];
    char* args[4];
    const int arg_count = wasmos_startup_argv(arg_buf, sizeof(arg_buf), args, 4);
    int status = 0;

    for (int i = 1; i < arg_count; ++i) {
        if (strcmp(args[i], "-v") == 0) {
            g_verbose = 1;
        } else if (args[i][0] != '-') {
            g_start_dir = args[i];
        }
    }
    g_proc_endpoint = wasmos_startup_arg(0);
    if (g_proc_endpoint <= 0) {
        return 1;
    }
    if (explorer_init_ui(g_proc_endpoint) != 0 || explorer_register_handlers() != 0) {
        if (g_verbose) {
            printf("explorer: cannot set up the window\n");
        }
        ui_destroy(&g_ctx);
        return 1;
    }

    while (!g_ctx.close_requested) {
        explorer_run_queued();
        if (ui_loop_drain(&g_ctx) != 0) {
            status = 1;
            break;
        }
        explorer_print_status();
        (void)wasmos_sys_event_loop_poll(ui_loop(&g_ctx), 64);
    }
    /* ui_run returns at once for a window already asked to close; it destroys
     * the window through the loop. */
    if (status == 0 && ui_run(&g_ctx) != 0) {
        status = 1;
    }
    ui_destroy(&g_ctx);
    return status;
}
