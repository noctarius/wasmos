/* explorer - graphical file browser built on libui, for the gfx compositor.
 *
 * Usage: explorer [-v | -vv] [directory]
 *
 * Opens a window on `directory` (default: the VFS root; a relative one is
 * resolved against the inherited working directory). The toolbar has back,
 * forward, up and refresh buttons and a breadcrumb of the path, each segment
 * of which opens that ancestor. The sidebar lists Places (fixed locations,
 * opened by a single click) above the folder tree. The main view lists the
 * directory's entries with an icon, a kind derived from the name and the
 * size, which arrives after the listing (one STAT per file, while nothing
 * else needs the filesystem). A symbolic link carries the link arrow
 * (UI_BADGE_LINK) and shows as what it leads to: before the listing shows,
 * a STAT that follows each link decides whether it is a folder, which sorts
 * and opens as one (fs-manager moves to the folder it leads to); one that
 * leads nowhere is a file. A `.wap` package's row then shows the
 * package's own icon and its manifest's display_name, read from the
 * package's header and asset table (docs/architecture/13, "App manifest");
 * rows stay in file-name order. The app registry then describes each package
 * row, one at a time (APPREG_IPC_DESCRIBE_REQ, verified afresh): a package no
 * trusted key verified carries the open padlock and the Kind "Package
 * (unverified)", one whose signature does not match its bytes the
 * crossed-out padlock and "Package (altered)"; one the naming rule
 * renamed shows under the registry's name, and one whose icon it withholds
 * shows its kind's icon. An error answer fails closed: the row is unverified,
 * under its file name and with its kind's icon. Activating (double-clicking) a folder opens
 * it, activating a `.wap` package hands it to the workbench to start (which
 * asks the user first when the package declares more than any app gets:
 * explorer itself holds no authority to give, #557), activating any other
 * file asks the app registry which apps open its type
 * (APPREG_IPC_OPENERS_REQ: the app manifests' `documents`, an unverified
 * package under its file name when it claims a verified app's) and has the
 * workbench start the first on it, the file's path its one argument; a file
 * no app opens shows its kind and size. A right click on a row opens a menu
 * at the pointer (libui's ui_menu_popup): "Open" does what a double click
 * does, and for a file some app opens "Open with" lists every one, in the
 * registry's order, and starts the one chosen on the file.
 *
 * -v writes the status line to the console as "[explorer] <path>: <status>"
 * once the frame showing it has been presented. -vv also writes
 * "[explorer] package <path>: <display name>", with " (icon)" when the
 * package's icon was registered, once a package's row shows what its
 * manifest says, then where each row in sight is on screen,
 * "[explorer] row <name> at <x> <y>", and "[explorer] <directory>: packages
 * read" once every package of the listing has been; "[explorer] trust <path>:
 * <trust>[ renamed][ unchecked][ withheld]" for each package row the registry's
 * answer marks, and "[explorer] <directory>: packages described" once every
 * package of the listing has been asked about; and once a popup of the
 * context menu shows, "[explorer] menu <title> at <x> <y> <w> <h>: <entries>".
 * These lines arrive unprompted, on the console the shell started explorer
 * from, so one can land inside a command being typed there. Each carries the
 * bracketed tag every service's log line carries, which is what tells a whole
 * log line apart from the echo it interrupts (scripts/qemu_test_framework.py,
 * find_echo), and is one printf, which libc writes in one console write up to
 * 256 bytes.
 * TODO(#1100): a line past 256 bytes (a long path) is written in several
 * console writes, and a key echoed between them cuts the line inside the echo.
 * Without either explorer produces no console output. The proc
 * endpoint comes from wasmos_startup_arg(0). Returns 0 once the window is
 * closed, 1 if the endpoints or the UI could not be created.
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
 * is answered. Sizes are fetched last, one STAT at a time, and only while no
 * navigation or spawn is waiting, so they never delay what the user asked for;
 * packages are read after the sizes, under the same rule (OPEN, READ until the
 * asset table's end, CLOSE), and a request the user makes meanwhile closes the
 * package being read first.
 */
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>

#include "wasmos/api.h"
#include "wasmos/ipc.h"
#include "wasmos/app_verify.h"
#include "wasmos/libui.h"
#include "wasmos/libui_svg.h"
#include "wasmos/startup.h"
#include "wasmos/wap_meta.h"
#include "wasmos_driver_abi.h"

/* Window content size in pixels. The window is not resizable, so the layout
 * constants below are expressed against it. */
#define EXPLORER_W 800
#define EXPLORER_H 500
#define EXPLORER_TOOLBAR_H 48
#define EXPLORER_STATUS_H 26
#define EXPLORER_BODY_H (EXPLORER_H - EXPLORER_TOOLBAR_H - EXPLORER_STATUS_H)
#define EXPLORER_SIDEBAR_W 210
#define EXPLORER_NAV_W 34     /* an icon button in the toolbar */
#define EXPLORER_ROW_H 26     /* list and sidebar rows */
#define EXPLORER_CAPTION_H 22 /* "Places" / "Folders" captions */
#define EXPLORER_ICON_PX 16
/* Width of the Kind and Size columns; Name takes the rest. */
#define EXPLORER_KIND_W 180
#define EXPLORER_SIZE_W 84
/* Longest absolute path, including the NUL. A CHDIR buffer is this size because
 * fs-manager writes the resolved working directory back into it. */
#define EXPLORER_PATH_MAX 256
/* Attempts of a request fs-manager refused as WASMOS_ERR_FS_CLIENT_INFLIGHT,
 * the one retryable fs code: this process already has 16 plain-IPC requests
 * in flight (docs/architecture/33-completion-ports.md, "Plain IPC").
 * WASMOS_ERR_FS_BUSY is final. */
#define EXPLORER_FS_INFLIGHT_RETRIES 8

/* Palette, 0xAARRGGBB. */
#define COLOR_WINDOW 0xFF121821u
#define COLOR_BAR 0xFF171E29u
#define COLOR_SIDEBAR 0xFF151B25u
#define COLOR_FIELD 0xFF0E131Au
#define COLOR_BORDER 0xFF2A3546u
#define COLOR_HOVER 0xFF232D3Cu
#define COLOR_SELECTED 0xFF2A4E7Eu
#define COLOR_TEXT 0xFFE4EAF2u
#define COLOR_MUTED 0xFF8798ADu
#define COLOR_DISABLED 0xFF4A5566u
/* Icon colors by kind. */
#define COLOR_ICON_FOLDER 0xFF5B9BE6u
#define COLOR_ICON_APP 0xFFE0A84Bu
#define COLOR_ICON_TEXT 0xFF9FB3C8u
#define COLOR_ICON_CODE 0xFF7FD1A8u
#define COLOR_ICON_IMAGE 0xFFD98BD9u
#define COLOR_ICON_ARCHIVE 0xFFC9A56Bu
#define COLOR_ICON_FILE 0xFF8798ADu

/* One parsed directory entry; `name` is malloc'd. `size` is valid once
 * `size_known` is set by the entry's STAT. A symbolic link (`is_link`) is a
 * folder when the STAT that follows it found one. */
typedef struct {
    char* name;
    int32_t is_dir;
    int32_t is_link;
    int32_t size_known;
    uint32_t size;
    /* A package's display_name (NULL: the file name is shown) and its icon as
     * registered with the window (UI_ICON_NONE: the kind's icon). */
    char* title;
    uint32_t icon;
    int32_t package_read; /* its package has been read, or cannot be */
    /* A package as the app registry described it (APPREG_IPC_DESCRIBE_REQ):
     * asked, answered, its trust (APP_TRUST_*) and WASMOS_APPREG_ENTRY_*
     * flags, and the name it shows under when RENAMED (malloc'd). */
    uint8_t trust_asked;
    uint8_t trust_known;
    uint8_t trust;
    uint8_t trust_flags;
    char* trust_name;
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
 *   NAV_LINK     STAT, following it, of link `g_link_index` of that listing:
 *                whether it shows as a folder.
 *   TREE_CHDIR   CHDIR to ancestor `tree_level` of the target.
 *   TREE_LIST    READDIR of that ancestor, which becomes one tree level.
 *   RESTORE      CHDIR back to the displayed directory.
 *   STAT         STAT of a file the user activated.
 *   SIZE         STAT of listed file `g_size_index`, for the Size column.
 *   PKG_OPEN     OPEN of listed package `g_pkg_index`, for its name and icon.
 *   PKG_READ     READ of the next chunk of its header and asset table.
 *   PKG_CLOSE    CLOSE of it. */
typedef enum {
    STEP_IDLE = 0,
    STEP_NAV_CHDIR,
    STEP_NAV_LIST,
    STEP_NAV_LINK,
    STEP_TREE_CHDIR,
    STEP_TREE_LIST,
    STEP_RESTORE,
    STEP_STAT,
    STEP_SIZE,
    STEP_PKG_OPEN,
    STEP_PKG_READ,
    STEP_PKG_CLOSE,
} explorer_step_t;

/* How a navigation moves through the history once its listing succeeds:
 * a new location truncates the forward entries and is appended, back and
 * forward move the position, and a refresh leaves the history alone. */
typedef enum {
    NAV_NEW = 0,
    NAV_BACK,
    NAV_FORWARD,
    NAV_REFRESH,
} explorer_nav_kind_t;

/* A fixed location of the sidebar. */
typedef struct {
    const char* label;
    const char* path;
    uint32_t icon;
} explorer_place_t;

static const explorer_place_t k_places[] = {
    {"Computer", "/", UI_ICON_MONITOR},
    {"Boot volume", "/boot", UI_ICON_HARD_DRIVE},
    {"Applications", "/boot/apps", UI_ICON_APP_WINDOW},
    {"System", "/boot/system", UI_ICON_SETTINGS},
};
#define EXPLORER_PLACES ((int32_t)(sizeof(k_places) / sizeof(k_places[0])))

static ui_context_t g_ctx;
static int32_t g_toolbar_id = -1;
static int32_t g_back_id = -1;
static int32_t g_forward_id = -1;
static int32_t g_up_id = -1;
static int32_t g_refresh_id = -1;
static int32_t g_crumb_id = -1;
static int32_t g_body_id = -1;
static int32_t g_sidebar_id = -1;
static int32_t g_places_caption_id = -1;
static int32_t g_places_id = -1;
static int32_t g_folders_caption_id = -1;
static int32_t g_tree_id = -1;
static int32_t g_list_id = -1;
static int32_t g_status_id = -1;

/* Visited directories, oldest first; g_history_pos is the displayed one. */
static char (*g_history)[EXPLORER_PATH_MAX] = NULL;
static int32_t g_history_count = 0;
static int32_t g_history_cap = 0;
static int32_t g_history_pos = -1;
/* The next file of g_entries whose size is not known yet. */
static int32_t g_size_index = 0;
/* The link of g_nav_entries whose STAT is in flight (STEP_NAV_LINK). */
static int32_t g_link_index = 0;
/* The package being read: its entry in g_entries, its descriptor (-1 when not
 * open), and its first g_pkg_len bytes, read until g_pkg_need (the header,
 * then the end of the asset table). g_pkg_want is the READ in flight. */
static int32_t g_pkg_index = 0;
static int32_t g_pkg_fd = -1;
static uint8_t* g_pkg_prefix = NULL;
static uint32_t g_pkg_len = 0;
static uint32_t g_pkg_cap = 0;
static uint32_t g_pkg_need = 0;
static uint32_t g_pkg_want = 0;
static int32_t g_pkg_header_read = 0;
/* -vv has reported that every package of the listing has been read. */
static int32_t g_pkg_reported = 0;
/* The package icons registered with the window, which never unregisters one:
 * a package listed again finds its icon here by path and bytes. */
typedef struct {
    char* path;
    uint32_t size;
    uint32_t hash;
    uint32_t icon;
} explorer_icon_t;
static explorer_icon_t* g_icons = NULL;
static uint32_t g_icon_count = 0;
static uint32_t g_icon_cap = 0;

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
static int32_t g_fs_inflight_tries = 0;
/* The buffer of the fs request in flight, released on its reply: a CHDIR or
 * STAT path, or a READDIR's listing buffer, held across the chunks of one
 * listing. */
static int32_t g_fs_buffer = -1;
/* A READDIR in progress: the grant on g_fs_buffer, its size, and the cursor of
 * the chunk asked for (abi/opcodes.yaml, FS_IPC_READDIR_REQ). */
static int32_t g_list_grant = -1;
static int32_t g_list_cap = 0;
static int32_t g_list_cursor = 0;
static char g_step_path[EXPLORER_PATH_MAX];

/* The navigation in progress: its target, the path fs-manager resolved it to,
 * the listing being gathered, and the tree levels gathered so far. */
static char g_nav_path[EXPLORER_PATH_MAX];
static explorer_nav_kind_t g_nav_kind = NAV_NEW;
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
static explorer_nav_kind_t g_nav_queued_kind = NAV_NEW;
/* A file the user activated while a size STAT was in flight; its STAT runs
 * once the fs session is idle, before the next size. */
static int32_t g_stat_queued = 0;
static char g_stat_queued_path[EXPLORER_PATH_MAX];
static int32_t g_spawn_queued = 0;
static char g_spawn_queued_path[EXPLORER_PATH_MAX];
/* The argument of the queued spawn ("" for none). */
static char g_spawn_queued_arg[EXPLORER_PATH_MAX];
/* Set when a listing could not be stored whole; it then fails rather than
 * showing a truncated one. */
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
static int32_t g_spawn_inflight_id = 0; /* the workbench's LAUNCH in flight, 0 for none */
static int32_t g_spawn_buffer = -1;
/* The workbench, followed by name: packages are started through it (#557). */
static wasmos_sys_svc_watch_t g_workbench_watch;
static int32_t g_workbench_endpoint = -1;
static char g_spawn_name[EXPLORER_PATH_MAX];
/* The app registry, followed by name: it says which apps open a document
 * (APPREG_IPC_OPENERS_REQ). */
static wasmos_sys_svc_watch_t g_appreg_watch;
static int32_t g_appreg_endpoint = -1;
/* The registry's DESCRIBE in flight, 0 for none: how far it trusts the
 * package at g_describe_path, and the name and icon it lets it show. Its
 * buffer belongs to the request and is released with the answer. */
static int32_t g_describe_inflight_id = 0;
static int32_t g_describe_buffer = -1;
static char g_describe_path[EXPLORER_PATH_MAX];
static void explorer_describe_next(void);
/* -vv has reported that every package of the folder has been described. */
static int32_t g_describe_reported = 0;
/* The room a DESCRIBE's answer takes: one record, its path, a name of up to
 * EXPLORER_DESCRIBE_NAME_ROOM bytes and an icon. A longer name is answered
 * NO_ROOM, which shows the package as unverified. */
#define EXPLORER_DESCRIBE_NAME_ROOM 4096u
#define EXPLORER_DESCRIBE_ROOM                                                                     \
    ((uint32_t)sizeof(wasmos_appreg_entry_t) + EXPLORER_PATH_MAX + EXPLORER_DESCRIBE_NAME_ROOM +   \
     WASMOS_APPREG_ICON_MAX)
/* The registry's OPENERS in flight, 0 for none: which app opens the document
 * at g_open_path. Its buffer belongs to the request and is released with the
 * answer. */
static int32_t g_open_inflight_id = 0;
static int32_t g_open_buffer = -1;
static char g_open_path[EXPLORER_PATH_MAX];
/* The OPENERS in flight is for the context menu: every app it lists goes in
 * the menu's "Open with", and none is started. */
static int32_t g_open_for_menu = 0;

/* The context menu, opened by a right click on a row: a MENU_ITEM never in the
 * tree (ui_menu_popup), its entries rebuilt for each row. g_menu_dir and
 * g_menu_name name the row it is for, (g_menu_x, g_menu_y) the window point
 * it opens at. g_menu_apps holds the package path of each "Open with" entry,
 * in the menu's order; an entry's click data is its index. */
static int32_t g_menu_id = -1;
static int32_t g_menu_open_with_id = 0;
static char g_menu_dir[EXPLORER_PATH_MAX];
static char g_menu_name[EXPLORER_PATH_MAX];
static int32_t g_menu_x = 0;
static int32_t g_menu_y = 0;
static char** g_menu_apps = NULL;
static int32_t g_menu_app_count = 0;
static int32_t g_menu_app_cap = 0;
/* -vv has reported the menu's popup, and its "Open with" popup, as shown. */
static int32_t g_menu_reported = 0;
static int32_t g_menu_sub_reported = 0;
/* The menu's row is waiting to be asked about: another OPENERS was in flight
 * when it was right-clicked (one is asked at a time). */
static int32_t g_menu_waiting = 0;
static void explorer_menu_ask(void);
static void explorer_menu_answer(const char* lines);
/* Where the answer's records go in the request buffer, and how many bytes they
 * may take; and the bytes of the lines they become ("<role>\t<name>\t<path>\n"
 * each), which the context menu and a double click read. */
#define EXPLORER_OPENERS_CAP 2048u
#define EXPLORER_OPENER_LINES 2048u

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
    printf("[explorer] %s: %s\n", g_current_path, (td && td->text) ? td->text : "");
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
        free(e->items[i].title);
        free(e->items[i].trust_name);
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
    e->items[e->count].is_link = 0;
    e->items[e->count].size_known = 0;
    e->items[e->count].size = 0;
    e->items[e->count].title = NULL;
    e->items[e->count].icon = UI_ICON_NONE;
    e->items[e->count].package_read = 0;
    e->items[e->count].trust_asked = 0;
    e->items[e->count].trust_known = 0;
    e->items[e->count].trust = 0;
    e->items[e->count].trust_flags = 0;
    e->items[e->count].trust_name = NULL;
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
 * by a trailing "/" and a symbolic link by a trailing "/@". "." and ".." are
 * skipped. A link is listed as a file until the STAT that follows it
 * (STEP_NAV_LINK) finds a folder; `dirs_only` leaves links out, so the folder
 * tree shows a directory's own folders only. */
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
            const int32_t is_link = name_len >= 2 && text[i - 2] == '/' && text[i - 1] == '@';
            int32_t is_dir = !is_link && text[i - 1] == '/';
            if (is_link) {
                name_len -= 2;
            } else if (is_dir) {
                name_len--;
            }
            if (name_len > 0 && (!dirs_only || is_dir) && !(name_len == 1 && text[start] == '.') &&
                !(name_len == 2 && text[start] == '.' && text[start + 1] == '.')) {
                if (explorer_entries_add(out, text + start, name_len, is_dir) != 0) {
                    return -1;
                }
                out->items[out->count - 1].is_link = is_link;
            }
        }
        start = i + 1;
    }
    explorer_entries_sort(out);
    return 0;
}

