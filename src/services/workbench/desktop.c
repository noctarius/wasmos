/* desktop.c - see desktop.h.
 *
 * libui is a header library whose component table is per translation unit;
 * this one fills its own when it opens the desktop window (ui_ctx_setup), and
 * the workbench's loop renders every window of the app from its own. */
#include "desktop.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "icon_cache.h"
#include "wasmos/api.h"
#include "wasmos/libui.h"
#include "wasmos/libui_svg.h"

/* The explorer, which opens a directory given as its one argument. */
#define EXPLORER_PATH "/boot/system/utils/explorer.wap"

/* The grid: cells of CELL_W x CELL_H filled top to bottom, then left to
 * right, from GRID_LEFT and below the menu bar (BAR_H, ui_open_menu_bar's
 * height) by GRID_TOP. An icon of ICON_PX is centred at the top of its cell
 * and its label below it in at most two lines of LABEL_CHARS bytes each. */
#define BAR_H 28
#define GRID_LEFT 12
#define GRID_TOP 12
#define CELL_W 96
#define CELL_H 88
#define ICON_PX 40
#define ICON_TOP 6
#define LABEL_TOP (ICON_TOP + ICON_PX + 6)
#define LABEL_LINE_H 16
#define LABEL_CHARS 14

#define COLOR_BACKGROUND 0xFF101820u
#define COLOR_SELECTED 0xFF203851u      /* #5AA9FF at 22% over the background */
#define COLOR_SELECTED_EDGE 0xFF4C799Bu /* #7EC8FF at 55% over the background */
#define SELECTED_RADIUS 8
#define COLOR_ICON 0xFFDDE8F0u
#define COLOR_LABEL 0xFFEEF2F6u

/* The desktop's own icons, full-color SVGs (desktop_icons/) the build
 * converts to TinyVG (BUILD.py), registered with the window when it opens. An
 * icon that does not register is drawn as its Lucide fallback instead
 * (item_icons_register). */
#pragma clang diagnostic push
#pragma clang diagnostic ignored "-Wc23-extensions"
static const uint8_t k_tvg_computer[] = {
#embed "desktop_icons/computer.tvg"
};
static const uint8_t k_tvg_user_files[] = {
#embed "desktop_icons/user_files.tvg"
};
static const uint8_t k_tvg_folder[] = {
#embed "desktop_icons/folder.tvg"
};
#pragma clang diagnostic pop
/* clang embeds a file it cannot find as an empty array when it also writes a
 * depfile, instead of failing; an empty icon here is that. */
_Static_assert(sizeof(k_tvg_computer) / sizeof(k_tvg_computer[0]) != 0 &&
                   sizeof(k_tvg_user_files) / sizeof(k_tvg_user_files[0]) != 0 &&
                   sizeof(k_tvg_folder) / sizeof(k_tvg_folder[0]) != 0,
               "desktop icon not embedded");

/* A listing older than this is asked for again while the desktop is open: the
 * filesystem sends no change notices. */
#define RESCAN_TICKS (5 * WASMOS_SCHED_TICK_HZ)

/* Set-1 scancodes the grid takes (ui_key_scancode). */
#define SC_ENTER 0x1Cu
#define SC_UP 0x48u
#define SC_DOWN 0x50u
#define SC_LEFT 0x4Bu
#define SC_RIGHT 0x4Du

typedef enum {
    ITEM_COMPUTER = 0, /* the explorer at "/" */
    ITEM_USER,         /* the explorer at "/user" */
    ITEM_FOLDER,       /* a directory: the explorer there */
    ITEM_PACKAGE,      /* a *.wap: started */
    ITEM_FILE,         /* anything else */
} item_kind_t;

typedef struct {
    item_kind_t kind;
    char* name; /* shown */
    char* path; /* absolute */
    uint32_t icon;
    char line1[LABEL_CHARS * 4 + 4]; /* the label, wrapped */
    char line2[LABEL_CHARS * 4 + 4];
} item_t;

static ui_context_t g_desk;
static int g_open; /* the window is set up (opening or open) */
static desktop_open_fn g_launch;
static int32_t g_canvas = -1;
static icon_cache_t g_icons;
static uint32_t g_icon_computer = UI_ICON_MONITOR;
static uint32_t g_icon_user = UI_ICON_HARD_DRIVE;
static uint32_t g_icon_folder = UI_ICON_FOLDER;

static desktop_listing_t g_listing;
static item_t* g_items;
static uint32_t g_item_count;
static int32_t g_selected = -1;
static uint32_t g_shown_hash; /* of what the last log line reported */
static int g_shown_logged;

