/* desktop.c - see desktop.h.
 *
 * libui is a header library whose component table is per translation unit;
 * this one fills its own when it opens the desktop window (ui_ctx_setup), and
 * the workbench's loop renders every window of the app from its own. */
#include "desktop.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "appreg_client.h"
#include "icon_cache.h"
#include "wasmos/api.h"
#include "wasmos/app_verify.h"
#include "wasmos/libui.h"
#include "wasmos/libui_svg.h"

/* The explorer, which opens a directory given as its one argument. */
#define EXPLORER_PATH "/wasmos/system/utils/explorer.wap"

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
    uint8_t is_link; /* a symbolic link: drawn with the link arrow */
    /* What the scan shows a package as, before the registry's answer: its
     * manifest's name and icon, and a hash of the manifest's name, icon bytes
     * and capabilities -- a package whose hash changes is a different one. */
    char* own_name;
    uint32_t own_icon;
    uint32_t print;
    /* A package as the app registry describes it (APPREG_IPC_DESCRIBE_REQ):
     * asked about since the registry's listing last changed; answered, with
     * the trust level, the WASMOS_APPREG_ENTRY_* flags and the registry's
     * name for it. An answer stays shown until the next one arrives. */
    uint8_t trust_asked;
    uint8_t trust_known;
    uint8_t trust;
    uint8_t trust_flags;
    char* trust_name;
    char line1[LABEL_CHARS * 4 + 4]; /* the label, wrapped */
    char line2[LABEL_CHARS * 4 + 4];
} item_t;

static ui_context_t g_desk;
static int g_open; /* the window is set up (opening or open) */
static desktop_open_fn g_launch;
static desktop_open_document_fn g_open_document;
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

/* The registry's listing generation the packages were last described
 * against, 0 for none; a describe is in flight. */
static uint32_t g_trust_generation;
static uint32_t g_trust_instance; /* appreg_client_instance() at that listing */
static int g_describing;
static void describe_next(void);

/* ---- items ------------------------------------------------------------------- */