/* --- Rendering the model into the widgets ---------------------------------- */

/* A file's kind, from its name, and the icon and icon color that show it. */
typedef struct {
    const char* suffix;
    const char* kind;
    uint32_t icon;
    uint32_t color;
} explorer_kind_t;

static const explorer_kind_t k_kinds[] = {
    {".wap", "Application", UI_ICON_PACKAGE, COLOR_ICON_APP},
    {".wasm", "WebAssembly", UI_ICON_FILE_CODE, COLOR_ICON_CODE},
    {".txt", "Text", UI_ICON_FILE_TEXT, COLOR_ICON_TEXT},
    {".md", "Text", UI_ICON_FILE_TEXT, COLOR_ICON_TEXT},
    {".log", "Log", UI_ICON_FILE_TEXT, COLOR_ICON_TEXT},
    {".cfg", "Settings", UI_ICON_FILE_TEXT, COLOR_ICON_TEXT},
    {".conf", "Settings", UI_ICON_FILE_TEXT, COLOR_ICON_TEXT},
    {".ini", "Settings", UI_ICON_FILE_TEXT, COLOR_ICON_TEXT},
    {".json", "JSON", UI_ICON_FILE_CODE, COLOR_ICON_CODE},
    {".pem", "Key", UI_ICON_FILE_TEXT, COLOR_ICON_TEXT},
    {".c", "C source", UI_ICON_FILE_CODE, COLOR_ICON_CODE},
    {".h", "C header", UI_ICON_FILE_CODE, COLOR_ICON_CODE},
    {".zig", "Zig source", UI_ICON_FILE_CODE, COLOR_ICON_CODE},
    {".rs", "Rust source", UI_ICON_FILE_CODE, COLOR_ICON_CODE},
    {".png", "Image", UI_ICON_FILE_IMAGE, COLOR_ICON_IMAGE},
    {".bmp", "Image", UI_ICON_FILE_IMAGE, COLOR_ICON_IMAGE},
    {".ppm", "Image", UI_ICON_FILE_IMAGE, COLOR_ICON_IMAGE},
    {".tar", "Archive", UI_ICON_FILE_ARCHIVE, COLOR_ICON_ARCHIVE},
    {".gz", "Archive", UI_ICON_FILE_ARCHIVE, COLOR_ICON_ARCHIVE},
    {".zip", "Archive", UI_ICON_FILE_ARCHIVE, COLOR_ICON_ARCHIVE},
    {".wad", "Game data", UI_ICON_FILE_ARCHIVE, COLOR_ICON_ARCHIVE},
};

static int explorer_ends_with_nocase(const char* s, const char* suffix) {
    size_t sl = strlen(s);
    size_t xl = strlen(suffix);
    return xl <= sl && explorer_name_cmp(s + sl - xl, suffix) == 0;
}

static explorer_kind_t explorer_kind_of(const explorer_entry_t* e) {
    static const explorer_kind_t folder = {"", "Folder", UI_ICON_FOLDER, COLOR_ICON_FOLDER};
    static const explorer_kind_t file = {"", "File", UI_ICON_FILE, COLOR_ICON_FILE};
    if (e->is_dir) {
        return folder;
    }
    for (size_t i = 0; i < sizeof(k_kinds) / sizeof(k_kinds[0]); ++i) {
        if (explorer_ends_with_nocase(e->name, k_kinds[i].suffix)) {
            return k_kinds[i];
        }
    }
    return file;
}

/* `bytes` as "512 B", "12.3 KB" or "4.0 MB". */
static void explorer_format_size(char* out, size_t cap, uint32_t bytes) {
    if (bytes < 1024u) {
        snprintf(out, cap, "%u B", (unsigned)bytes);
        return;
    }
    const char* unit = "KB";
    uint32_t div = 1024u;
    if (bytes >= 1024u * 1024u) {
        unit = "MB";
        div = 1024u * 1024u;
    }
    const uint32_t whole = bytes / div;
    const uint32_t tenth = (uint32_t)(((uint64_t)(bytes % div) * 10u) / div);
    snprintf(out, cap, "%u.%u %s", (unsigned)whole, (unsigned)tenth, unit);
}

/* The badge of entry `e`: a package the app registry described as verified by
 * no trusted key carries the open padlock, one whose signature does not match
 * its bytes the crossed-out one (a package it could not check is unverified,
 * not altered). */
static uint32_t explorer_badge(const explorer_entry_t* e) {
    if (!e->trust_known || e->trust == APP_TRUST_SYSTEM || e->trust == APP_TRUST_PUBLISHER)
        return UI_BADGE_NONE;
    return e->trust == APP_TRUST_INVALID && !(e->trust_flags & WASMOS_APPREG_ENTRY_UNCHECKED)
               ? UI_BADGE_ALTERED
               : UI_BADGE_UNVERIFIED;
}

/* The name entry `e` shows: the registry's when it renamed the package (its
 * own app name belongs to a verified app), else its display_name once read,
 * else the file name. */
static const char* explorer_shown_name(const explorer_entry_t* e) {
    if (e->trust_known && (e->trust_flags & WASMOS_APPREG_ENTRY_RENAMED) && e->trust_name)
        return e->trust_name;
    return e->title ? e->title : e->name;
}

/* The icon entry `e` shows: its package's own unless the registry withholds
 * it, else its kind's. */
static uint32_t explorer_shown_icon(const explorer_entry_t* e, uint32_t kind_icon) {
    if (e->trust_known && (e->trust_flags & WASMOS_APPREG_ENTRY_ICON_WITHHELD))
        return kind_icon;
    return e->icon != UI_ICON_NONE ? e->icon : kind_icon;
}

/* The list row of entry `i`: "name\tkind\tsize" (the columns), the name as
 * explorer_shown_name, the kind of an unverified or altered package "Package
 * (unverified)" or "Package (altered)",
 * the size empty for a folder and until the file's STAT has answered. */
static void explorer_row_text(char* out, size_t cap, int32_t i) {
    const explorer_entry_t* e = &g_entries.items[i];
    const explorer_kind_t k = explorer_kind_of(e);
    const uint32_t badge = explorer_badge(e);
    char size[24] = "";
    if (!e->is_dir && e->size_known) {
        explorer_format_size(size, sizeof(size), e->size);
    }
    snprintf(out,
             cap,
             "%s\t%s\t%s",
             explorer_shown_name(e),
             badge == UI_BADGE_ALTERED      ? "Package (altered)"
             : badge == UI_BADGE_UNVERIFIED ? "Package (unverified)"
                                            : k.kind,
             size);
}

/* The badge entry `e`'s row carries: its trust mark (explorer_badge), with
 * the link arrow when it is a symbolic link. */
static uint32_t explorer_row_badge(const explorer_entry_t* e) {
    return explorer_badge(e) | (e->is_link ? UI_BADGE_LINK : UI_BADGE_NONE);
}

/* Show entry `i`'s row as its fields say: text, icon and badge. */
static void explorer_row_update(int32_t i) {
    char line[EXPLORER_PATH_MAX + 64];
    const explorer_entry_t* e = &g_entries.items[i];
    const explorer_kind_t k = explorer_kind_of(e);
    explorer_row_text(line, sizeof(line), i);
    (void)ui_component_list_set_item(&g_ctx, g_list_id, i, line);
    const uint32_t icon = explorer_shown_icon(e, k.icon);
    (void)ui_component_list_set_icon(&g_ctx, g_list_id, i, icon, icon == k.icon ? k.color : 0);
    (void)ui_component_list_set_badge(&g_ctx, g_list_id, i, explorer_row_badge(e));
    ui_mark_dirty(&g_ctx);
}