static int32_t g_scanned_at; /* scheduler tick the last listing was asked for */
static int g_scanned_once;
static int g_click_rescan; /* the user clicked the desktop since */

/* ---- items ------------------------------------------------------------------- */

static void items_clear(void) {
    for (uint32_t i = 0; i < g_item_count; ++i) {
        free(g_items[i].name);
        free(g_items[i].path);
    }
    free(g_items);
    g_items = NULL;
    g_item_count = 0;
}

/* Bytewise compare, ASCII letters folded. */
static int name_cmp(const char* a, const char* b) {
    for (;; ++a, ++b) {
        unsigned ca = (unsigned char)*a, cb = (unsigned char)*b;
        if (ca >= 'A' && ca <= 'Z')
            ca += 'a' - 'A';
        if (cb >= 'A' && cb <= 'Z')
            cb += 'a' - 'A';
        if (ca != cb || ca == 0)
            return (int)ca - (int)cb;
    }
}

/* Folders first, then everything else, each by name. */
static int entry_cmp(const void* pa, const void* pb) {
    const desktop_entry_t* a = (const desktop_entry_t*)pa;
    const desktop_entry_t* b = (const desktop_entry_t*)pb;
    if (a->is_dir != b->is_dir)
        return a->is_dir ? -1 : 1;
    return name_cmp(a->name, b->name);
}

static int ends_with(const char* s, const char* suffix) {
    const size_t n = strlen(s), m = strlen(suffix);
    return n >= m && strcmp(s + n - m, suffix) == 0;
}

/* `n` bytes of `s` or fewer, never ending inside a UTF-8 sequence. */
static size_t utf8_cut(const char* s, size_t n) {
    while (n > 0 && ((unsigned char)s[n] & 0xC0u) == 0x80u)
        --n;
    return n;
}

/* Wrap `name` into the item's two label lines: the first breaks at the last
 * space that keeps it within LABEL_CHARS bytes (else at LABEL_CHARS), and a
 * second line too long to fit is cut and ends in "...". */
static void label_wrap(item_t* it) {
    const char* s = it->name;
    const size_t len = strlen(s);
    it->line2[0] = '\0';
    if (len <= LABEL_CHARS) {
        memcpy(it->line1, s, len + 1u);
        return;
    }
    size_t brk = 0;
    for (size_t i = 1; i <= LABEL_CHARS; ++i)
        if (s[i] == ' ')
            brk = i;
    size_t first = brk ? brk : utf8_cut(s, LABEL_CHARS);
    if (first == 0)
        first = LABEL_CHARS;
    memcpy(it->line1, s, first);
    it->line1[first] = '\0';
    const char* rest = s + first + (brk ? 1u : 0u);
    const size_t rest_len = strlen(rest);
    if (rest_len <= LABEL_CHARS) {
        memcpy(it->line2, rest, rest_len + 1u);
        return;
    }
    const size_t keep = utf8_cut(rest, LABEL_CHARS - 3u);
    memcpy(it->line2, rest, keep);
    memcpy(it->line2 + keep, "...", 4);
}

static int item_add(item_kind_t kind, const char* name, const char* path, uint32_t icon) {
    item_t* grown = (item_t*)realloc(g_items, (g_item_count + 1u) * sizeof(*grown));
    if (!grown)
        return -1;
    g_items = grown;
    item_t* it = &g_items[g_item_count];
    memset(it, 0, sizeof(*it));
    it->kind = kind;
    it->name = strdup(name);
    it->path = strdup(path);
    it->icon = icon;
    if (!it->name || !it->path) {
        free(it->name);
        free(it->path);
        return -1;
    }
    label_wrap(it);
    g_item_count++;
    return 0;
}

/* The first launcher the listing's packages hold for `path`, or NULL. */
static const app_entry_t* package_entry(const char* path) {
    for (uint32_t i = 0; i < g_listing.packages.count; ++i)
        if (strcmp(g_listing.packages.items[i].path, path) == 0)
            return &g_listing.packages.items[i];
    return NULL;
}

/* Build the items from g_listing: Computer; User files while the desktop
 * directory, which lives on the user volume, is there; then its entries. */