static void items_clear(void) {
    for (uint32_t i = 0; i < g_item_count; ++i) {
        free(g_items[i].name);
        free(g_items[i].path);
        free(g_items[i].trust_name);
        free(g_items[i].own_name);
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

/* Whether `s` ends in `suffix` (lower case), in any case: a FAT volume
 * without long names lists a file in capitals. */
static int ends_with(const char* s, const char* suffix) {
    const size_t n = strlen(s), m = strlen(suffix);
    if (n < m)
        return 0;
    for (size_t i = 0; i < m; ++i) {
        char c = s[n - m + i];
        if (c >= 'A' && c <= 'Z')
            c = (char)(c + ('a' - 'A'));
        if (c != suffix[i])
            return 0;
    }
    return 1;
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
    it->own_name = strdup(name);
    it->own_icon = icon;
    if (!it->name || !it->path || !it->own_name) {
        free(it->name);
        free(it->path);
        free(it->own_name);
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

/* The badge of item `it`: none until the registry has described it, or for a
 * package a trusted key verified. */
static uint32_t item_badge(const item_t* it) {
    if (it->kind != ITEM_PACKAGE || !it->trust_known || it->trust == APP_TRUST_SYSTEM ||
        it->trust == APP_TRUST_PUBLISHER)
        return UI_BADGE_NONE;
    return it->trust == APP_TRUST_INVALID && !(it->trust_flags & WASMOS_APPREG_ENTRY_UNCHECKED)
               ? UI_BADGE_ALTERED
               : UI_BADGE_UNVERIFIED;
}

/* Show package item `it` as the registry described it: under the registry's
 * name when the naming rule renamed it, with the package icon when the
 * registry withholds its own. */
static void item_trust_apply(item_t* it) {
    const int renamed =
        it->trust_known && (it->trust_flags & WASMOS_APPREG_ENTRY_RENAMED) && it->trust_name;
    const char* shown = renamed ? it->trust_name : it->own_name;
    if (strcmp(it->name, shown) != 0) {
        char* name = strdup(shown);
        if (name) {
            free(it->name);
            it->name = name;
            label_wrap(it);
        }
    }
    it->icon = it->trust_known && (it->trust_flags & WASMOS_APPREG_ENTRY_ICON_WITHHELD)
                   ? UI_ICON_PACKAGE
                   : it->own_icon;
}

/* The hash of what the scan read of a package (item_t.print); 0 for none. */
static uint32_t entry_print(const app_entry_t* e) {
    if (!e)
        return 0;
    uint32_t h = 2166136261u;
    for (const char* p = e->name; p && *p; ++p)
        h = (h ^ (uint8_t)*p) * 16777619u;
    for (uint32_t i = 0; e->icon && i < e->icon_size; ++i)
        h = (h ^ e->icon[i]) * 16777619u;
    h = (h ^ e->cap_mask) * 16777619u;
    h = (h ^ e->caps_known) * 16777619u;
    return h ? h : 1u;
}

/* Build the items from g_listing: Computer; User files while the desktop
 * directory, which lives on the user volume, is there; then its entries. A
 * package still listed keeps what the registry said of it and whether it was
 * asked since the registry's listing changed. */
static void items_build(void) {
    char path[512];
    item_t* old = g_items;
    const uint32_t old_count = g_item_count;
    g_items = NULL;
    g_item_count = 0;
    (void)item_add(ITEM_COMPUTER, "Computer", "/", g_icon_computer);
    if (g_listing.found)
        (void)item_add(ITEM_USER, "User files", "/user", g_icon_user);
    for (uint32_t i = 0; i < g_listing.count; ++i) {
        const desktop_entry_t* d = &g_listing.items[i];
        const int n = snprintf(path, sizeof(path), "%s/%s", DESKTOP_DIR, d->name);
        if (n <= 0 || (size_t)n >= sizeof(path))
            continue;
        int added;
        if (d->is_dir) {
            added = item_add(ITEM_FOLDER, d->name, path, g_icon_folder) == 0;
        } else if (ends_with(d->name, ".wap")) {
            /* Named and drawn as its app manifest says, when it has one. */
            const app_entry_t* e = package_entry(path);
            const uint32_t icon =
                e ? icon_cache_entry_icon(&g_icons, &g_desk, e, UI_ICON_PACKAGE) : UI_ICON_PACKAGE;
            added = item_add(ITEM_PACKAGE, e ? e->name : d->name, path, icon) == 0;
            if (added)
                g_items[g_item_count - 1].print = entry_print(e);
        } else {
            added = item_add(ITEM_FILE, d->name, path, UI_ICON_FILE) == 0;
        }
        if (added)
            g_items[g_item_count - 1].is_link = d->is_link;
    }
    for (uint32_t i = 0; i < g_item_count; ++i) {
        item_t* it = &g_items[i];
        for (uint32_t j = 0; it->kind == ITEM_PACKAGE && j < old_count; ++j) {
            item_t* was = &old[j];
            /* A file at the same path whose manifest reads differently is
             * another package: asked about afresh. */
            if (was->kind != ITEM_PACKAGE || strcmp(was->path, it->path) != 0 ||
                was->print != it->print)
                continue;
            it->trust_asked = was->trust_asked;
            it->trust_known = was->trust_known;
            it->trust = was->trust;
            it->trust_flags = was->trust_flags;
            it->trust_name = was->trust_name;
            was->trust_name = NULL;
            item_trust_apply(it);
            break;
        }
    }
    const item_t* keep = g_items;
    const uint32_t keep_count = g_item_count;
    g_items = old;
    g_item_count = old_count;
    items_clear();
    g_items = (item_t*)keep;
    g_item_count = keep_count;
    describe_next();
}

/* The file name of the package at `path` without ".wap", as a new string. */
static char* file_title(const char* path) {
    const char* base = strrchr(path, '/');
    base = base ? base + 1 : path;
    size_t n = strlen(base);
    if (ends_with(base, ".wap"))
        n -= 4u;
    char* out = (char*)malloc(n + 1u);
    if (out) {
        memcpy(out, base, n);
        out[n] = '\0';
    }
    return out;
}

/* Record the registry's answer for package item `it`. An error answer fails
 * closed -- unverified, under its file name, with the package icon -- since a
 * package can make its answer fail (a display_name too long for the room). */
static void item_described(item_t* it, int32_t status, uint8_t trust, uint8_t flags,
                           const char* name) {
    const uint32_t badge_was = item_badge(it);
    const uint8_t flags_was = it->trust_known ? it->trust_flags : 0xFFu;
    free(it->trust_name);
    it->trust_known = 1;
    if (status == WASMOS_ERR_NONE) {
        it->trust = trust;
        it->trust_flags = flags;
        it->trust_name = strdup(name);
    } else {
        it->trust = APP_TRUST_INVALID;
        it->trust_flags = WASMOS_APPREG_ENTRY_UNCHECKED | WASMOS_APPREG_ENTRY_RENAMED |
                          WASMOS_APPREG_ENTRY_ICON_WITHHELD;
        it->trust_name = file_title(it->path);
    }
    item_trust_apply(it);
    const uint32_t badge = item_badge(it);
    /* A marked package, once per change of what it shows. */
    if (badge != UI_BADGE_NONE && (badge != badge_was || it->trust_flags != flags_was))
        printf("[workbench] desktop trust %s: %s%s%s%s\n",
               it->path,
               wasmos_app_trust_name(it->trust),
               (it->trust_flags & WASMOS_APPREG_ENTRY_RENAMED) ? " renamed" : "",
               (it->trust_flags & WASMOS_APPREG_ENTRY_UNCHECKED) ? " unchecked" : "",
               (it->trust_flags & WASMOS_APPREG_ENTRY_ICON_WITHHELD) ? " withheld" : "");
    if (g_open)
        ui_mark_dirty(&g_desk);
}

/* The registry's answer about the package at `path`, for the item asked about
 * there (a package that replaced it since is asked about afresh).
 * WASMOS_PEER_GONE (the registry ended) leaves the item to be asked again. */
static void on_described(void* user, const char* path, int32_t status, uint8_t trust, uint8_t flags,
                         const char* name) {
    (void)user;
    g_describing = 0;
    for (uint32_t i = 0; i < g_item_count; ++i) {
        item_t* it = &g_items[i];
        if (it->kind != ITEM_PACKAGE || !it->trust_asked || strcmp(it->path, path) != 0)
            continue;
        if (status == WASMOS_PEER_GONE)
            it->trust_asked = 0;
        else
            item_described(it, status, trust, flags, name);
        break;
    }
    if (status != WASMOS_PEER_GONE)
        describe_next();
}

/* Ask the registry about the next package item not asked about since its
 * listing last changed, one at a time. Without a registry nothing is asked;
 * its next listing asks again (desktop_registry_listing). A package the
 * registry cannot be asked about (a path too long for a request) fails closed
 * at once; one that cannot be asked for now (memory, a registry going) is
 * asked again with the next listing. */
static void describe_next(void) {
    if (g_describing || !g_open || g_trust_generation == 0 || appreg_client_endpoint() < 0)
        return;
    for (uint32_t i = 0; i < g_item_count; ++i) {
        item_t* it = &g_items[i];
        if (it->kind != ITEM_PACKAGE || it->trust_asked)
            continue;
        it->trust_asked = 1;
        const int32_t rc = appreg_client_describe(it->path, on_described, NULL);
        if (rc == WASMOS_ERR_NONE) {
            g_describing = 1;
            return;
        }
        if (rc == WASMOS_INVAL) {
            item_described(it, rc, 0, 0, NULL);
            continue;
        }
        it->trust_asked = 0;
        return;
    }
}

void desktop_describe_more(void) {
    describe_next();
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
        (void)ui_draw_icon_badged(ctx,
                                  it->icon,
                                  item_badge(it) | (it->is_link ? UI_BADGE_LINK : UI_BADGE_NONE),
                                  x + (CELL_W - ICON_PX) / 2,
                                  y + ICON_TOP,
                                  ICON_PX,
                                  COLOR_ICON,
                                  clip);
        draw_centred(ctx, it->line1, x + CELL_W / 2, y + LABEL_TOP, clip);
        draw_centred(ctx, it->line2, x + CELL_W / 2, y + LABEL_TOP + LABEL_LINE_H, clip);
    }
}

/* Open item `index`: a place or a folder in the explorer, a package started,
 * any other file in the app that opens its type. */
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
        if (g_open_document)
            g_open_document(it->path);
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

int32_t desktop_open(ui_app_t* app, desktop_open_fn open, desktop_open_document_fn open_document) {
    if (g_open)
        return 0;
    if (ui_app_open_desktop(app, &g_desk, desktop_on_ready, NULL) != 0) {
        ui_destroy(&g_desk);
        return -1;
    }
    g_launch = open;
    g_open_document = open_document;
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
    g_trust_generation = 0;
    g_canvas = -1;
    g_selected = -1;
}

void desktop_registry_listing(uint32_t generation) {
    const uint32_t instance = appreg_client_instance();
    if (generation == g_trust_generation && instance == g_trust_instance)
        return;
    g_trust_generation = generation;
    g_trust_instance = instance;
    for (uint32_t i = 0; i < g_item_count; ++i)
        g_items[i].trust_asked = 0;
    describe_next();
}

void desktop_registry_gone(void) {
    g_trust_generation = 0;
}