static void explorer_list_rebuild(void) {
    char line[EXPLORER_PATH_MAX + 64];
    ui_component_collection_clear(&g_ctx, g_list_id);
    for (int32_t i = 0; i < g_entries.count; ++i) {
        const explorer_kind_t k = explorer_kind_of(&g_entries.items[i]);
        explorer_row_text(line, sizeof(line), i);
        if (ui_component_list_append(&g_ctx, g_list_id, line) == i) {
            const uint32_t icon = g_entries.items[i].icon;
            (void)ui_component_list_set_icon(
                &g_ctx, g_list_id, i, icon != UI_ICON_NONE ? icon : k.icon, k.color);
            (void)ui_component_list_set_badge(
                &g_ctx, g_list_id, i, explorer_row_badge(&g_entries.items[i]));
        }
    }
    g_size_index = 0;
    g_pkg_index = 0;
    g_pkg_reported = 0;
    g_describe_reported = 0;
    explorer_describe_next();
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

/* Whether `path` is the displayed directory or one of its ancestors. */
static int explorer_on_current_path(const char* path) {
    const size_t len = strlen(path);
    if (strcmp(path, "/") == 0) {
        return 1;
    }
    return strncmp(g_current_path, path, len) == 0 &&
           (g_current_path[len] == '\0' || g_current_path[len] == '/');
}

/* Scratch for one child path at a time; explorer_tree_push copies it. */
static char g_walk_child[EXPLORER_PATH_MAX];

/* Append the folders of level `level` -- the children of tree node `parent`,
 * the ancestor of g_current_path with `level` components -- expanding the one
 * that lies on the current path with the next level. The current directory's
 * own children come from the file list.
 *
 * It recurses once per component of the displayed path, so a frame holds no
 * path buffer: the parent's path is read from its node (re-read after every
 * push, which may move g_tree_nodes) and a child's is joined in g_walk_child.
 * Keep it that way: the app's shadow stack is small, and a path-sized local per
 * level overflows it on a deep path. */
static void explorer_tree_walk(int32_t parent, int32_t level, int32_t depth) {
    const explorer_entries_t* lv = level < g_tree_level_count ? &g_tree_levels[level] : &g_entries;
    for (int32_t i = 0; i < lv->count; ++i) {
        if (!lv->items[i].is_dir || explorer_path_join(g_walk_child,
                                                       sizeof(g_walk_child),
                                                       g_tree_nodes[parent].path,
                                                       lv->items[i].name) != 0) {
            continue;
        }
        if (explorer_tree_push(g_walk_child, depth) != 0) {
            return;
        }
        const int32_t child = g_tree_count - 1;
        if (level < g_tree_level_count && explorer_on_current_path(g_tree_nodes[child].path)) {
            explorer_tree_walk(child, level + 1, depth + 1);
        }
    }
}

static void explorer_tree_rebuild(void) {
    ui_component_t* tree = ui_component_by_id(&g_ctx, g_tree_id);
    g_tree_count = 0;
    ui_component_collection_clear(&g_ctx, g_tree_id);
    if (explorer_tree_push("/", 0) == 0) {
        explorer_tree_walk(0, 0, 1);
    }
    for (int32_t i = 0; i < g_tree_count; ++i) {
        const char* p = g_tree_nodes[i].path;
        const int32_t is_root = strcmp(p, "/") == 0;
        const char* label = is_root ? "Computer" : strrchr(p, '/') + 1;
        /* Folders on the way to the displayed one, and it, are open. */
        const int32_t open = !is_root && explorer_on_current_path(p);
        if (ui_component_tree_append(&g_ctx, g_tree_id, label, g_tree_nodes[i].depth) == i) {
            (void)ui_component_list_set_icon(
                &g_ctx,
                g_tree_id,
                i,
                is_root ? UI_ICON_MONITOR : (open ? UI_ICON_FOLDER_OPEN : UI_ICON_FOLDER),
                is_root ? 0 : COLOR_ICON_FOLDER);
        }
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

/* Record the displayed directory in the history as `kind` says. */
static void explorer_history_commit(explorer_nav_kind_t kind) {
    if (kind == NAV_BACK && g_history_pos > 0) {
        g_history_pos--;
        return;
    }
    if (kind == NAV_FORWARD && g_history_pos + 1 < g_history_count) {
        g_history_pos++;
        return;
    }
    if (kind == NAV_REFRESH ||
        (g_history_pos >= 0 && strcmp(g_history[g_history_pos], g_current_path) == 0)) {
        return;
    }
    g_history_count = g_history_pos + 1; /* a new location drops the forward entries */
    if (g_history_count == g_history_cap) {
        const int32_t cap = g_history_cap ? g_history_cap * 2 : 16;
        char (*grown)[EXPLORER_PATH_MAX] = realloc(g_history, (size_t)cap * sizeof(*g_history));
        if (!grown) {
            return; /* the location is shown, just not remembered */
        }
        g_history = grown;
        g_history_cap = cap;
    }
    str_copy(g_history[g_history_count], EXPLORER_PATH_MAX, g_current_path);
    g_history_pos = g_history_count++;
}

/* Dim the navigation buttons that would go nowhere. */
static void explorer_update_nav_buttons(void) {
    const struct {
        int32_t id;
        int32_t enabled;
    } buttons[] = {
        {g_back_id, g_history_pos > 0},
        {g_forward_id, g_history_pos + 1 < g_history_count},
        {g_up_id, strcmp(g_current_path, "/") != 0},
    };
    for (size_t i = 0; i < sizeof(buttons) / sizeof(buttons[0]); ++i) {
        ui_component_t* c = ui_component_by_id(&g_ctx, buttons[i].id);
        if (c) {
            c->fg_color = buttons[i].enabled ? COLOR_TEXT : COLOR_DISABLED;
        }
    }
}

/* Select the place that is the displayed directory, or none. */
static void explorer_sync_places(void) {
    ui_component_t* c = ui_component_by_id(&g_ctx, g_places_id);
    if (!c || !c->component_data) {
        return;
    }
    ui_list_view_data_t* d = c->component_data;
    d->list.selected = -1;
    for (int32_t i = 0; i < EXPLORER_PLACES; ++i) {
        if (strcmp(k_places[i].path, g_current_path) == 0) {
            d->list.selected = i;
        }
    }
}

/* The listing of g_nav_path is complete: make it the displayed directory. */
static void explorer_commit_listing(void) {
    char title[EXPLORER_PATH_MAX + 16];
    explorer_entries_t swap = g_entries;
    g_entries = g_nav_entries;
    g_nav_entries = swap;
    explorer_entries_clear(&g_nav_entries);
    str_copy(g_current_path, sizeof(g_current_path), g_nav_path);
    explorer_history_commit(g_nav_kind);
    ui_component_set_text(&g_ctx, g_crumb_id, g_current_path);
    snprintf(title, sizeof(title), "Explorer - %s", g_current_path);
    (void)ui_window_set_title(&g_ctx, title);
    explorer_list_rebuild();
    explorer_update_nav_buttons();
    explorer_sync_places();
}

/* The next listed file whose size is unknown, from g_size_index on, or -1. */
static int32_t explorer_next_unsized(void) {
    while (g_size_index < g_entries.count) {
        const explorer_entry_t* e = &g_entries.items[g_size_index];
        if (!e->is_dir && !e->size_known) {
            return g_size_index;
        }
        g_size_index++;
    }
    return -1;
}

/* The next listed package whose name and icon have not been read, from
 * g_pkg_index on, or -1. */
static int32_t explorer_next_unread_package(void) {
    while (g_pkg_index < g_entries.count) {
        const explorer_entry_t* e = &g_entries.items[g_pkg_index];
        if (!e->is_dir && !e->package_read && explorer_ends_with_nocase(e->name, ".wap")) {
            return g_pkg_index;
        }
        g_pkg_index++;
    }
    return -1;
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
/* TODO(#1062): this request goes to fs-manager as plain IPC, which fs-manager
 * serves only up to its client cap and refuses with WASMOS_FULL when its
 * queue is full; it moves to the fs channel (the libsys fs layer) in PR 4. */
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

/* Ask for the chunk of the working directory's listing at g_list_cursor, into
 * a buffer this process owns and lends fs-manager WRITE. The buffer is
 * acquired for the first chunk and held until the listing ends. */
static int32_t explorer_fs_send_readdir(void) {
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
            explorer_fs_release_buffer();
            return rc;
        }
    }
    g_fs_inflight_id = g_fs_request_id++;
    rc = wasmos_ipc_send(g_fs_endpoint,
                         g_ctx.event_endpoint,
                         FS_IPC_READDIR_REQ,
                         g_fs_inflight_id,
                         g_list_cursor,
                         g_list_cap,
                         g_fs_buffer,
                         g_list_grant);
    if (rc != 0) {
        explorer_fs_release_buffer();
        g_fs_inflight_id = 0;
    }
    return rc;
}

/* Ask for the next chunk of the package open at g_pkg_fd, at most a transfer
 * buffer's worth of what g_pkg_need still lacks, into a buffer this process
 * owns and lends fs-manager READ|WRITE until the answer, as every file
 * operation's buffer is (docs/architecture/18-filesystem-stack.md, the data
 * path: fs-manager reborrows the grant to the backend). */
static int32_t explorer_fs_send_pkg_read(void) {
    int32_t grant;
    int32_t rc;
    const int32_t room = wasmos_xfer_buffer_size();
    g_pkg_want = g_pkg_need - g_pkg_len;
    if (room > 0 && g_pkg_want > (uint32_t)room) {
        g_pkg_want = (uint32_t)room;
    }
    g_fs_buffer = room > 0 ? wasmos_xfer_buffer_acquire((int32_t)g_pkg_want) : WASMOS_NOMEM;
    if (g_fs_buffer < 0) {
        rc = g_fs_buffer;
        g_fs_buffer = -1;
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
                         FS_IPC_READ_REQ,
                         g_fs_inflight_id,
                         g_pkg_fd,
                         (int32_t)g_pkg_want,
                         g_fs_buffer,
                         grant);
    if (rc != 0) {
        explorer_fs_release_buffer();
        g_fs_inflight_id = 0;
    }
    return rc;
}

static int32_t explorer_fs_send_pkg_close(void) {
    g_fs_inflight_id = g_fs_request_id++;
    const int32_t rc = wasmos_ipc_send(
        g_fs_endpoint, g_ctx.event_endpoint, FS_IPC_CLOSE_REQ, g_fs_inflight_id, g_pkg_fd, 0, 0, 0);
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
    case STEP_SIZE:
    case STEP_NAV_LINK:
        return explorer_fs_send_path(FS_IPC_STAT_REQ, g_step_path);
    case STEP_NAV_LIST:
    case STEP_TREE_LIST:
        return explorer_fs_send_readdir();
    case STEP_PKG_OPEN:
        return explorer_fs_send_path(FS_IPC_OPEN_REQ, g_step_path);
    case STEP_PKG_READ:
        return explorer_fs_send_pkg_read();
    case STEP_PKG_CLOSE:
        return explorer_fs_send_pkg_close();
    case STEP_IDLE:
        break;
    }
    return 0;
}

static void explorer_nav_links_next(int32_t from);

static void explorer_fs_start(explorer_step_t step, const char* path) {
    int32_t rc;
    str_copy(g_step_path, sizeof(g_step_path), path);
    g_fs_inflight_tries = 0;
    if (step == STEP_NAV_LIST || step == STEP_TREE_LIST) {
        g_list_cursor = 0;
        g_stream_len = 0;
        g_stream_failed = 0;
    }
    rc = explorer_fs_issue(step);
    if (rc != 0) {
        g_step = STEP_IDLE;
        if (step == STEP_SIZE) {
            g_size_index = g_entries.count; /* sizes stay blank; nothing else waits */
            return;
        }
        if (step == STEP_PKG_READ) {
            /* This package keeps its kind's look; its descriptor is closed and
             * the next package is read. */
            g_pkg_header_read = 0;
            g_pkg_need = g_pkg_len;
            explorer_fs_start(STEP_PKG_CLOSE, path);
            return;
        }
        if (step == STEP_NAV_LINK) {
            /* The filesystem takes no request from this process now: this
             * link and the ones after it show as files. */
            explorer_nav_links_next(g_nav_entries.count);
            return;
        }
        if (step == STEP_PKG_OPEN || step == STEP_PKG_CLOSE) {
            /* The filesystem takes no more requests from this process: the
             * remaining packages keep their kind's look. A descriptor whose
             * CLOSE could not be sent stays open until fs-manager ends this
             * process's session. */
            g_pkg_fd = -1;
            g_pkg_index = g_entries.count;
            return;
        }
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

/* Start navigating to `path`, or queue it behind the request in flight. A
 * size STAT in flight is not waited for: its answer is dropped. `kind` says
 * how the history moves once the listing succeeds. */
static void explorer_navigate_as(const char* path, explorer_nav_kind_t kind) {
    char line[EXPLORER_PATH_MAX + 16];
    if (g_fs_endpoint < 0) {
        explorer_set_status("The filesystem service is not available");
        return;
    }
    if (g_step != STEP_IDLE || g_spawn_inflight_id != 0 || g_spawn_queued) {
        str_copy(g_nav_queued_path, sizeof(g_nav_queued_path), path);
        g_nav_queued_kind = kind;
        g_nav_queued = 1;
        return;
    }
    str_copy(g_nav_path, sizeof(g_nav_path), path);
    g_nav_kind = kind;
    g_stat_queued = 0; /* a file of the directory being left */
    snprintf(line, sizeof(line), "Opening %s ...", path);
    ui_component_set_text(&g_ctx, g_status_id, line);
    ui_mark_dirty(&g_ctx);
    explorer_fs_start(STEP_NAV_CHDIR, path);
}

static void explorer_navigate(const char* path) {
    explorer_navigate_as(path, NAV_NEW);
}

/* The tree level after `level` is needed, or the tree is done: then show the
 * listing's counts and return the session to the displayed directory. The
 * counts wait for the tree, so a status reporting a listing (and -v's report of
 * it) means the whole window, folder tree included, shows that directory. */
static void explorer_tree_next(int32_t level) {
    if (level < g_tree_level_count) {
        char ancestor[EXPLORER_PATH_MAX];
        g_tree_level = level;
        explorer_path_prefix(ancestor, sizeof(ancestor), g_current_path, level);
        explorer_fs_start(STEP_TREE_CHDIR, ancestor);
        return;
    }
    explorer_tree_rebuild();
    explorer_show_counts();
    ui_mark_dirty(&g_ctx);
    if (g_tree_level_count > 0) {
        explorer_fs_start(STEP_RESTORE, g_current_path);
    } else {
        g_step = STEP_IDLE;
    }
}

/* --- Reading packages ---------------------------------------------------- */

static int explorer_pkg_step(explorer_step_t step) {
    return step == STEP_PKG_OPEN || step == STEP_PKG_READ || step == STEP_PKG_CLOSE;
}

/* Room for `size` bytes of the package being read. */
static int explorer_pkg_reserve(uint32_t size) {
    if (size <= g_pkg_cap) {
        return 0;
    }
    uint8_t* grown = realloc(g_pkg_prefix, size);
    if (!grown) {
        return -1;
    }
    g_pkg_prefix = grown;
    g_pkg_cap = size;
    return 0;
}

static uint32_t explorer_fnv1a(const uint8_t* p, uint32_t n) {
    uint32_t h = 2166136261u;
    for (uint32_t i = 0; i < n; ++i) {
        h = (h ^ p[i]) * 16777619u;
    }
    return h;
}

/* The icon `asset` of the package at `path`, registered with the window the
 * first time it is seen (drawn in its own colors), else UI_ICON_NONE. */
static uint32_t explorer_package_icon(const char* path, const wasmos_wap_asset_t* asset) {
    const uint32_t hash = explorer_fnv1a(asset->data, asset->size);
    for (uint32_t i = 0; i < g_icon_count; ++i) {
        if (g_icons[i].size == asset->size && g_icons[i].hash == hash &&
            strcmp(g_icons[i].path, path) == 0) {
            return g_icons[i].icon;
        }
    }
    uint32_t icon = UI_ICON_NONE;
    if (ui_icon_register_asset(&g_ctx, asset->format, asset->data, asset->size, 0, &icon) !=
        WASMOS_ERR_NONE) {
        return UI_ICON_NONE;
    }
    if (g_icon_count == g_icon_cap) {
        const uint32_t cap = g_icon_cap ? g_icon_cap * 2u : 16u;
        explorer_icon_t* grown = realloc(g_icons, cap * sizeof(*grown));
        if (!grown) {
            return icon; /* drawn, just not remembered */
        }
        g_icons = grown;
        g_icon_cap = cap;
    }
    char* copy = strdup(path);
    if (copy) {
        g_icons[g_icon_count++] = (explorer_icon_t){copy, asset->size, hash, icon};
    }
    return icon;
}

/* The package of entry `index` has been read whole: show its manifest's
 * display_name and icon in its row. A package without an app manifest, or
 * whose manifest does not parse, keeps its kind's look. */
static void explorer_package_show(int32_t index, const char* path) {
    explorer_entry_t* e = &g_entries.items[index];
    wasmos_wap_info_t info;
    wasmos_cbor_item_t root, item;
    const char* text;
    uint32_t len;
    if (wasmos_wap_read_header(g_pkg_prefix, g_pkg_len, &info) != WASMOS_ERR_NONE ||
        info.asset_count == 0 || g_pkg_len < info.asset_offset + info.asset_size) {
        return;
    }
    const uint8_t* table = g_pkg_prefix + info.asset_offset;
    if (wasmos_wap_manifest(table, info.asset_size, info.asset_count, &root) != WASMOS_ERR_NONE) {
        return;
    }
    if (wasmos_cbor_map_get(&root, "display_name", &item) == WASMOS_ERR_NONE &&
        wasmos_cbor_text(&item, &text, &len) == WASMOS_ERR_NONE && len > 0) {
        char* title = malloc(len + 1u);
        if (title) {
            /* A tab or a line break would split the row's columns. */
            for (uint32_t i = 0; i < len; ++i) {
                title[i] = (text[i] == '\t' || text[i] == '\n' || text[i] == '\r') ? ' ' : text[i];
            }
            title[len] = '\0';
            free(e->title);
            e->title = title;
        }
    }
    if (wasmos_cbor_map_get(&root, "icon", &item) == WASMOS_ERR_NONE &&
        wasmos_cbor_text(&item, &text, &len) == WASMOS_ERR_NONE && len > 0 &&
        len <= WASMOS_APP_ASSET_NAME_MAX) {
        char name[WASMOS_APP_ASSET_NAME_MAX + 1];
        wasmos_wap_asset_t asset;
        memcpy(name, text, len);
        name[len] = '\0';
        if (wasmos_wap_asset_find(table, info.asset_size, info.asset_count, name, &asset) ==
                WASMOS_ERR_NONE &&
            asset.size > 0) {
            e->icon = explorer_package_icon(path, &asset);
        }
    }
    if (!e->title && e->icon == UI_ICON_NONE) {
        return;
    }
    explorer_row_update(index);
    if (g_verbose >= 2) {
        printf("[explorer] package %s: %s%s\n",
               path,
               e->title ? e->title : e->name,
               e->icon != UI_ICON_NONE ? " (icon)" : "");
    }
}

/* The next step of reading the package open at g_pkg_fd: more of it, or its
 * CLOSE when it is read, cannot be read, or the user asked for something
 * meanwhile (that request runs once the package is closed, and the package
 * is read again later). */
static void explorer_pkg_continue(void) {
    if (g_pkg_len < g_pkg_need && !g_nav_queued && !g_spawn_queued && !g_stat_queued) {
        explorer_fs_start(STEP_PKG_READ, g_step_path);
        return;
    }
    if (g_pkg_len >= g_pkg_need && g_pkg_header_read && g_pkg_index < g_entries.count) {
        explorer_package_show(g_pkg_index, g_step_path);
    }
    explorer_fs_start(STEP_PKG_CLOSE, g_step_path);
}

/* A package READ answered `got` bytes (negative: failed). */
static void explorer_pkg_take(int32_t code, int32_t got) {
    int ok = code == 0 && got > 0 && (uint32_t)got <= g_pkg_want &&
             wasmos_xfer_buffer_read(g_fs_buffer, g_pkg_prefix + g_pkg_len, got, 0) == 0;
    explorer_fs_release_buffer();
    if (ok) {
        g_pkg_len += (uint32_t)got;
    }
    if (ok && g_pkg_len >= g_pkg_need && !g_pkg_header_read) {
        wasmos_wap_info_t info;
        g_pkg_header_read = 1;
        /* The packer places the asset table right after the header's own
         * small sections and bounds it by WASMOS_APP_MAX_ASSET_BYTES; a header
         * naming a table further out is not a package to read. */
        ok = wasmos_wap_read_header(g_pkg_prefix, g_pkg_len, &info) == WASMOS_ERR_NONE &&
             info.asset_count > 0 && info.asset_offset <= WASMOS_APP_MAX_ASSET_BYTES &&
             info.asset_size <= WASMOS_APP_MAX_ASSET_BYTES &&
             explorer_pkg_reserve(info.asset_offset + info.asset_size) == 0;
        if (ok) {
            g_pkg_need = info.asset_offset + info.asset_size;
        }
    }
    if (!ok) {
        g_pkg_header_read = 0; /* nothing to show */
        g_pkg_need = g_pkg_len;
    }
    explorer_pkg_continue();
}

/* STAT the next link of g_nav_entries from `from` on (STEP_NAV_LINK); once
 * none is left, sort the listing again -- a link to a folder sorts with the
 * folders -- make it the displayed directory, and list the folder tree. */
static void explorer_nav_links_next(int32_t from) {
    char path[EXPLORER_PATH_MAX];
    for (g_link_index = from; g_link_index < g_nav_entries.count; ++g_link_index) {
        const explorer_entry_t* e = &g_nav_entries.items[g_link_index];
        if (e->is_link && explorer_path_join(path, sizeof(path), g_nav_path, e->name) == 0) {
            explorer_fs_start(STEP_NAV_LINK, path);
            return;
        }
    }
    explorer_entries_sort(&g_nav_entries);
    explorer_commit_listing();
    explorer_tree_levels_reset(explorer_path_depth(g_current_path));
    explorer_tree_next(0);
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
    if (g_nav_queued && step != STEP_STAT && !g_spawn_queued && !explorer_pkg_step(step)) {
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
        explorer_nav_links_next(0);
        break;
    case STEP_NAV_LINK:
        explorer_fs_release_buffer();
        if (g_link_index < g_nav_entries.count) {
            explorer_entry_t* e = &g_nav_entries.items[g_link_index];
            /* A link that leads nowhere stays a file: opening it reports why. */
            if (code == 0 && ((uint32_t)r1 & S_IFMT) == S_IFDIR) {
                e->is_dir = 1;
            } else if (code == 0) {
                e->size_known = 1;
                e->size = (uint32_t)r0;
            }
        }
        explorer_nav_links_next(g_link_index + 1);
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
    case STEP_SIZE:
        explorer_fs_release_buffer();
        if (g_size_index < g_entries.count) {
            explorer_entry_t* e = &g_entries.items[g_size_index];
            char line[EXPLORER_PATH_MAX + 64];
            /* A file that cannot be read keeps a blank size and stays unknown, so
             * activating it asks again and reports why it failed. */
            if (code == 0) {
                e->size_known = 1;
                e->size = (uint32_t)r0;
                explorer_row_text(line, sizeof(line), g_size_index);
                (void)ui_component_list_set_item(&g_ctx, g_list_id, g_size_index, line);
            }
            g_size_index++;
        }
        break;
    case STEP_PKG_OPEN:
        explorer_fs_release_buffer();
        if (code != 0 || r0 < 0 || explorer_pkg_reserve(sizeof(wasmos_app_header_t)) != 0) {
            g_entries.items[g_pkg_index].package_read = 1; /* keeps its kind's look */
            g_pkg_index++;
            break;
        }
        g_pkg_fd = r0;
        g_pkg_len = 0;
        g_pkg_need = (uint32_t)sizeof(wasmos_app_header_t);
        g_pkg_header_read = 0;
        explorer_pkg_continue();
        break;
    case STEP_PKG_READ:
        explorer_pkg_take(code, r0);
        break;
    case STEP_PKG_CLOSE:
        g_pkg_fd = -1;
        /* Interrupted by a request of the user's: read again later. */
        if (g_pkg_len >= g_pkg_need && g_pkg_index < g_entries.count) {
            g_entries.items[g_pkg_index].package_read = 1;
            g_pkg_index++;
        }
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

/* A chunk of a listing has arrived: append its `bytes` from g_fs_buffer to
 * g_stream. Returns 1 when the next chunk (from cursor `next`) is now in
 * flight, 0 when the listing has ended -- complete, or failed with
 * g_stream_failed set -- and g_fs_buffer has been released. */
static int explorer_list_take(int32_t bytes, int32_t next) {
    if (bytes < 0 || bytes > g_list_cap) {
        g_stream_failed = 1;
    } else if (bytes > 0) {
        if (g_stream_len + bytes > g_stream_cap) {
            int32_t cap = g_stream_cap ? g_stream_cap : 1024;
            while (cap < g_stream_len + bytes) {
                cap *= 2;
            }
            char* grown = realloc(g_stream, (size_t)cap);
            if (!grown) {
                g_stream_failed = 1;
            } else {
                g_stream = grown;
                g_stream_cap = cap;
            }
        }
        if (!g_stream_failed &&
            wasmos_xfer_buffer_read(g_fs_buffer, g_stream + g_stream_len, bytes, 0) != 0) {
            g_stream_failed = 1;
        }
        if (!g_stream_failed) {
            g_stream_len += bytes;
        }
    }
    if (!g_stream_failed && next > 0) {
        g_list_cursor = next;
        if (explorer_fs_send_readdir() == 0) {
            return 1;
        }
        g_stream_failed = 1;
    }
    explorer_fs_release_buffer();
    return 0;
}

static void explorer_fs_on_message(const wasmos_ipc_message_t* msg) {
    if (msg->type == WASMOS_IPC_HANGUP) {
        g_fs_endpoint = -1;
        g_step = STEP_IDLE;
        g_fs_inflight_id = 0;
        g_pkg_fd = -1;
        explorer_fs_release_buffer();
        explorer_set_status("The filesystem service went away");
        return;
    }
    if (g_step == STEP_IDLE || msg->request_id != g_fs_inflight_id) {
        return; /* the answer to a request this process no longer waits for */
    }
    const int listing = g_step == STEP_NAV_LIST || g_step == STEP_TREE_LIST;
    if (listing && msg->type == FS_IPC_RESP && msg->arg0 == 0 &&
        explorer_list_take(msg->arg1, msg->arg3)) {
        return; /* the next chunk is in flight */
    }
    if ((msg->type == FS_IPC_ERROR || msg->type == FS_IPC_RESP) &&
        msg->arg0 == WASMOS_ERR_FS_CLIENT_INFLIGHT &&
        ++g_fs_inflight_tries < EXPLORER_FS_INFLIGHT_RETRIES) {
        explorer_fs_release_buffer();
        if (explorer_fs_issue(g_step) == 0) {
            return;
        }
    }
    if (listing) {
        /* The listing has ended; the step that follows may need g_fs_buffer. */
        explorer_fs_release_buffer();
    }
    if (msg->type == FS_IPC_RESP && msg->arg0 == 0 && g_stream_failed && listing) {
        explorer_fs_advance(WASMOS_NOMEM, 0, 0);
        return;
    }
    const int counts = g_step == STEP_STAT || g_step == STEP_SIZE || g_step == STEP_NAV_LINK ||
                       g_step == STEP_PKG_OPEN || g_step == STEP_PKG_READ;
    if (msg->type == FS_IPC_RESP && (counts ? msg->arg0 >= 0 : msg->arg0 == 0)) {
        explorer_fs_advance(0, msg->arg0, msg->arg1);
        return;
    }
    explorer_fs_advance(msg->arg0 < 0 ? msg->arg0 : WASMOS_ERR_FS_BACKEND_IPC, 0, 0);
}

/* --- Spawning ------------------------------------------------------------ */

/* The workbench's answer: the new process's pid, or why nothing started --
 * the user declined (WASMOS_ERR_WORKBENCH_CANCELLED), or a failure. */
static void explorer_on_launched(void* user, const wasmos_ipc_message_t* msg) {
    char line[EXPLORER_PATH_MAX + 64];
    (void)user;
    g_spawn_inflight_id = 0;
    (void)wasmos_xfer_buffer_release(g_spawn_buffer);
    g_spawn_buffer = -1;
    if (msg->type == WORKBENCH_IPC_RESP && msg->arg1 > 0) {
        snprintf(line, sizeof(line), "Started %s (pid %d)", g_spawn_name, (int)msg->arg1);
        explorer_set_status(line);
        return;
    }
    if (msg->type == WORKBENCH_IPC_ERROR && msg->arg0 == WASMOS_ERR_WORKBENCH_CANCELLED) {
        snprintf(line, sizeof(line), "Not started: %s", g_spawn_name);
        explorer_set_status(line);
        return;
    }
    explorer_set_statusf_error("Cannot start",
                               g_spawn_name,
                               msg->type == WORKBENCH_IPC_ERROR && msg->arg0 < 0
                                   ? msg->arg0
                                   : WASMOS_ERR_PROC_SPAWN_SPAWN_FAILED);
}

static void explorer_on_workbench(void* user, wasmos_sys_svc_watch_t* watch, int32_t endpoint) {
    (void)user;
    (void)watch;
    g_workbench_endpoint = endpoint;
    /* Its end arrives as a hangup (explorer_on_hangup). */
    (void)wasmos_ipc_peer_await(g_ctx.event_endpoint, endpoint);
}

/* The workbench ended (its supervisor starts it again): a launch it held is
 * answered by nobody now, and the next binding of the name is the new one even
 * on the same endpoint id. */
static void explorer_workbench_gone(void) {
    g_workbench_endpoint = -1;
    wasmos_sys_svc_watch_forget(&g_workbench_watch);
    if (g_spawn_inflight_id != 0) {
        wasmos_sys_intent_cancel(ui_loop(&g_ctx), g_spawn_inflight_id);
        g_spawn_inflight_id = 0;
        (void)wasmos_xfer_buffer_release(g_spawn_buffer);
        g_spawn_buffer = -1;
        explorer_set_statusf_error("Cannot start", g_spawn_name, WASMOS_PEER_GONE);
    }
    explorer_menu_ask();
}

static void explorer_on_appreg(void* user, wasmos_sys_svc_watch_t* watch, int32_t endpoint) {
    (void)user;
    (void)watch;
    g_appreg_endpoint = endpoint;
    /* Its end arrives as a hangup (explorer_on_hangup). */
    (void)wasmos_ipc_peer_await(g_ctx.event_endpoint, endpoint);
    explorer_describe_next();
}

/* The app registry ended (its supervisor starts it again): an OPENERS it held
 * is answered by nobody now. */
static void explorer_appreg_gone(void) {
    g_appreg_endpoint = -1;
    wasmos_sys_svc_watch_forget(&g_appreg_watch);
    if (g_describe_inflight_id != 0) {
        wasmos_sys_intent_cancel(ui_loop(&g_ctx), g_describe_inflight_id);
        g_describe_inflight_id = 0;
        (void)wasmos_xfer_buffer_release(g_describe_buffer);
        g_describe_buffer = -1;
    }
    /* Asked again of the registry's next instance. */
    for (int32_t i = 0; i < g_entries.count; ++i)
        if (!g_entries.items[i].trust_known)
            g_entries.items[i].trust_asked = 0;
    if (g_open_inflight_id != 0) {
        wasmos_sys_intent_cancel(ui_loop(&g_ctx), g_open_inflight_id);
        g_open_inflight_id = 0;
        (void)wasmos_xfer_buffer_release(g_open_buffer);
        g_open_buffer = -1;
        if (g_open_for_menu) {
            g_open_for_menu = 0;
            explorer_menu_answer(NULL);
        } else {
            explorer_set_statusf_error("Cannot open", g_open_path, WASMOS_PEER_GONE);
        }
    }
    explorer_menu_ask();
}

/* The registry's DESCRIBE answer for g_describe_path: record it in the row of
 * that package when the folder still shows it, and ask about the next. An
 * answer that is an error or cannot be read fails closed: the row is
 * unverified, under its file name and with its kind's icon, since a package
 * can make its answer too large to hold (a long display_name). A row whose
 * request the registry never answered (it ended) is asked again of the
 * registry's next instance. */
static void explorer_on_described(void* user, const wasmos_ipc_message_t* msg) {
    (void)user;
    g_describe_inflight_id = 0;
    const int32_t at = (int32_t)(sizeof(wasmos_appreg_request_t) + EXPLORER_PATH_MAX);
    wasmos_appreg_entry_t h;
    char* name = NULL;
    int ok = msg->type == APPREG_IPC_RESP && msg->arg1 == 1 && msg->arg2 >= (int32_t)sizeof(h) &&
             msg->arg2 <= (int32_t)EXPLORER_DESCRIBE_ROOM &&
             wasmos_xfer_buffer_read(g_describe_buffer, &h, (int32_t)sizeof(h), at) == 0 &&
             h.bytes <= (uint32_t)msg->arg2 && h.name_len > 0 &&
             h.bytes >= sizeof(h) + (uint32_t)h.name_len;
    if (ok) {
        name = (char*)malloc((size_t)h.name_len + 1u);
        ok =
            name && wasmos_xfer_buffer_read(
                        g_describe_buffer, name, (int32_t)h.name_len, at + (int32_t)sizeof(h)) == 0;
    }
    (void)wasmos_xfer_buffer_release(g_describe_buffer);
    g_describe_buffer = -1;
    const int answered = msg->type == APPREG_IPC_RESP || msg->type == APPREG_IPC_ERROR;
    for (int32_t i = 0; i < g_entries.count; ++i) {
        explorer_entry_t* e = &g_entries.items[i];
        char file[EXPLORER_PATH_MAX];
        if (!e->trust_asked || e->trust_known ||
            explorer_path_join(file, sizeof(file), g_current_path, e->name) != 0 ||
            strcmp(file, g_describe_path) != 0)
            continue;
        if (!answered) {
            e->trust_asked = 0;
            break;
        }
        free(e->trust_name);
        e->trust_name = NULL;
        e->trust_known = 1;
        if (ok) {
            name[h.name_len] = '\0';
            e->trust = h.trust;
            e->trust_flags = h.flags;
            e->trust_name = name;
            name = NULL;
        } else {
            e->trust = APP_TRUST_INVALID;
            e->trust_flags = WASMOS_APPREG_ENTRY_UNCHECKED | WASMOS_APPREG_ENTRY_RENAMED |
                             WASMOS_APPREG_ENTRY_ICON_WITHHELD;
            size_t n = strlen(e->name);
            if (explorer_ends_with_nocase(e->name, ".wap"))
                n -= 4u;
            e->trust_name = (char*)malloc(n + 1u);
            if (e->trust_name) {
                memcpy(e->trust_name, e->name, n);
                e->trust_name[n] = '\0';
            }
        }
        explorer_row_update(i);
        /* Only the marked rows: a folder of packages would flood the console. */
        if (g_verbose >= 2 && explorer_badge(e) != UI_BADGE_NONE)
            printf("[explorer] trust %s: %s%s%s%s\n",
                   file,
                   wasmos_app_trust_name(e->trust),
                   (e->trust_flags & WASMOS_APPREG_ENTRY_RENAMED) ? " renamed" : "",
                   (e->trust_flags & WASMOS_APPREG_ENTRY_UNCHECKED) ? " unchecked" : "",
                   (e->trust_flags & WASMOS_APPREG_ENTRY_ICON_WITHHELD) ? " withheld" : "");
        break;
    }
    free(name);
    explorer_describe_next();
}

/* Ask the app registry about the next package of the folder not yet asked
 * about (APPREG_IPC_DESCRIBE_REQ), one at a time. The request lies in a
 * buffer this process owns and lends the registry READ|WRITE: the descriptor,
 * the path, then room for the answer. A package that cannot be asked about
 * keeps its look. */
static void explorer_describe_next(void) {
    if (g_appreg_endpoint < 0 || g_describe_inflight_id != 0)
        return;
    for (int32_t i = 0; i < g_entries.count; ++i) {
        explorer_entry_t* e = &g_entries.items[i];
        if (e->is_dir || e->trust_asked || !explorer_ends_with_nocase(e->name, ".wap"))
            continue;
        e->trust_asked = 1;
        if (explorer_path_join(g_describe_path, sizeof(g_describe_path), g_current_path, e->name) !=
            0)
            continue;
        wasmos_appreg_request_t d;
        memset(&d, 0, sizeof(d));
        d.version = WASMOS_APPREG_VERSION;
        d.bytes = (uint16_t)sizeof(d);
        d.name_off = (uint32_t)sizeof(d);
        d.name_len = (uint32_t)strlen(g_describe_path);
        d.result_off = (uint32_t)sizeof(d) + EXPLORER_PATH_MAX;
        d.result_cap = EXPLORER_DESCRIBE_ROOM;
        const int32_t size = (int32_t)(d.result_off + d.result_cap);
        g_describe_buffer = wasmos_xfer_buffer_acquire(size);
        if (g_describe_buffer < 0) {
            g_describe_buffer = -1;
            return; /* memory is short: the rest keep their look */
        }
        if (wasmos_xfer_buffer_write(g_describe_buffer, &d, (int32_t)sizeof(d), 0) == 0 &&
            wasmos_xfer_buffer_write(
                g_describe_buffer, g_describe_path, (int32_t)d.name_len, (int32_t)d.name_off) ==
                0 &&
            wasmos_xfer_buffer_borrow(g_appreg_endpoint,
                                      g_describe_buffer,
                                      WASMOS_BUFFER_GRANT_READ | WASMOS_BUFFER_GRANT_WRITE) > 0 &&
            wasmos_sys_intent_send(ui_loop(&g_ctx),
                                   g_appreg_endpoint,
                                   g_ctx.event_endpoint,
                                   APPREG_IPC_DESCRIBE_REQ,
                                   g_describe_buffer,
                                   0,
                                   size,
                                   0,
                                   explorer_on_described,
                                   NULL,
                                   &g_describe_inflight_id) == 0)
            return;
        (void)wasmos_xfer_buffer_release(g_describe_buffer);
        g_describe_buffer = -1;
        g_describe_inflight_id = 0;
        return;
    }
    int any = 0;
    for (int32_t i = 0; i < g_entries.count && !any; ++i)
        any = g_entries.items[i].trust_asked;
    if (g_verbose >= 2 && any && !g_describe_reported) {
        g_describe_reported = 1;
        printf("[explorer] %s: packages described\n", g_current_path);
    }
}

/* Hand the package at `path`, with `arg` ("" for none) as its one argument,
 * spaces and all, to the workbench to start (WORKBENCH_IPC_LAUNCH_REQ with
 * WASMOS_WORKBENCH_LAUNCH_PATH): the explorer holds no authority to give a
 * package, and the workbench asks the user before it starts one that
 * declares more than any app gets. The request lies in a buffer this process
 * owns and lends the workbench READ|WRITE; the answer arrives on the window's
 * loop. The fs session must be idle (see g_spawn_queued). */
static void explorer_spawn_now(const char* path, const char* arg) {
    char line[EXPLORER_PATH_MAX + 32];
    const uint32_t len = (uint32_t)strlen(path);
    /* The argument list: the one argument and its NUL. */
    const uint32_t arg_len = arg[0] != '\0' ? (uint32_t)strlen(arg) + 1u : 0u;
    wasmos_workbench_request_t d;
    int32_t rc;
    if (g_workbench_endpoint < 0) {
        explorer_set_statusf_error("Cannot start", path, WASMOS_ERR_WORKBENCH_NOT_READY);
        return;
    }
    memset(&d, 0, sizeof(d));
    d.version = WASMOS_WORKBENCH_VERSION;
    d.bytes = (uint16_t)sizeof(d);
    d.flags = WASMOS_WORKBENCH_LAUNCH_PATH;
    d.name_off = (uint32_t)sizeof(d);
    d.name_len = len;
    d.args_off = (uint32_t)sizeof(d) + len;
    d.args_len = arg_len;
    const int32_t size = (int32_t)(sizeof(d) + len + arg_len);
    g_spawn_buffer = wasmos_xfer_buffer_acquire(size);
    if (g_spawn_buffer < 0) {
        explorer_set_statusf_error("Cannot start", path, g_spawn_buffer);
        g_spawn_buffer = -1;
        return;
    }
    rc = wasmos_xfer_buffer_write(g_spawn_buffer, &d, (int32_t)sizeof(d), 0);
    if (rc == 0)
        rc = wasmos_xfer_buffer_write(g_spawn_buffer, path, (int32_t)len, (int32_t)d.name_off);
    if (rc == 0 && arg_len > 0)
        rc = wasmos_xfer_buffer_write(g_spawn_buffer, arg, (int32_t)arg_len, (int32_t)d.args_off);
    if (rc == 0) {
        const int32_t grant =
            wasmos_xfer_buffer_borrow(g_workbench_endpoint,
                                      g_spawn_buffer,
                                      WASMOS_BUFFER_GRANT_READ | WASMOS_BUFFER_GRANT_WRITE);
        rc = grant > 0 ? 0 : (grant < 0 ? grant : WASMOS_ERR_XFER_BUFFER_INTERNAL);
    }
    if (rc == 0)
        rc = wasmos_sys_intent_send(ui_loop(&g_ctx),
                                    g_workbench_endpoint,
                                    g_ctx.event_endpoint,
                                    WORKBENCH_IPC_LAUNCH_REQ,
                                    g_spawn_buffer,
                                    0,
                                    size,
                                    0,
                                    explorer_on_launched,
                                    NULL,
                                    &g_spawn_inflight_id) == 0
                 ? 0
                 : WASMOS_PEER_GONE;
    if (rc != 0) {
        (void)wasmos_xfer_buffer_release(g_spawn_buffer);
        g_spawn_buffer = -1;
        g_spawn_inflight_id = 0;
        explorer_set_statusf_error("Cannot start", path, rc);
        return;
    }
    str_copy(g_spawn_name, sizeof(g_spawn_name), strrchr(path, '/') + 1);
    snprintf(line, sizeof(line), "Starting %s ...", g_spawn_name);
    ui_component_set_text(&g_ctx, g_status_id, line);
    ui_mark_dirty(&g_ctx);
}

/* Start the package at `path` with `arg` now, or once the fs request in
 * flight is done. */
static void explorer_spawn(const char* path, const char* arg) {
    char line[EXPLORER_PATH_MAX + 32];
    if (g_spawn_inflight_id != 0 || g_spawn_queued) {
        snprintf(line, sizeof(line), "Still starting %s ...", g_spawn_name);
        explorer_set_status(line);
        return;
    }
    if (g_step != STEP_IDLE) {
        str_copy(g_spawn_queued_path, sizeof(g_spawn_queued_path), path);
        str_copy(g_spawn_queued_arg, sizeof(g_spawn_queued_arg), arg);
        str_copy(g_spawn_name, sizeof(g_spawn_name), strrchr(path, '/') + 1);
        g_spawn_queued = 1;
        return;
    }
    explorer_spawn_now(path, arg);
}

/* --- Opening documents --------------------------------------------------- */

static void explorer_show_file(int32_t index, const char* path);

/* The file g_open_path names no app opens (or the workbench could not say):
 * show its kind and size when the listing still holds it. */
static void explorer_open_fallback(void) {
    const char* name = strrchr(g_open_path, '/') + 1;
    const size_t dir_len = (size_t)(name - g_open_path) - 1u;
    const int same_dir = strlen(g_current_path) == (dir_len ? dir_len : 1u) &&
                         strncmp(g_current_path, g_open_path, dir_len ? dir_len : 1u) == 0;
    for (int32_t i = 0; same_dir && i < g_entries.count; ++i)
        if (strcmp(g_entries.items[i].name, name) == 0) {
            explorer_show_file(i, g_open_path);
            return;
        }
    char line[EXPLORER_PATH_MAX + 32];
    snprintf(line, sizeof(line), "No app opens %s", name);
    explorer_set_status(line);
}

/* The registry's OPENERS records, `bytes` bytes of `count` records at
 * `data`, as lines "<role>\t<name>\t<path>\n" into `out` (`cap` bytes, NUL
 * included). A record that does not fit what was written ends the lines; one
 * whose name or path holds a tab or newline, or that does not fit `out`, is
 * left out. Returns 0, or -1 when a record is malformed. */
static int explorer_opener_lines(const uint8_t* data, uint32_t bytes, int32_t count, char* out,
                                 size_t cap) {
    size_t at = 0;
    out[0] = '\0';
    for (int32_t i = 0, off = 0; i < count; ++i) {
        wasmos_appreg_opener_t o;
        if (bytes - (uint32_t)off < sizeof(o))
            return -1;
        memcpy(&o, data + off, sizeof(o));
        if (o.bytes < sizeof(o) + (uint32_t)o.name_len + o.path_len ||
            o.bytes > bytes - (uint32_t)off)
            return -1;
        const char* name = (const char*)data + off + sizeof(o);
        const char* path = name + o.name_len;
        off += (int32_t)o.bytes;
        int clean = 1;
        for (uint32_t k = 0; k < (uint32_t)o.name_len + o.path_len; ++k)
            if (name[k] == '\t' || name[k] == '\n' || name[k] == '\0')
                clean = 0;
        const size_t need = 7u + o.name_len + 1u + o.path_len + 1u;
        if (!clean || at + need >= cap)
            continue;
        const char* role = o.role == WASMOS_APPREG_ROLE_VIEWER ? "viewer" : "editor";
        memcpy(out + at, role, 6);
        out[at + 6] = '\t';
        at += 7;
        memcpy(out + at, name, o.name_len);
        at += o.name_len;
        out[at++] = '\t';
        memcpy(out + at, path, o.path_len);
        at += o.path_len;
        out[at++] = '\n';
        out[at] = '\0';
    }
    return 0;
}

/* The registry's OPENERS answer: its first record names the app a double
 * click opens the document in; start it on the document. */
static void explorer_on_openers(void* user, const wasmos_ipc_message_t* msg) {
    static uint8_t records[EXPLORER_OPENERS_CAP];
    char lines[EXPLORER_OPENER_LINES];
    char package[EXPLORER_PATH_MAX];
    (void)user;
    g_open_inflight_id = 0;
    int found = 0;
    int answered = 0;
    if (msg->type == APPREG_IPC_RESP && msg->arg1 > 0 && msg->arg2 > 0 &&
        (uint32_t)msg->arg2 <= EXPLORER_OPENERS_CAP &&
        wasmos_xfer_buffer_read(g_open_buffer,
                                records,
                                msg->arg2,
                                (int32_t)(sizeof(wasmos_appreg_request_t) + EXPLORER_PATH_MAX)) ==
            0 &&
        explorer_opener_lines(records, (uint32_t)msg->arg2, msg->arg1, lines, sizeof(lines)) == 0 &&
        lines[0] != '\0') {
        answered = 1;
    }
    (void)wasmos_xfer_buffer_release(g_open_buffer);
    g_open_buffer = -1;
    if (g_open_for_menu) {
        g_open_for_menu = 0;
        explorer_menu_answer(answered ? lines : NULL);
        explorer_menu_ask();
        return;
    }
    if (answered) {
        char* end = strchr(lines, '\n');
        char* tab1 = strchr(lines, '\t');
        char* tab2 = tab1 ? strchr(tab1 + 1, '\t') : NULL;
        if (end && tab2 && tab2 < end) {
            *end = '\0';
            str_copy(package, sizeof(package), tab2 + 1);
            found = package[0] == '/';
        }
    }
    if (found) {
        explorer_spawn(package, g_open_path);
    } else if (msg->type == APPREG_IPC_ERROR && msg->arg0 == WASMOS_ERR_APPREG_NOT_READY) {
        /* The registry has not listed the apps yet: asking again later can
         * find an app, which the file's kind and size would hide. */
        explorer_set_status("The applications are still being found; try again");
    } else {
        explorer_open_fallback();
    }
    explorer_menu_ask();
}

/* Ask the app registry which apps open the document at `path`
 * (APPREG_IPC_OPENERS_REQ) and, once it answers, start the first on it, or
 * with `for_menu` list them all in the context menu. The request lies in a
 * buffer this process owns and lends the registry READ|WRITE: the
 * descriptor, the path, then room for the answer. Returns 0 when the question
 * is on its way, -1 when it cannot be asked (no registry, one already in
 * flight, or the request could not be set up). */
static int explorer_open_document(const char* path, int32_t for_menu) {
    wasmos_appreg_request_t d;
    const uint32_t len = (uint32_t)strlen(path);
    if (g_appreg_endpoint < 0 || g_open_inflight_id != 0 || len >= EXPLORER_PATH_MAX)
        return -1;
    memset(&d, 0, sizeof(d));
    d.version = WASMOS_APPREG_VERSION;
    d.bytes = (uint16_t)sizeof(d);
    d.name_off = (uint32_t)sizeof(d);
    d.name_len = len;
    d.result_off = (uint32_t)sizeof(d) + EXPLORER_PATH_MAX;
    d.result_cap = EXPLORER_OPENERS_CAP;
    const int32_t size = (int32_t)(d.result_off + d.result_cap);
    g_open_buffer = wasmos_xfer_buffer_acquire(size);
    if (g_open_buffer < 0) {
        g_open_buffer = -1;
        return -1;
    }
    int32_t rc = wasmos_xfer_buffer_write(g_open_buffer, &d, (int32_t)sizeof(d), 0);
    if (rc == 0)
        rc = wasmos_xfer_buffer_write(g_open_buffer, path, (int32_t)len, (int32_t)d.name_off);
    if (rc == 0) {
        const int32_t grant = wasmos_xfer_buffer_borrow(
            g_appreg_endpoint, g_open_buffer, WASMOS_BUFFER_GRANT_READ | WASMOS_BUFFER_GRANT_WRITE);
        rc = grant > 0 ? 0 : -1;
    }
    if (rc == 0)
        rc = wasmos_sys_intent_send(ui_loop(&g_ctx),
                                    g_appreg_endpoint,
                                    g_ctx.event_endpoint,
                                    APPREG_IPC_OPENERS_REQ,
                                    g_open_buffer,
                                    0,
                                    size,
                                    0,
                                    explorer_on_openers,
                                    NULL,
                                    &g_open_inflight_id) == 0
                 ? 0
                 : -1;
    if (rc != 0) {
        (void)wasmos_xfer_buffer_release(g_open_buffer);
        g_open_buffer = -1;
        g_open_inflight_id = 0;
        return -1;
    }
    str_copy(g_open_path, sizeof(g_open_path), path);
    g_open_for_menu = for_menu;
    return 0;
}

/* --- UI actions ---------------------------------------------------------- */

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
        explorer_spawn(path, "");
    } else if (explorer_open_document(path, 0) != 0) {
        explorer_show_file(index, path);
    }
}

/* Show the kind and size of file `index` (at `path`), fetching its size first
 * when the listing has none yet. */
static void explorer_show_file(int32_t index, const char* path) {
    const explorer_entry_t* entry = &g_entries.items[index];
    if (entry->size_known) {
        char line[EXPLORER_PATH_MAX + 64];
        char size[24];
        explorer_format_size(size, sizeof(size), entry->size);
        snprintf(line,
                 sizeof(line),
                 "%s - %s, %s (%u bytes)",
                 entry->name,
                 explorer_kind_of(entry).kind,
                 size,
                 (unsigned)entry->size);
        explorer_set_status(line);
    } else if (g_step == STEP_IDLE && g_fs_endpoint >= 0) {
        explorer_fs_start(STEP_STAT, path);
    } else if (g_step == STEP_SIZE || explorer_pkg_step(g_step)) {
        /* A size STAT or a package read is in flight: this one is served when
         * that is answered (a package read closes its package first), ahead
         * of the next size or package. */
        str_copy(g_stat_queued_path, sizeof(g_stat_queued_path), path);
        g_stat_queued = 1;
    }
}

/* --- The context menu ---------------------------------------------------- */

/* The row the context menu is for, as an index into the listing shown now:
 * -1 when the window has moved to another directory or the entry is gone. */
static int32_t explorer_menu_row(void) {
    if (strcmp(g_current_path, g_menu_dir) != 0)
        return -1;
    for (int32_t i = 0; i < g_entries.count; ++i)
        if (strcmp(g_entries.items[i].name, g_menu_name) == 0)
            return i;
    return -1;
}

static void explorer_menu_apps_clear(void) {
    for (int32_t i = 0; i < g_menu_app_count; ++i)
        free(g_menu_apps[i]);
    g_menu_app_count = 0;
}

/* Keep `path` as the next "Open with" entry's package; its index, or -1 when
 * memory runs out. */
static int32_t explorer_menu_app_add(const char* path) {
    if (g_menu_app_count == g_menu_app_cap) {
        const int32_t cap = g_menu_app_cap > 0 ? g_menu_app_cap * 2 : 4;
        char** apps = (char**)realloc(g_menu_apps, (size_t)cap * sizeof(*apps));
        if (!apps)
            return -1;
        g_menu_apps = apps;
        g_menu_app_cap = cap;
    }
    const size_t len = strlen(path) + 1u;
    char* copy = (char*)malloc(len);
    if (!copy)
        return -1;
    memcpy(copy, path, len);
    g_menu_apps[g_menu_app_count] = copy;
    return g_menu_app_count++;
}

/* "Open": what a double click on the row does. */
static void explorer_on_menu_open(ui_context_t* ctx, int32_t id, void* user) {
    (void)ctx;
    (void)id;
    (void)user;
    const int32_t row = explorer_menu_row();
    if (row < 0) {
        explorer_set_status("That item is no longer listed");
        return;
    }
    explorer_activate(row);
}

/* An "Open with" entry: start its app on the row's file. */
static void explorer_on_menu_app(ui_context_t* ctx, int32_t id, void* user) {
    char file[EXPLORER_PATH_MAX];
    const intptr_t index = (intptr_t)user;
    (void)ctx;
    (void)id;
    if (index < 0 || index >= g_menu_app_count ||
        explorer_path_join(file, sizeof(file), g_menu_dir, g_menu_name) != 0)
        return;
    explorer_spawn(g_menu_apps[index], file);
}

/* Rebuild the menu's entries -- "Open", then "Open with" listing every app of
 * `lines` (the OPENERS answer, "<role>\t<name>\t<path>\n" per app, the order
 * kept) when there are any -- and open it at the point the row was clicked.
 * `lines` is NULL for a row no app is asked about (a folder, a package) or one
 * the workbench could not answer for. */
static void explorer_menu_show(const char* lines) {
    char label[EXPLORER_PATH_MAX];
    char path[EXPLORER_PATH_MAX];
    ui_menu_item_dismiss_popup(&g_ctx, NULL);
    ui_component_remove_children(&g_ctx, g_menu_id);
    explorer_menu_apps_clear();
    g_menu_open_with_id = 0;
    g_menu_reported = 0;
    g_menu_sub_reported = 0;
    const int32_t open_id = ui_menu_item_add_item(&g_ctx, g_menu_id, "Open");
    if (open_id > 0)
        ui_component_set_button_action(&g_ctx, open_id, explorer_on_menu_open, NULL);
    for (const char* line = lines; line && *line;) {
        const char* end = strchr(line, '\n');
        const char* tab1 = strchr(line, '\t');
        const char* tab2 = tab1 ? strchr(tab1 + 1, '\t') : NULL;
        if (!end)
            break;
        if (tab2 && tab2 < end && (size_t)(tab2 - tab1 - 1) < sizeof(label) &&
            (size_t)(end - tab2 - 1) < sizeof(path)) {
            str_copy_bytes(
                label, sizeof(label), (const uint8_t*)(tab1 + 1), (size_t)(tab2 - tab1 - 1));
            str_copy_bytes(
                path, sizeof(path), (const uint8_t*)(tab2 + 1), (size_t)(end - tab2 - 1));
            if (path[0] == '/') {
                if (g_menu_open_with_id <= 0)
                    g_menu_open_with_id = ui_menu_item_add_item(&g_ctx, g_menu_id, "Open with");
                const int32_t index = explorer_menu_app_add(path);
                const int32_t app_id =
                    (g_menu_open_with_id > 0 && index >= 0)
                        ? ui_menu_item_add_item(&g_ctx, g_menu_open_with_id, label)
                        : -1;
                if (app_id > 0)
                    ui_component_set_button_action(
                        &g_ctx, app_id, explorer_on_menu_app, (void*)(intptr_t)index);
            }
        }
        line = end + 1;
    }
    const int32_t rc = ui_menu_popup(&g_ctx, g_menu_id, g_menu_x, g_menu_y);
    if (rc != WASMOS_ERR_NONE)
        explorer_set_statusf_error("Cannot show the menu for", g_menu_name, rc);
}

/* The workbench's OPENERS answer for the context menu's row, NULL for none.
 * An answer for a row the menu is no longer for (a later right click is
 * about another row, waiting to be asked) or for a row no longer shown (the
 * window moved to another directory) is dropped. */
static void explorer_menu_answer(const char* lines) {
    char file[EXPLORER_PATH_MAX];
    if (explorer_path_join(file, sizeof(file), g_menu_dir, g_menu_name) != 0 ||
        strcmp(file, g_open_path) != 0 || explorer_menu_row() < 0)
        return;
    explorer_menu_show(lines);
}

/* Ask about the menu's row now if it is waiting and no OPENERS is in flight;
 * a row that can no longer be asked about gets the menu without "Open with",
 * one no longer shown gets none. */
static void explorer_menu_ask(void) {
    char path[EXPLORER_PATH_MAX];
    if (!g_menu_waiting || g_open_inflight_id != 0)
        return;
    g_menu_waiting = 0;
    if (explorer_menu_row() < 0 ||
        explorer_path_join(path, sizeof(path), g_menu_dir, g_menu_name) != 0)
        return;
    if (explorer_open_document(path, 1) != 0)
        explorer_menu_show(NULL);
}

/* A right click on row `index`: select it (libui did) and open the context
 * menu at the pointer, once the workbench has said which apps open a
 * document. */
static void explorer_on_list_secondary(ui_context_t* ctx, int32_t id, int32_t index, void* user) {
    char path[EXPLORER_PATH_MAX];
    (void)id;
    (void)user;
    if (index < 0 || index >= g_entries.count || g_menu_id <= 0)
        return;
    const explorer_entry_t* entry = &g_entries.items[index];
    if (explorer_path_join(path, sizeof(path), g_current_path, entry->name) != 0)
        return;
    str_copy(g_menu_dir, sizeof(g_menu_dir), g_current_path);
    str_copy(g_menu_name, sizeof(g_menu_name), entry->name);
    g_menu_x = ctx->pointer_x;
    g_menu_y = ctx->pointer_y;
    g_menu_waiting = 0;
    if (entry->is_dir || explorer_ends_with(entry->name, ".wap")) {
        explorer_menu_show(NULL);
    } else if (g_open_inflight_id != 0) {
        /* One OPENERS at a time: an earlier one for this row answers for
         * it; another's answer is dropped, and this row is asked about
         * once it has come (explorer_menu_ask). */
        g_menu_waiting = !(g_open_for_menu && strcmp(g_open_path, path) == 0);
    } else if (explorer_open_document(path, 1) != 0) {
        explorer_menu_show(NULL);
    }
}

/* -vv: write where a popup of the context menu is once it shows,
 * "[explorer] menu <title> at <x> <y> <w> <h>: <entry> | <entry> ...", screen
 * coordinates, the entries top to bottom, every row the same height. The line
 * is formatted whole and written with one printf, newline included, within
 * libc's 256-byte console write. An entry that does not fit whole is left out
 * with every entry after it, and " ..." ends the line in their place. */
static void explorer_menu_report_one(int32_t menu_id, const char* title, int32_t* reported) {
    static const char more[] = " ...";
    char line[255]; /* 254 characters and the NUL; the newline makes 255 */
    char entry[sizeof(line)];
    size_t len;
    ui_rect_t r;
    if (!ui_menu_popup_rect(&g_ctx, menu_id, &r)) {
        *reported = 0;
        return;
    }
    if (*reported)
        return;
    *reported = 1;
    snprintf(line,
             sizeof(line),
             "[explorer] menu %s at %d %d %d %d:",
             title,
             (int)r.x,
             (int)r.y,
             (int)r.w,
             (int)r.h);
    len = strlen(line);
    const ui_component_t* menu = ui_component_by_id(&g_ctx, menu_id);
    for (int32_t cid = menu ? menu->first_child_id : 0; cid > 0;) {
        const ui_component_t* child = ui_component_by_id(&g_ctx, cid);
        if (!child)
            break;
        const int n = snprintf(entry,
                               sizeof(entry),
                               "%s %s",
                               cid == menu->first_child_id ? "" : " |",
                               ui_component_get_text(&g_ctx, cid));
        /* An entry with others after it also leaves room for " ...". */
        const size_t reserve = child->next_sibling_id > 0 ? sizeof(more) - 1 : 0;
        if (n < 0 || len + (size_t)n + reserve + 1 > sizeof(line)) {
            str_copy(line + len, sizeof(line) - len, more);
            break;
        }
        str_copy(line + len, sizeof(line) - len, entry);
        len += (size_t)n;
        cid = child->next_sibling_id;
    }
    printf("%s\n", line);
}

static void explorer_menu_report(void) {
    if (g_verbose < 2 || g_menu_id <= 0)
        return;
    explorer_menu_report_one(g_menu_id, g_menu_name, &g_menu_reported);
    if (g_menu_open_with_id > 0)
        explorer_menu_report_one(g_menu_open_with_id, "Open with", &g_menu_sub_reported);
}

static void explorer_on_back(ui_context_t* ctx, int32_t id, void* user) {
    (void)ctx;
    (void)id;
    (void)user;
    if (g_history_pos > 0) {
        explorer_navigate_as(g_history[g_history_pos - 1], NAV_BACK);
    }
}

static void explorer_on_forward(ui_context_t* ctx, int32_t id, void* user) {
    (void)ctx;
    (void)id;
    (void)user;
    if (g_history_pos + 1 < g_history_count) {
        explorer_navigate_as(g_history[g_history_pos + 1], NAV_FORWARD);
    }
}

static void explorer_on_up(ui_context_t* ctx, int32_t id, void* user) {
    char parent[EXPLORER_PATH_MAX];
    (void)ctx;
    (void)id;
    (void)user;
    if (strcmp(g_current_path, "/") == 0) {
        return;
    }
    explorer_path_parent(parent, sizeof(parent), g_current_path);
    explorer_navigate(parent);
}

static void explorer_on_refresh(ui_context_t* ctx, int32_t id, void* user) {
    (void)ctx;
    (void)id;
    (void)user;
    explorer_navigate_as(g_current_path, NAV_REFRESH);
}

/* A breadcrumb segment: `level` components of the displayed path. */
static void explorer_on_crumb(ui_context_t* ctx, int32_t id, int32_t level, void* user) {
    char path[EXPLORER_PATH_MAX];
    (void)ctx;
    (void)id;
    (void)user;
    if (level >= explorer_path_depth(g_current_path)) {
        return; /* the directory already shown */
    }
    explorer_path_prefix(path, sizeof(path), g_current_path, level);
    explorer_navigate(path);
}

static void explorer_on_place(ui_context_t* ctx, int32_t id, int32_t index, void* user) {
    (void)ctx;
    (void)id;
    (void)user;
    if (index >= 0 && index < EXPLORER_PLACES &&
        strcmp(k_places[index].path, g_current_path) != 0) {
        explorer_navigate(k_places[index].path);
    }
}

static void explorer_on_list_activate(ui_context_t* ctx, int32_t id, int32_t index, void* user) {
    (void)ctx;
    (void)id;
    (void)user;
    explorer_activate(index);
}

static void explorer_on_tree_select(ui_context_t* ctx, int32_t id, int32_t index, void* user) {
    (void)ctx;
    (void)id;
    (void)user;
    if (index >= 0 && index < g_tree_count &&
        strcmp(g_tree_nodes[index].path, g_current_path) != 0) {
        explorer_navigate(g_tree_nodes[index].path);
    }
}

/* --- Window -------------------------------------------------------------- */

/* A flat, rounded icon button of the toolbar. */
static void explorer_style_nav_button(int32_t id, uint32_t icon) {
    ui_component_t* c = ui_component_by_id(&g_ctx, id);
    if (!c) {
        return;
    }
    c->preferred_h = EXPLORER_NAV_W; /* a row reads preferred_h as the width */
    c->bg_color = COLOR_BAR;
    c->fg_color = COLOR_TEXT;
    c->border_px = 0;
    c->radius = 6;
    c->clickable = 1;
    (void)ui_component_set_button_icon(&g_ctx, id, icon, EXPLORER_ICON_PX, COLOR_HOVER);
}

/* A caption above a sidebar section. */
static void explorer_style_caption(int32_t id, const char* text) {
    ui_component_t* c = ui_component_by_id(&g_ctx, id);
    if (!c) {
        return;
    }
    c->preferred_h = EXPLORER_CAPTION_H;
    c->bg_color = COLOR_SIDEBAR;
    c->fg_color = COLOR_MUTED;
    c->border_px = 0;
    c->padding_px = 6;
    ui_component_set_text(&g_ctx, id, text);
}

/* The flat row style every list of the window shares, on `bg`. */
static ui_row_style_t explorer_row_style(uint32_t bg) {
    ui_row_style_t s = ui_row_style_modern();
    s.row_h = EXPLORER_ROW_H;
    s.icon_px = EXPLORER_ICON_PX;
    s.bg = bg;
    s.header_bg = bg;
    s.selected_bg = COLOR_SELECTED;
    s.hover_bg = COLOR_HOVER;
    s.fg = COLOR_TEXT;
    s.muted_fg = COLOR_MUTED;
    s.separator = COLOR_BORDER;
    return s;
}

/* A row view without its own border or padding beyond the row inset. */
static void explorer_style_rows(int32_t id, uint32_t bg, int32_t height) {
    ui_component_t* c = ui_component_by_id(&g_ctx, id);
    if (!c) {
        return;
    }
    if (height > 0) {
        c->preferred_h = height;
    }
    c->bg_color = bg;
    c->border_px = 0;
    c->padding_px = 2;
    ui_row_style_t s = explorer_row_style(bg);
    (void)ui_component_set_row_style(&g_ctx, id, &s);
}

/* The directory explorer was started on, opened once the window is ready. */
static const char* g_start_dir = "/";

/* The window finished opening: list the start directory, or, with -v, report a
 * window that could not open, which otherwise ends explorer without a trace.
 *
 * The first listing waits for this so the window's process-manager requests
 * (the gfx and font name watches) are answered before any listing traffic
 * reaches the window's endpoint. */
static void explorer_on_ready(ui_context_t* ctx, int32_t status, void* user) {
    (void)ctx;
    (void)user;
    if (status == WASMOS_ERR_NONE) {
        g_fs_endpoint = wasmos_fs_endpoint();
        explorer_navigate(g_start_dir);
        return;
    }
    if (g_verbose) {
        printf("[explorer] cannot open the window: %s\n",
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
    g_back_id = ui_component_create_button(&g_ctx);
    g_forward_id = ui_component_create_button(&g_ctx);
    g_up_id = ui_component_create_button(&g_ctx);
    g_refresh_id = ui_component_create_button(&g_ctx);
    g_crumb_id = ui_component_create_breadcrumb(&g_ctx);
    g_body_id = ui_component_create_row(&g_ctx);
    g_sidebar_id = ui_component_create_panel(&g_ctx);
    g_places_caption_id = ui_component_create_label(&g_ctx);
    g_places_id = ui_component_create_list_view(&g_ctx);
    g_folders_caption_id = ui_component_create_label(&g_ctx);
    g_tree_id = ui_component_create_tree_view(&g_ctx);
    g_list_id = ui_component_create_list_view(&g_ctx);
    g_status_id = ui_component_create_label(&g_ctx);
    if (g_toolbar_id < 0 || g_back_id < 0 || g_forward_id < 0 || g_up_id < 0 || g_refresh_id < 0 ||
        g_crumb_id < 0 || g_body_id < 0 || g_sidebar_id < 0 || g_places_caption_id < 0 ||
        g_places_id < 0 || g_folders_caption_id < 0 || g_tree_id < 0 || g_list_id < 0 ||
        g_status_id < 0) {
        return -1;
    }

    /* Toolbar: the navigation buttons, then the breadcrumb taking the rest. */
    c = ui_component_by_id(&g_ctx, g_toolbar_id);
    c->preferred_h = EXPLORER_TOOLBAR_H;
    c->bg_color = COLOR_BAR;
    c->padding_px = 7;
    c->gap_px = 2;
    c->border_px = 0;
    explorer_style_nav_button(g_back_id, UI_ICON_ARROW_LEFT);
    explorer_style_nav_button(g_forward_id, UI_ICON_ARROW_RIGHT);
    explorer_style_nav_button(g_up_id, UI_ICON_ARROW_UP);
    explorer_style_nav_button(g_refresh_id, UI_ICON_REFRESH);
    c = ui_component_by_id(&g_ctx, g_crumb_id);
    c->bg_color = COLOR_FIELD;
    c->fg_color = COLOR_TEXT;
    c->border_px = 1;
    c->border_color = COLOR_BORDER;
    c->radius = 8;
    ui_component_set_text(&g_ctx, g_crumb_id, g_current_path);
    (void)ui_component_set_breadcrumb_action(
        &g_ctx, g_crumb_id, explorer_on_crumb, NULL, UI_ICON_MONITOR, COLOR_MUTED, COLOR_HOVER);

    /* Body: the sidebar, then the entries taking the rest. */
    c = ui_component_by_id(&g_ctx, g_body_id);
    c->preferred_h = EXPLORER_BODY_H;
    c->bg_color = COLOR_WINDOW;
    c->padding_px = 0;
    c->gap_px = 0;
    c->border_px = 0;
    c = ui_component_by_id(&g_ctx, g_sidebar_id);
    c->preferred_h = EXPLORER_SIDEBAR_W; /* the body row reads it as the width */
    c->bg_color = COLOR_SIDEBAR;
    c->padding_px = 6;
    c->gap_px = 2;
    c->border_px = 0;
    explorer_style_caption(g_places_caption_id, "Places");
    explorer_style_rows(g_places_id, COLOR_SIDEBAR, EXPLORER_PLACES * EXPLORER_ROW_H + 4);
    explorer_style_caption(g_folders_caption_id, "Folders");
    explorer_style_rows(g_tree_id,
                        COLOR_SIDEBAR,
                        EXPLORER_BODY_H - 12 - 2 * (EXPLORER_CAPTION_H + 2) -
                            (EXPLORER_PLACES * EXPLORER_ROW_H + 4) - 2);
    explorer_style_rows(g_list_id, COLOR_WINDOW, 0);
    c = ui_component_by_id(&g_ctx, g_list_id);
    c->padding_px = 6;
    /* Places keep no selection while the window shows somewhere else. */
    c = ui_component_by_id(&g_ctx, g_places_id);
    ((ui_list_view_data_t*)c->component_data)->style.keep_unselected = 1;
    for (int32_t i = 0; i < EXPLORER_PLACES; ++i) {
        if (ui_component_list_append(&g_ctx, g_places_id, k_places[i].label) == i) {
            (void)ui_component_list_set_icon(&g_ctx, g_places_id, i, k_places[i].icon, 0);
        }
    }
    const ui_list_column_t columns[] = {
        {(char*)"Name", 0, 0},
        {(char*)"Kind", EXPLORER_KIND_W, 0},
        {(char*)"Size", EXPLORER_SIZE_W, 1},
    };
    if (ui_list_view_set_columns(&g_ctx, g_list_id, columns, 3) != 0) {
        return -1;
    }

    c = ui_component_by_id(&g_ctx, g_status_id);
    c->preferred_h = EXPLORER_STATUS_H;
    c->bg_color = COLOR_BAR;
    c->fg_color = COLOR_MUTED;
    c->padding_px = 6;
    c->border_px = 0;

    ui_component_set_button_action(&g_ctx, g_back_id, explorer_on_back, NULL);
    ui_component_set_button_action(&g_ctx, g_forward_id, explorer_on_forward, NULL);
    ui_component_set_button_action(&g_ctx, g_up_id, explorer_on_up, NULL);
    ui_component_set_button_action(&g_ctx, g_refresh_id, explorer_on_refresh, NULL);
    ui_component_set_list_view_select_action(&g_ctx, g_places_id, explorer_on_place, NULL);
    ui_component_set_list_view_select_action(&g_ctx, g_tree_id, explorer_on_tree_select, NULL);
    ui_component_set_list_view_activate_action(&g_ctx, g_list_id, explorer_on_list_activate, NULL);
    ui_component_set_list_view_secondary_click_action(
        &g_ctx, g_list_id, explorer_on_list_secondary, NULL);
    /* The context menu: never in the tree; ui_menu_popup shows it. */
    g_menu_id = ui_component_create_menu_item(&g_ctx);
    explorer_update_nav_buttons();

    (void)ui_component_append_child(&g_ctx, g_ctx.root_id, g_toolbar_id);
    (void)ui_component_append_child(&g_ctx, g_toolbar_id, g_back_id);
    (void)ui_component_append_child(&g_ctx, g_toolbar_id, g_forward_id);
    (void)ui_component_append_child(&g_ctx, g_toolbar_id, g_up_id);
    (void)ui_component_append_child(&g_ctx, g_toolbar_id, g_refresh_id);
    (void)ui_component_append_child(&g_ctx, g_toolbar_id, g_crumb_id);
    (void)ui_component_append_child(&g_ctx, g_ctx.root_id, g_body_id);
    (void)ui_component_append_child(&g_ctx, g_body_id, g_sidebar_id);
    (void)ui_component_append_child(&g_ctx, g_sidebar_id, g_places_caption_id);
    (void)ui_component_append_child(&g_ctx, g_sidebar_id, g_places_id);
    (void)ui_component_append_child(&g_ctx, g_sidebar_id, g_folders_caption_id);
    (void)ui_component_append_child(&g_ctx, g_sidebar_id, g_tree_id);
    (void)ui_component_append_child(&g_ctx, g_body_id, g_list_id);
    (void)ui_component_append_child(&g_ctx, g_ctx.root_id, g_status_id);
    return 0;
}

/* Start queued work whose dependencies are no longer in flight. */
/* -vv, once every package of the listing has been read: where each row in
 * sight is on screen, "[explorer] row <name> at <x> <y>" (a point on its
 * name), then "[explorer] <directory>: packages read". */
static void explorer_on_located(ui_context_t* ctx, int32_t status, int32_t x, int32_t y,
                                void* user) {
    ui_rect_t r;
    (void)user;
    for (int32_t i = 0; status == WASMOS_ERR_NONE && i < g_entries.count; ++i)
        if (ui_component_list_row_rect(ctx, g_list_id, i, &r) == 1)
            printf("[explorer] row %s at %d %d\n",
                   g_entries.items[i].name,
                   (int)(x + r.x + r.w / 4),
                   (int)(y + r.y + r.h / 2));
    printf("[explorer] %s: packages read\n", g_current_path);
}

static void explorer_run_queued(void) {
    char path[EXPLORER_PATH_MAX];
    if (g_step != STEP_IDLE) {
        return;
    }
    if (g_spawn_queued && g_spawn_inflight_id == 0) {
        g_spawn_queued = 0;
        char arg[EXPLORER_PATH_MAX];
        str_copy(path, sizeof(path), g_spawn_queued_path);
        str_copy(arg, sizeof(arg), g_spawn_queued_arg);
        explorer_spawn_now(path, arg);
    }
    if (g_nav_queued && g_spawn_inflight_id == 0 && !g_spawn_queued) {
        g_nav_queued = 0;
        str_copy(path, sizeof(path), g_nav_queued_path);
        explorer_navigate_as(path, g_nav_queued_kind);
        return;
    }
    if (g_stat_queued && g_step == STEP_IDLE && !g_nav_queued && g_fs_endpoint >= 0) {
        g_stat_queued = 0;
        str_copy(path, sizeof(path), g_stat_queued_path);
        explorer_fs_start(STEP_STAT, path);
        return;
    }
    /* Nothing the user asked for is waiting: fetch the next size. */
    if (g_step == STEP_IDLE && !g_nav_queued && !g_spawn_queued && g_spawn_inflight_id == 0 &&
        g_fs_endpoint >= 0 && explorer_next_unsized() >= 0) {
        char file[EXPLORER_PATH_MAX];
        if (explorer_path_join(
                file, sizeof(file), g_current_path, g_entries.items[g_size_index].name) != 0) {
            g_entries.items[g_size_index].size_known = 1;
            g_size_index++;
            return;
        }
        explorer_fs_start(STEP_SIZE, file);
        return;
    }
    /* Then the next package's name and icon. */
    if (g_step == STEP_IDLE && !g_nav_queued && !g_spawn_queued && g_spawn_inflight_id == 0 &&
        g_fs_endpoint >= 0 && explorer_next_unread_package() >= 0) {
        char file[EXPLORER_PATH_MAX];
        if (explorer_path_join(
                file, sizeof(file), g_current_path, g_entries.items[g_pkg_index].name) != 0) {
            g_entries.items[g_pkg_index].package_read = 1;
            g_pkg_index++;
            return;
        }
        explorer_fs_start(STEP_PKG_OPEN, file);
        return;
    }
    if (g_step == STEP_IDLE && g_verbose >= 2 && !g_pkg_reported && g_fs_endpoint >= 0 &&
        explorer_next_unsized() < 0 && explorer_next_unread_package() < 0) {
        g_pkg_reported = 1;
        if (ui_window_locate(&g_ctx, explorer_on_located, NULL) != WASMOS_ERR_NONE)
            printf("[explorer] %s: packages read\n", g_current_path);
    }
}

static void explorer_on_fs_message(void* user, const wasmos_ipc_message_t* msg) {
    (void)user;
    explorer_fs_on_message(msg);
}

/* A peer of the window ended that is neither the compositor nor the font
 * service: fs-manager, the workbench that starts packages for explorer, or the
 * app registry that says which apps open a document. */
static void explorer_on_hangup(ui_context_t* ctx, const wasmos_ipc_message_t* msg) {
    (void)ctx;
    if (g_fs_endpoint >= 0 && msg->arg0 == g_fs_endpoint) {
        explorer_fs_on_message(msg);
    } else if (g_workbench_endpoint >= 0 && msg->arg0 == g_workbench_endpoint) {
        explorer_workbench_gone();
    } else if (g_appreg_endpoint >= 0 && msg->arg0 == g_appreg_endpoint) {
        explorer_appreg_gone();
    }
}

/* The answers to explorer's own requests reach it through the window's loop,
 * by message type. */
static int explorer_register_handlers(void) {
    wasmos_sys_event_loop_t* loop = ui_loop(&g_ctx);
    g_ctx.on_hangup = explorer_on_hangup;
    memset(&g_workbench_watch, 0, sizeof(g_workbench_watch));
    memset(&g_appreg_watch, 0, sizeof(g_appreg_watch));
    return (wasmos_sys_event_register(loop, FS_IPC_RESP, explorer_on_fs_message, NULL) != 0 ||
            wasmos_sys_event_register(loop, FS_IPC_ERROR, explorer_on_fs_message, NULL) != 0 ||
            wasmos_sys_svc_watch_start(&g_ctx.watches,
                                       &g_workbench_watch,
                                       WASMOS_WORKBENCH_NAME,
                                       0,
                                       explorer_on_workbench,
                                       NULL,
                                       NULL) != 0 ||
            wasmos_sys_svc_watch_start(&g_ctx.watches,
                                       &g_appreg_watch,
                                       WASMOS_APPREG_NAME,
                                       0,
                                       explorer_on_appreg,
                                       NULL,
                                       NULL) != 0)
               ? -1
               : 0;
}

int main(void) {
    char arg_buf[EXPLORER_PATH_MAX + 8];
    char* args[4];
    const int arg_count = wasmos_startup_argv(arg_buf, sizeof(arg_buf), args, 4);
    int status = 0;

    for (int i = 1; i < arg_count; ++i) {
        if (strcmp(args[i], "-vv") == 0) {
            g_verbose = 2;
        } else if (strcmp(args[i], "-v") == 0) {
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
            printf("[explorer] cannot set up the window\n");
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
        explorer_menu_report();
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