static void items_build(void) {
    char path[512];
    items_clear();
    (void)item_add(ITEM_COMPUTER, "Computer", "/", g_icon_computer);
    if (g_listing.found)
        (void)item_add(ITEM_USER, "User files", "/user", g_icon_user);
    for (uint32_t i = 0; i < g_listing.count; ++i) {
        const desktop_entry_t* d = &g_listing.items[i];
        const int n = snprintf(path, sizeof(path), "%s/%s", DESKTOP_DIR, d->name);
        if (n <= 0 || (size_t)n >= sizeof(path))
            continue;
        if (d->is_dir) {
            (void)item_add(ITEM_FOLDER, d->name, path, g_icon_folder);
        } else if (ends_with(d->name, ".wap")) {
            /* Named and drawn as its app manifest says, when it has one. */
            const app_entry_t* e = package_entry(path);
            const uint32_t icon =
                e ? icon_cache_entry_icon(&g_icons, &g_desk, e, UI_ICON_PACKAGE) : UI_ICON_PACKAGE;
            (void)item_add(ITEM_PACKAGE, e ? e->name : d->name, path, icon);
        } else {
            (void)item_add(ITEM_FILE, d->name, path, UI_ICON_FILE);
        }
    }
}

/* Log what is shown when it differs from what was last logged. */
static void items_log(void) {
    uint32_t h = 2166136261u;
    for (uint32_t i = 0; i < g_item_count; ++i)
        for (const char* p = g_items[i].path; *p; ++p)
            h = (h ^ (uint8_t)*p) * 16777619u;
    h ^= g_item_count;
    if (g_shown_logged && h == g_shown_hash)
        return;
    g_shown_logged = 1;
    g_shown_hash = h;
    printf("[workbench] desktop: %u items\n", (unsigned)g_item_count);
}

/* ---- the grid ------------------------------------------------------------------ */

/* Rows per column in a canvas `height` px tall (at least one). */
static int32_t grid_rows(int32_t height) {
    const int32_t rows = (height - BAR_H - GRID_TOP) / CELL_H;
    return rows > 0 ? rows : 1;
}

/* Columns that start inside a canvas `width` px wide (at least one): the
 * items of later columns are not drawn, so they are not selectable either. */
static int32_t grid_cols(int32_t width) {
    const int32_t cols = (width - GRID_LEFT + CELL_W - 1) / CELL_W;
    return cols > 0 ? cols : 1;
}

static void cell_origin(uint32_t index, int32_t rows, int32_t* x, int32_t* y) {
    *x = GRID_LEFT + (int32_t)(index / (uint32_t)rows) * CELL_W;
    *y = BAR_H + GRID_TOP + (int32_t)(index % (uint32_t)rows) * CELL_H;
}

/* The item under canvas-local (x, y), or -1. */
static int32_t item_at(int32_t x, int32_t y, int32_t height) {
    if (x < GRID_LEFT || y < BAR_H + GRID_TOP)
        return -1;
    const int32_t rows = grid_rows(height);
    const int32_t col = (x - GRID_LEFT) / CELL_W;
    const int32_t row = (y - BAR_H - GRID_TOP) / CELL_H;
    if (row >= rows)
        return -1;
    const int64_t index = (int64_t)col * rows + row;
    return index < (int64_t)g_item_count ? (int32_t)index : -1;
}

static void draw_centred(ui_context_t* ctx, const char* text, int32_t cx, int32_t y,
                         ui_rect_t clip) {
    if (!text[0])
        return;
    const int32_t w = ui_measure_text_in(ctx, NULL, text);
    ui_draw_text_in(ctx, NULL, cx - w / 2, y, text, COLOR_LABEL, clip);
}

static void desktop_paint(ui_context_t* ctx, int32_t id, ui_rect_t bounds, ui_rect_t clip,
                          void* user) {
    (void)id;
    (void)user;
    const int32_t rows = grid_rows(bounds.h);
    for (uint32_t i = 0; i < g_item_count; ++i) {
        int32_t x, y;
        cell_origin(i, rows, &x, &y);
        x += bounds.x;
        y += bounds.y;
        if (x >= bounds.x + bounds.w)
            break; /* columns past the right edge are not shown */
        const item_t* it = &g_items[i];
        if ((int32_t)i == g_selected) {
            /* A rounded box with a one-pixel edge: the edge color filled, the
             * inside filled over it one pixel in. */
            ui_fill_round_rect_clip(ctx->mapped_base,
                                    ctx->width,
                                    ctx->height,
                                    x + 2,
                                    y + 2,
                                    CELL_W - 4,
                                    CELL_H - 4,
                                    SELECTED_RADIUS,
                                    COLOR_SELECTED_EDGE,
                                    clip);
            ui_fill_round_rect_clip(ctx->mapped_base,
                                    ctx->width,
                                    ctx->height,
                                    x + 3,
                                    y + 3,
                                    CELL_W - 6,
                                    CELL_H - 6,
                                    SELECTED_RADIUS - 1,
                                    COLOR_SELECTED,
                                    clip);
        }
        (void)ui_draw_icon(
            ctx, it->icon, x + (CELL_W - ICON_PX) / 2, y + ICON_TOP, ICON_PX, COLOR_ICON, clip);
        draw_centred(ctx, it->line1, x + CELL_W / 2, y + LABEL_TOP, clip);
        draw_centred(ctx, it->line2, x + CELL_W / 2, y + LABEL_TOP + LABEL_LINE_H, clip);
    }
}

/* Open item `index`: a place or a folder in the explorer, a package started;
 * any other file has nothing to open it yet. */
static void item_open(int32_t index) {
    if (index < 0 || (uint32_t)index >= g_item_count || !g_launch)
        return;
    const item_t* it = &g_items[index];
    printf("[workbench] desktop open %s\n", it->name);
    switch (it->kind) {
    case ITEM_COMPUTER:
    case ITEM_USER:
    case ITEM_FOLDER: {
        /* The explorer's one argument, NUL-terminated (PROC_IPC_SPAWN_PATH). */
        const uint32_t len = (uint32_t)strlen(it->path) + 1u;
        g_launch(EXPLORER_PATH, it->path, len);
        break;
    }
    case ITEM_PACKAGE:
        g_launch(it->path, NULL, 0);
        break;
    case ITEM_FILE:
        /* TODO(#527): a file opens with the app whose manifest names its
         * type ("Open with"); until then a double click on one does nothing. */
        printf("[workbench] desktop: nothing opens %s\n", it->name);
        break;
    }
}

static void select_item(int32_t index) {
    if (index == g_selected)
        return;
    g_selected = index;
    ui_mark_dirty(&g_desk);
}

static void desktop_pointer(ui_context_t* ctx, int32_t id, int32_t x, int32_t y, uint32_t button,
                            uint32_t gesture, void* user) {
    (void)id;
    (void)user;
    const ui_component_t* c = ui_component_by_id(ctx, g_canvas);
    const int32_t height = c ? c->bounds.h : ctx->height;
    if (gesture == GFX_POINTER_GESTURE_DOWN) {
        g_click_rescan = 1;
        select_item(item_at(x, y, height));
        return;
    }
    if (gesture == GFX_POINTER_GESTURE_DOUBLE_CLICK && button == GFX_POINTER_BUTTON_LEFT)
        item_open(item_at(x, y, height));
}

static void desktop_key(ui_context_t* ctx, int32_t id, uint32_t key, uint32_t flags, void* user) {
    (void)id;
    (void)flags;
    (void)user;
    if (g_item_count == 0)
        return;
    const ui_component_t* c = ui_component_by_id(ctx, g_canvas);
    const int32_t rows = grid_rows(c ? c->bounds.h : ctx->height);
    const int64_t shown = (int64_t)rows * grid_cols(c ? c->bounds.w : ctx->width);
    const int32_t last =
        (int32_t)((int64_t)g_item_count < shown ? (int64_t)g_item_count : shown) - 1;
    int32_t at = g_selected;
    switch (ui_key_scancode(key)) {
    case SC_ENTER:
        item_open(g_selected);
        return;
    case SC_UP: /* within the column */
        if (at >= 0 && at % rows == 0)
            return;
        at = at < 0 ? 0 : at - 1;
        break;
    case SC_DOWN:
        if (at >= 0 && at % rows == rows - 1)
            return;
        at = at < 0 ? 0 : at + 1;
        break;
    case SC_LEFT:
        at = at < 0 ? 0 : at - rows;
        break;
    case SC_RIGHT:
        at = at < 0 ? 0 : at + rows;
        break;
    default:
        return;
    }
    if (at < 0 || at > last)
        return; /* the selection stays at the grid's edge */
    select_item(at);
}

/* ---- the window ------------------------------------------------------------------ */

static void desktop_on_ready(ui_context_t* ctx, int32_t status, void* user) {
    (void)user;
    if (status != WASMOS_ERR_NONE) {
        printf("[workbench] desktop window failed: %d\n", (int)status);
        return; /* close_requested is set; desktop_tick tears it down */
    }
    /* TODO(#594): the size is the display's when the window opened; after a
     * display mode change the desktop keeps it, leaving the compositor's
     * background beyond it or its right and bottom parts off screen. */
    ui_component_t* c = ui_component_by_id(ctx, g_canvas);
    if (c)
        c->preferred_h = ctx->height;
    /* The one desktop lies under every space (docs/architecture/20-graphics-
     * framebuffer-and-compositor.md, "Spaces"); ALL_SPACES takes the
     * system.control the workbench holds. */
    (void)ui_window_set_flags(ctx,
                              GFX_WINDOW_FLAG_BOTTOM | GFX_WINDOW_FLAG_NO_CHROME |
                                  GFX_WINDOW_FLAG_NO_TASK_LIST | GFX_WINDOW_FLAG_ALL_SPACES);
    ui_mark_dirty(ctx);
    printf("[workbench] desktop %dx%d\n", (int)ctx->width, (int)ctx->height);
}

/* Register the desktop's own icons with its window, each in its own colors;
 * one that does not register keeps its Lucide fallback. */
static void item_icons_register(void) {
    uint32_t icon = 0;
    if (ui_icon_register_tvg(&g_desk, k_tvg_computer, sizeof(k_tvg_computer), 0, &icon) ==
        WASMOS_ERR_NONE)
        g_icon_computer = icon;
    if (ui_icon_register_tvg(&g_desk, k_tvg_user_files, sizeof(k_tvg_user_files), 0, &icon) ==
        WASMOS_ERR_NONE)
        g_icon_user = icon;
    if (ui_icon_register_tvg(&g_desk, k_tvg_folder, sizeof(k_tvg_folder), 0, &icon) ==
        WASMOS_ERR_NONE)
        g_icon_folder = icon;
}

/* Forget the registered icons: they went with the window. */
static void item_icons_forget(void) {
    g_icon_computer = UI_ICON_MONITOR;
    g_icon_user = UI_ICON_HARD_DRIVE;
    g_icon_folder = UI_ICON_FOLDER;
}

int32_t desktop_open(ui_app_t* app, desktop_open_fn open) {
    if (g_open)
        return 0;
    if (ui_app_open_desktop(app, &g_desk, desktop_on_ready, NULL) != 0) {
        ui_destroy(&g_desk);
        return -1;
    }
    g_launch = open;
    g_open = 1;
    g_canvas = ui_component_create_canvas(&g_desk);
    ui_component_t* c = ui_component_by_id(&g_desk, g_canvas);
    if (c)
        c->bg_color = COLOR_BACKGROUND;
    (void)ui_component_set_canvas(&g_desk, g_canvas, desktop_paint, desktop_key, NULL);
    (void)ui_component_set_canvas_pointer(&g_desk, g_canvas, desktop_pointer);
    (void)ui_component_append_child(&g_desk, g_desk.root_id, g_canvas);
    ui_component_set_default_focus(&g_desk, g_canvas);
    item_icons_register();
    items_build();
    return 0;
}

int desktop_is_open(void) {
    return g_open;
}

void desktop_set_listing(desktop_listing_t* listing) {
    if (!g_open) {
        /* No window to show it in or to register its icons with. */
        desktop_listing_clear(listing);
        return;
    }
    desktop_listing_clear(&g_listing);
    g_listing = *listing;
    memset(listing, 0, sizeof(*listing));
    qsort(g_listing.items, g_listing.count, sizeof(desktop_entry_t), entry_cmp);
    /* The selection follows the item it was on, by path. */
    char* selected = g_selected >= 0 && (uint32_t)g_selected < g_item_count
                         ? strdup(g_items[g_selected].path)
                         : NULL;
    items_build();
    g_selected = -1;
    if (selected) {
        for (uint32_t i = 0; i < g_item_count; ++i)
            if (strcmp(g_items[i].path, selected) == 0)
                g_selected = (int32_t)i;
        free(selected);
    }
    items_log();
    ui_mark_dirty(&g_desk);
}

int desktop_scan_due(int32_t now_ticks) {
    if (!g_open || g_desk.open_step != UI_OPEN_READY)
        return 0;
    return !g_scanned_once || g_click_rescan || now_ticks - g_scanned_at > RESCAN_TICKS;
}

void desktop_scan_started(int32_t now_ticks) {
    g_scanned_at = now_ticks;
    g_scanned_once = 1;
    g_click_rescan = 0;
}

void desktop_tick(void) {
    if (!g_open || !(g_desk.close_requested || g_desk.peer_gone))
        return;
    /* A desktop has no close button; this is a failed open or a compositor
     * that went, which ends the workbench's bar as well. */
    ui_destroy(&g_desk);
    icon_cache_clear(&g_icons);
    item_icons_forget();
    g_open = 0;
    g_canvas = -1;
    g_selected = -1;
}
