/* workbench - the desktop shell, and the reference for libui's menu system.
 *
 * It owns the top-of-screen menu bar with a "WasmOS" system menu (Reboot,
 * Shutdown), an "Applications" menu of the installed apps by category (the app
 * registry's LIST, appreg_client.c, an entry no trusted key verified carrying
 * a padlock badge; without the registry, a scan of APP_PATH, app_scan.c;
 * selecting one starts it), a "Windows" menu
 * that lists the running applications, grouped by owning process, with one
 * entry per window that focuses it, a "Space n/count" menu that names the
 * active space and makes and removes spaces, and a clock. The bar and the
 * desktop are on every space. It also serves the catalog as
 * the "workbench" service (WORKBENCH_IPC_LIST_REQ / LAUNCH_REQ), which the
 * `apps` utility and the explorer use; a document opened on the desktop starts
 * in the first app the registry's OPENERS names. It holds the shell's capabilities, so a
 * package that declares more than any app gets is started for a process that
 * could not start it itself only once the user says so, in a system-modal
 * window (#557; "launching" below). docs/architecture/20-graphics-framebuffer-
 * and-compositor.md, "Workbench", is the contract.
 *
 * The package kind is "app", not "service", although it lives with the
 * services and runs as a supervised unit (scripts/system/sysinit.rc): the
 * service kind would raise it into the service scheduling band
 * (pm_sched_prio_for_flags), which is meant for services that block at idle,
 * and a GUI shell belongs in the band of the apps it serves.
 *
 * What it demonstrates:
 *   - two windows on one endpoint and one loop (ui_app_t): the bar, opened
 *     with ui_app_open_menu_bar -- a topmost, chrome-less, task-list-less
 *     window spanning the display, rooted in a MENU_BAR at once, reporting
 *     through workbench_on_ready when it can be drawn -- and the launch
 *     confirmation, a system-modal window opened while a question is asked;
 *   - building menus as a component tree: ui_component_create_menu_item for a
 *     bar item, ui_menu_item_add_item for each entry, and a leaf's on_click for
 *     the action. Popups are separate compositor windows managed by libui;
 *   - an app-owned outer loop around libui's: the app loop's poll parks on
 *     its select set -- the windows' endpoint, its fs channel's doorbell, the
 *     rtc watch and the service endpoint -- with a ~250 ms bound
 *     (poll_timeout_ms), so pushed events, libui's replies and fs completions
 *     wake it at once while the clock and the app list still refresh at idle;
 *     the rtc and service loops are then taken from without parking and the
 *     frame repainted;
 *   - reading a service reply into a transfer buffer this app OWNS:
 *     GFX_IPC_GET_WINDOW_TITLE writes into a buffer acquired and mapped once
 *     here and borrowed WRITE to the compositor, so the request carries both the
 *     buffer id and the borrow id and the reply needs no copy back;
 *   - wasmos_sync_user_read after wasmos_proc_info_stats, because the kernel
 *     writes those structs into linear memory behind the guest's back.
 *
 * Two identity pitfalls are worth copying: wasmos_ipc_endpoint_owner returns a
 * context id, not a pid, which is why process lookup matches on
 * wasmos_proc_stats_t::context_id; and MENU_BAR layout reads a child's
 * preferred_h as its WIDTH.
 *
 * The window-list rebuild tears down and recreates the Windows subtree, so it
 * is skipped while that menu is open — rebuilding under an open popup would
 * destroy the popup windows and drop focus.
 *
 * Preconditions: the "gfx" and "font" services must be running; when either
 * ends, the window goes with it and workbench exits with WASMOS_PEER_GONE
 * for its supervisor to start it again. The "rtc" service is optional and
 * followed by name: without it the clock is not drawn, and a restarted rtc is
 * picked up when it registers. */
#include <stddef.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "wasmos/api.h"
#include "wasmos/app_asset.h"
#include "wasmos/app_verify.h"
#include "wasmos/gfx_ipc.h"
#include "wasmos/ipc.h"
#include "wasmos/libsys.h"
#include "wasmos/libui.h"
#include "wasmos/proc.h"
#include "wasmos/startup.h"
#include "wasmos/libui_svg.h"
#include "wasmos/wap_meta.h"
#include "wasmos_driver_abi.h"
#include "wasmos_wap_format.h"

#include "wasmos_cap_names.h"
#include "app_catalog.h"
#include "app_scan.h"
#include "appreg_client.h"
#include "desktop.h"
#include "icon_cache.h"
#include "pkg_probe.h"

#define MENU_REFRESH_TICKS 200
#define CLOCK_REFRESH_TICKS 50
#define MAX_APP_GROUPS 12
#define MAX_WINS_PER_APP 8
#define TITLE_MAX 48

static ui_context_t g_ctx;
/* The clock's provider, followed by name: the watch reports every binding of
 * "rtc", so a restarted rtc is picked up as soon as it registers. -1 between a
 * failed read and the next binding. The watch's loop has no select set of its
 * own: its endpoint is in the main loop's, which pumps it. */
static int32_t g_rtc_endpoint = -1;
static wasmos_sys_event_loop_t g_rtc_loop;
static wasmos_sys_svc_watch_set_t g_rtc_watches;
static wasmos_sys_svc_watch_t g_rtc_watch;

static void on_rtc_bound(void* user, wasmos_sys_svc_watch_t* watch, int32_t endpoint) {
    (void)user;
    (void)watch;
    g_rtc_endpoint = endpoint;
}

static void on_rtc_hangup(void* user, const wasmos_ipc_message_t* msg);

/* Starts following "rtc", with the watch's endpoint added to `sel`. Returns 0,
 * or -1 with the clock left blank. */
static int rtc_watch_start(int32_t proc_ep, int32_t sel) {
    int32_t ep = wasmos_ipc_create_endpoint();
    if (ep < 0) {
        return -1;
    }
    wasmos_sys_event_loop_init(&g_rtc_loop, ep, 0x4000);
    if (g_rtc_loop.select_id >= 0) {
        (void)wasmos_ipc_select_destroy(g_rtc_loop.select_id);
        g_rtc_loop.select_id = -1;
    }
    memset(&g_rtc_watch, 0, sizeof(g_rtc_watch));
    if (wasmos_ipc_select_add(sel, ep) != 0 ||
        wasmos_sys_event_register(&g_rtc_loop, WASMOS_IPC_HANGUP, on_rtc_hangup, NULL) != 0 ||
        wasmos_sys_svc_watch_set_init(&g_rtc_watches, &g_rtc_loop, proc_ep) != 0 ||
        wasmos_sys_svc_watch_start(&g_rtc_watches, &g_rtc_watch, "rtc", 0, on_rtc_bound, 0, 0) !=
            0) {
        return -1;
    }
    return 0;
}

/* ---- clock ---- */

static void pad2(char* out, int32_t v) {
    out[0] = (char)('0' + (v / 10) % 10);
    out[1] = (char)('0' + v % 10);
}

static void format_clock(int32_t year, int32_t month, int32_t day, int32_t hour, int32_t min,
                         int32_t sec, char* buf) {
    buf[0] = (char)('0' + (year / 1000) % 10);
    buf[1] = (char)('0' + (year / 100) % 10);
    buf[2] = (char)('0' + (year / 10) % 10);
    buf[3] = (char)('0' + year % 10);
    buf[4] = '-';
    pad2(buf + 5, month);
    buf[7] = '-';
    pad2(buf + 8, day);
    buf[10] = ' ';
    pad2(buf + 11, hour);
    buf[13] = ':';
    pad2(buf + 14, min);
    buf[16] = ':';
    pad2(buf + 17, sec);
    buf[19] = '\0';
}

/* The clock read in flight, if any: an intent on g_rtc_loop. */
static int32_t g_clock_request = 0;

static void on_clock_reply(void* user, const wasmos_ipc_message_t* reply) {
    (void)user;
    g_clock_request = 0;
    if (reply->type != RTC_IPC_READ_RESP) {
        /* That rtc refused: wait for the watch's next binding. */
        g_rtc_endpoint = -1;
        return;
    }
    const int32_t a0 = reply->arg0, a1 = reply->arg1;
    char buf[24];
    format_clock((a1 >> 8) & 0xFFFF,
                 a1 & 0xFF,
                 (a0 >> 24) & 0xFF,
                 (a0 >> 16) & 0xFF,
                 (a0 >> 8) & 0xFF,
                 a0 & 0xFF,
                 buf);
    ui_menu_bar_set_clock(&g_ctx, g_ctx.root_id, buf);
}

/* The rtc ended: its read will not be answered. */
static void on_rtc_hangup(void* user, const wasmos_ipc_message_t* msg) {
    (void)user;
    if (g_rtc_endpoint >= 0 && msg->arg0 == g_rtc_endpoint) {
        g_rtc_endpoint = -1;
        if (g_clock_request > 0) {
            wasmos_sys_intent_cancel(&g_rtc_loop, g_clock_request);
            g_clock_request = 0;
        }
    }
}

/* Ask the rtc for the time as an intent on g_rtc_loop; the answer redraws the
 * clock. One read at a time. */
static void update_clock(void) {
    if (g_rtc_endpoint < 0 || g_clock_request > 0)
        return;
    if (wasmos_sys_intent_send(&g_rtc_loop,
                               g_rtc_endpoint,
                               g_rtc_loop.receiver_endpoint,
                               RTC_IPC_READ_REQ,
                               0,
                               0,
                               0,
                               0,
                               on_clock_reply,
                               NULL,
                               &g_clock_request) != 0) {
        g_clock_request = 0;
    }
}

/* ---- app list globals ---- */

/* the "Windows" menu item: the running applications' windows */
static int32_t g_windows_mi_id = -1;

/* reusable transfer buffer for title fetch, owned here */
static int32_t g_title_fetch_logged = 0;
static int32_t g_title_buffer_id = -1;
static int32_t g_title_borrow_id = -1;
static uint8_t* g_title_ptr = NULL;

/* ---- callbacks ---- */

static void on_reboot(ui_context_t* ctx, int32_t id, void* user) {
    (void)ctx;
    (void)id;
    (void)user;
    (void)wasmos_system_reboot();
}

static void on_shutdown(ui_context_t* ctx, int32_t id, void* user) {
    (void)ctx;
    (void)id;
    (void)user;
    (void)wasmos_system_halt();
}

static void on_focus_reply(void* user, const wasmos_ipc_message_t* reply) {
    (void)user;
    (void)reply;
}

static void on_window_focus(ui_context_t* ctx, int32_t id, void* user) {
    (void)id;
    const int32_t wid = (int32_t)(intptr_t)user;
    (void)wasmos_sys_intent_send(ui_loop(ctx),
                                 ctx->gfx_endpoint,
                                 ctx->event_endpoint,
                                 GFX_IPC_FOCUS_WINDOW,
                                 wid,
                                 0,
                                 0,
                                 0,
                                 on_focus_reply,
                                 NULL,
                                 NULL);
}

/* ---- spaces ---- */

/* The bar's "Space <n>/<count>" menu: the active space, New space, Remove
 * this space (docs/architecture/20-graphics-framebuffer-and-compositor.md,
 * "Spaces"). The bar is an ALL_SPACES window, so the compositor tells it of
 * every change (GFX_EVENT_SPACES); GFX_IPC_SPACE_INFO fills it at start. */
static int32_t g_spaces_mi_id = 0;
static int32_t g_space_active = 0;
static int32_t g_space_count = 1;

static void spaces_show(ui_context_t* ctx, int32_t active, int32_t count) {
    if (count <= 0 || active < 0 || active >= count)
        return;
    g_space_active = active;
    g_space_count = count;
    char label[32];
    snprintf(label, sizeof(label), "Space %d/%d", (int)(active + 1), (int)count);
    ui_component_set_text(ctx, g_spaces_mi_id, label);
    ui_mark_dirty(ctx);
    printf("[workbench] space %d of %d\n", (int)(active + 1), (int)count);
}

static void on_spaces_event(ui_context_t* ctx, int32_t active, int32_t count, void* user) {
    (void)user;
    spaces_show(ctx, active, count);
}

static void on_space_info(void* user, const wasmos_ipc_message_t* reply) {
    (void)user;
    if (reply->type == GFX_IPC_RESP && reply->arg0 == WASMOS_ERR_NONE)
        spaces_show(&g_ctx, reply->arg1, reply->arg2);
}

/* Every space request answers the pair or a refusal, which is logged; the
 * change itself arrives as GFX_EVENT_SPACES. */
static void on_space_reply(void* user, const wasmos_ipc_message_t* reply) {
    const char* what = (const char*)user;
    if (reply->type != GFX_IPC_RESP || reply->arg0 != WASMOS_ERR_NONE)
        printf("[workbench] space %s refused: %d\n", what, (int)reply->arg0);
}

static void space_request(ui_context_t* ctx, int32_t opcode, int32_t arg0,
                          void (*on_reply)(void* user, const wasmos_ipc_message_t* reply),
                          const char* what) {
    if (wasmos_sys_intent_send(ui_loop(ctx),
                               ctx->gfx_endpoint,
                               ctx->event_endpoint,
                               opcode,
                               arg0,
                               0,
                               0,
                               0,
                               on_reply,
                               (void*)what,
                               NULL) != 0)
        printf("[workbench] space %s not sent\n", what);
}

/* A new space is gone to at once: it is what the user asked for. */
static void on_space_created(void* user, const wasmos_ipc_message_t* reply) {
    if (reply->type != GFX_IPC_RESP || reply->arg0 != WASMOS_ERR_NONE) {
        on_space_reply(user, reply);
        return;
    }
    space_request(&g_ctx, GFX_IPC_SPACE_SWITCH, reply->arg1, on_space_reply, "switch");
}

static void on_space_new(ui_context_t* ctx, int32_t id, void* user) {
    (void)id;
    (void)user;
    space_request(ctx, GFX_IPC_SPACE_CREATE, 0, on_space_created, "create");
}

static void on_space_remove(ui_context_t* ctx, int32_t id, void* user) {
    (void)id;
    (void)user;
    space_request(ctx, GFX_IPC_SPACE_REMOVE, g_space_active, on_space_reply, "remove");
}

/* ---- helpers ---- */

static void int_to_str(int32_t v, char* buf, int32_t cap) {
    if (cap <= 1)
        return;
    if (v <= 0) {
        buf[0] = '0';
        buf[1] = '\0';
        return;
    }
    char tmp[16];
    int32_t n = 0;
    while (v > 0 && n < 15) {
        tmp[n++] = (char)('0' + (v % 10));
        v /= 10;
    }
    int32_t out = 0;
    for (int32_t i = n - 1; i >= 0 && out < cap - 1; --i)
        buf[out++] = tmp[i];
    buf[out] = '\0';
}

/* The compositor writes the title into a transfer buffer THIS app owns and has
 * borrowed WRITE to it, so the request carries both ids: arg1 names the buffer
 * (what xfer_buffer_* keys on) and arg2 the borrow (what the borrowed mapping
 * keys on). The compositor cannot derive either -- xfer_buffer_borrow hands the
 * borrow_id to the owner. One title request is in flight at a time, since all
 * of them name that one buffer.
 *
 * No refresh before the read. The mapping IS the buffer's frames under both
 * runtimes (tests/test_xfer_map_alias.py), so the bytes the compositor wrote are
 * already here. Copies the title of a GET_WINDOW_TITLE answer into `out`;
 * returns its length, 0 for none. */
static int32_t title_from_reply(const wasmos_ipc_message_t* reply, char* out, int32_t cap) {
    const int32_t tlen = reply->arg1;
    out[0] = '\0';
    if (reply->type != GFX_IPC_RESP || reply->arg0 != WASMOS_ERR_NONE || tlen <= 0 || !g_title_ptr)
        return 0;
    /* One line per boot, the first time a title actually round-trips. The
     * failure this catches is silent: GFX_IPC_GET_WINDOW_TITLE replies
     * WASMOS_ERR_NONE with a length when the buffer or borrow id is rejected,
     * so a broken exchange renders an empty menu on a healthy-looking desktop.
     * tests/test_workbench_title.py asserts it. */
    if (!g_title_fetch_logged) {
        g_title_fetch_logged = 1;
        printf("[test] workbench title bytes=%d first=%c\n", (int)tlen, (char)g_title_ptr[0]);
    }
    for (int32_t k = 0; k < tlen && k < cap - 1; ++k)
        out[k] = (char)g_title_ptr[k];
    out[tlen < cap - 1 ? tlen : cap - 1] = '\0';
    return tlen;
}

/* wasmos_ipc_endpoint_owner() returns a context_id, NOT a PID.
 * wasmos_proc_info_stats() returns a stats struct that contains context_id,
 * which is what makes the match correct. */
static int32_t context_to_name(int32_t context_id, char* out, int32_t cap, uint32_t* out_pid) {
    const int32_t total = wasmos_proc_count();
    for (int32_t i = 0; i < total; ++i) {
        char namebuf[64] = {0};
        uint32_t parent_pid = 0;
        wasmos_proc_stats_t stats;
        memset(&stats, 0, sizeof(stats));
        const int32_t rc = wasmos_proc_info_stats(i,
                                                  addr_cast(int32_t, namebuf),
                                                  (int32_t)sizeof(namebuf),
                                                  addr_cast(int32_t, &parent_pid),
                                                  addr_cast(int32_t, &stats));
        if (rc < 0)
            continue;
        /* Kernel writes into WASM linear memory via mm_user_write; sync
         * is required for the data to be visible on the WASM side. */
        if (wasmos_sync_user_read(addr_cast(int32_t, namebuf), (int32_t)sizeof(namebuf)) != 0 ||
            wasmos_sync_user_read(addr_cast(int32_t, &parent_pid), (int32_t)sizeof(parent_pid)) !=
                0 ||
            wasmos_sync_user_read(addr_cast(int32_t, &stats), (int32_t)sizeof(stats)) != 0) {
            continue;
        }
        if ((int32_t)stats.context_id == context_id) {
            int32_t n = 0;
            *out_pid = (uint32_t)rc;
            while (namebuf[n] && n < cap - 1) {
                out[n] = namebuf[n];
                n++;
            }
            out[n] = '\0';
            return n;
        }
    }
    return 0;
}

/* ---- app list refresh ---- */

/* Large scratch buffers for refresh_app_list — kept static to avoid stack overflow
 * (default WASM stack is 4 KB; these arrays total ~6 KB). */
/* What a running app's package says it is (PROC_IPC_APP_ASSET, #529): its
 * manifest's display_name and its icon, asked for once per process and kept
 * while it has windows. */
typedef enum {
    APP_IDENT_WANTED = 0, /* not asked yet */
    APP_IDENT_ASKING,     /* its manifest or icon is being fetched */
    APP_IDENT_KNOWN,      /* name (and icon, when it has one) set */
    APP_IDENT_NONE,       /* no manifest, or one without a display_name */
} app_ident_state_t;

typedef struct {
    uint32_t pid;
    app_ident_state_t state;
    char name[32];
    uint32_t icon; /* UI_ICON_NONE without one */
} app_ident_t;

static const app_ident_t* app_ident_find(uint32_t pid);
static void app_ident_want(uint32_t pid);
static void app_ident_keep_only(const uint32_t* pids, int32_t count);

typedef struct {
    int32_t ctx_id;
    uint32_t pid; /* the owning process, 0 when none was found */
    char name[32];
    int32_t win_ids[MAX_WINS_PER_APP];
    char win_titles[MAX_WINS_PER_APP][TITLE_MAX];
    int32_t count;
} AppGroup;

static AppGroup g_groups[MAX_APP_GROUPS];
static int32_t g_group_ctx_ids[MAX_APP_GROUPS];
static int32_t g_group_wids[MAX_APP_GROUPS][MAX_WINS_PER_APP];
static int32_t g_group_counts[MAX_APP_GROUPS];

/* The app-list refresh is a step machine on the bar's loop: one
 * GFX_IPC_LIST_WINDOWS per window index, each the continuation of the previous
 * answer, then one GFX_IPC_GET_WINDOW_TITLE per window, then the rebuild. */
static int32_t g_refresh_busy = 0;
static int32_t g_refresh_index = 0;
static int32_t g_refresh_groups = 0;
static int32_t g_refresh_group = 0;
static int32_t g_refresh_window = 0;

static void refresh_list_next(void);
static void refresh_title_next(void);
static void refresh_build(void);

static void on_list_reply(void* user, const wasmos_ipc_message_t* reply) {
    (void)user;
    const int32_t wid = reply->arg1;
    const int32_t owner_ep = reply->arg2;
    if (reply->type != GFX_IPC_RESP || reply->arg0 != WASMOS_ERR_NONE || wid == 0) {
        g_refresh_group = 0;
        g_refresh_window = 0;
        refresh_title_next();
        return;
    }
    const int32_t ctx_id = wasmos_ipc_endpoint_owner(owner_ep);
    int32_t gi = -1;
    for (int32_t g = 0; g < g_refresh_groups; ++g)
        if (g_group_ctx_ids[g] == ctx_id) {
            gi = g;
            break;
        }
    if (gi < 0 && g_refresh_groups < MAX_APP_GROUPS) {
        gi = g_refresh_groups++;
        g_group_ctx_ids[gi] = ctx_id;
        g_group_counts[gi] = 0;
    }
    if (gi >= 0 && g_group_counts[gi] < MAX_WINS_PER_APP)
        g_group_wids[gi][g_group_counts[gi]++] = wid;
    g_refresh_index++;
    refresh_list_next();
}

/* Ask for the window at g_refresh_index, or move on to the titles after 32. */
static void refresh_list_next(void) {
    if (g_refresh_index >= 32 || wasmos_sys_intent_send(ui_loop(&g_ctx),
                                                        g_ctx.gfx_endpoint,
                                                        g_ctx.event_endpoint,
                                                        GFX_IPC_LIST_WINDOWS,
                                                        g_refresh_index,
                                                        0,
                                                        0,
                                                        0,
                                                        on_list_reply,
                                                        NULL,
                                                        NULL) != 0) {
        g_refresh_group = 0;
        g_refresh_window = 0;
        refresh_title_next();
    }
}

static void on_title_reply(void* user, const wasmos_ipc_message_t* reply) {
    (void)user;
    AppGroup* ag = &g_groups[g_refresh_group];
    (void)title_from_reply(reply, ag->win_titles[g_refresh_window], TITLE_MAX);
    g_refresh_window++;
    refresh_title_next();
}

/* Ask for the next window's title, or build the menu once every title is in. */
static void refresh_title_next(void) {
    while (g_refresh_group < g_refresh_groups) {
        AppGroup* ag = &g_groups[g_refresh_group];
        if (g_refresh_window == 0) {
            ag->ctx_id = g_group_ctx_ids[g_refresh_group];
            ag->count = g_group_counts[g_refresh_group];
        }
        if (g_refresh_window < ag->count) {
            const int32_t w = g_refresh_window;
            ag->win_ids[w] = g_group_wids[g_refresh_group][w];
            ag->win_titles[w][0] = '\0';
            if (!g_title_ptr || g_title_buffer_id <= 0 || g_title_borrow_id <= 0 ||
                wasmos_sys_intent_send(ui_loop(&g_ctx),
                                       g_ctx.gfx_endpoint,
                                       g_ctx.event_endpoint,
                                       GFX_IPC_GET_WINDOW_TITLE,
                                       ag->win_ids[w],
                                       g_title_buffer_id,
                                       g_title_borrow_id,
                                       TITLE_MAX - 1,
                                       on_title_reply,
                                       NULL,
                                       NULL) != 0) {
                g_refresh_window++;
                continue;
            }
            return;
        }
        g_refresh_group++;
        g_refresh_window = 0;
    }
    refresh_build();
}

/* Start a refresh unless one is under way. */
static void refresh_app_list(void) {
    if (g_refresh_busy)
        return;
    g_refresh_busy = 1;
    g_refresh_index = 0;
    g_refresh_groups = 0;
    for (int32_t i = 0; i < MAX_APP_GROUPS; ++i)
        g_group_ctx_ids[i] = g_group_counts[i] = 0;
    refresh_list_next();
}

static void refresh_build(void) {
    const int32_t ngroups = g_refresh_groups;
    g_refresh_busy = 0;
    /* Don't tear down the component tree while the Windows popup is open —
     * ui_component_remove_children destroys sub-popups and clears focus. */
    const ui_component_t* mi = ui_component_by_id(&g_ctx, g_windows_mi_id);
    if (mi) {
        const ui_menu_item_data_t* md = (const ui_menu_item_data_t*)mi->component_data;
        if (md && md->dropdown_open)
            return;
    }

    /* Name the groups: the display name the owning process's package gives,
     * else the process's name, else the first window's title. */
    uint32_t pids[MAX_APP_GROUPS];
    for (int32_t i = 0; i < ngroups; ++i) {
        AppGroup* ag = &g_groups[i];
        ag->name[0] = '\0';
        ag->pid = 0;
        if (context_to_name(ag->ctx_id, ag->name, 32, &ag->pid)) {
            const app_ident_t* id = app_ident_find(ag->pid);
            if (!id)
                app_ident_want(ag->pid);
            else if (id->state == APP_IDENT_KNOWN)
                str_copy(ag->name, sizeof(ag->name), id->name);
        } else {
            if (ag->win_titles[0][0]) {
                for (int32_t k = 0; k < 31 && ag->win_titles[0][k]; ++k)
                    ag->name[k] = ag->win_titles[0][k];
            } else {
                ag->name[0] = 'A';
                ag->name[1] = 'p';
                ag->name[2] = 'p';
                ag->name[3] = ' ';
                int_to_str(ag->ctx_id, ag->name + 4, 27);
            }
        }
    }

    for (int32_t i = 0; i < ngroups; ++i)
        pids[i] = g_groups[i].pid;
    app_ident_keep_only(pids, ngroups);

    /* Rebuild the Windows menu item tree from scratch */
    ui_component_remove_children(&g_ctx, g_windows_mi_id);

    for (int32_t i = 0; i < ngroups; ++i) {
        AppGroup* ag = &g_groups[i];
        if (ag->count <= 0)
            continue;

        if (ag->count == 1) {
            /* Single window: leaf item that focuses the window directly */
            const int32_t app_item_id = ui_menu_item_add_item(&g_ctx, g_windows_mi_id, ag->name);
            const app_ident_t* ident = app_ident_find(ag->pid);
            if (ident && ident->state == APP_IDENT_KNOWN && ident->icon != UI_ICON_NONE)
                ui_menu_item_set_icon(&g_ctx, app_item_id, ident->icon);
            ui_component_t* app_mi = ui_component_by_id(&g_ctx, app_item_id);
            if (app_mi) {
                app_mi->clickable = 1;
                app_mi->on_click = on_window_focus;
                app_mi->on_click_user = (void*)(intptr_t)ag->win_ids[0];
            }
        } else {
            /* Multiple windows: app group item with per-window children */
            const int32_t app_item_id = ui_menu_item_add_item(&g_ctx, g_windows_mi_id, ag->name);
            const app_ident_t* ident = app_ident_find(ag->pid);
            if (ident && ident->state == APP_IDENT_KNOWN && ident->icon != UI_ICON_NONE)
                ui_menu_item_set_icon(&g_ctx, app_item_id, ident->icon);
            for (int32_t w = 0; w < ag->count; ++w) {
                const char* title = ag->win_titles[w][0] ? ag->win_titles[w] : "window";
                const int32_t win_item_id = ui_menu_item_add_item(&g_ctx, app_item_id, title);
                ui_component_t* win_mi = ui_component_by_id(&g_ctx, win_item_id);
                if (win_mi) {
                    win_mi->clickable = 1;
                    win_mi->on_click = on_window_focus;
                    win_mi->on_click_user = (void*)(intptr_t)ag->win_ids[w];
                }
            }
        }
    }

    ui_mark_dirty(&g_ctx);
}

/* ---- installed applications ---- */

#ifndef WASMOS_EXAMPLES_VOLUME
#error "WASMOS_EXAMPLES_VOLUME is a -D of the workbench build (src/services/workbench/BUILD.py)"
#endif

/* The search path when APP_PATH is not set (docs/architecture/24-environment-
 * scopes-and-inheritance.md: sysinit.rc exports it into the kenv store), the
 * app registry's APPREG_DEFAULT_PATH: /examples/apps only in a configuration
 * that builds the examples volume.
 * TODO(#1260): APP_PATH from the default environment replaces this constant. */
#if WASMOS_EXAMPLES_VOLUME
#define DEFAULT_APP_PATH "/wasmos/apps:/examples/apps:/wasmos/system/utils"
#else
#define DEFAULT_APP_PATH "/wasmos/apps:/wasmos/system/utils"
#endif
/* A scan whose request goes unanswered this long (scheduler ticks) is given
 * up: the filesystem stopped answering. A start the process manager has not
 * answered for this long no longer holds a scan back either (scan_may_start):
 * its answer may never come, and the count of starts out cannot drop then. */
#define SCAN_STALL_TICKS 3000
/* The longest entry name LAUNCH takes, NUL included; LIST leaves out longer. */
#define WORKBENCH_NAME_MAX 128
/* The longest package path a LAUNCH by path takes, NUL included. */
#define WORKBENCH_PATH_MAX (SPAWN_WATCH_PATH_MAX + 1)
/* How long after a failed first scan, or a scan that could not start, the
 * next one starts (scheduler ticks). */
#define SCAN_RETRY_TICKS 1000

static int32_t g_proc_endpoint = -1;

/* ---- running apps' names and icons (PROC_IPC_APP_ASSET) ---- */

static app_ident_t* g_idents = NULL;
static int32_t g_ident_count = 0;
static int32_t g_ident_cap = 0;
/* The fetch in flight: whose, its request, and whether the icon (named
 * g_ident_icon_name) is what it asks for. One at a time. */
static uint32_t g_ident_pid = 0;
static wasmos_app_asset_t g_ident_req = {-1, 0, 0, 0};
static int32_t g_ident_icon_stage = 0;
static char g_ident_icon_name[WASMOS_APP_ASSET_NAME_MAX + 1];
/* The process icons registered with the menu bar's window, which never
 * unregisters one: a process of the same app finds its icon by its bytes. */
typedef struct {
    uint32_t size;
    uint32_t hash;
    uint32_t icon;
} app_ident_icon_t;
static app_ident_icon_t* g_ident_icons = NULL;
static int32_t g_ident_icon_count = 0;
static int32_t g_ident_icon_cap = 0;
/* Room asked for an icon first; a larger one is asked for again with room. */
#define APP_IDENT_ICON_ROOM 16384u

static void app_ident_fetch_next(void);

static app_ident_t* app_ident_slot(uint32_t pid) {
    for (int32_t i = 0; i < g_ident_count; ++i)
        if (g_idents[i].pid == pid)
            return &g_idents[i];
    return NULL;
}

static const app_ident_t* app_ident_find(uint32_t pid) {
    return pid ? app_ident_slot(pid) : NULL;
}

/* Ask for `pid`'s name and icon, once. */
static void app_ident_want(uint32_t pid) {
    if (pid == 0 || app_ident_slot(pid))
        return;
    if (g_ident_count == g_ident_cap) {
        const int32_t cap = g_ident_cap ? g_ident_cap * 2 : 8;
        app_ident_t* grown = (app_ident_t*)realloc(g_idents, (size_t)cap * sizeof(*grown));
        if (!grown)
            return;
        g_idents = grown;
        g_ident_cap = cap;
    }
    app_ident_t* id = &g_idents[g_ident_count++];
    memset(id, 0, sizeof(*id));
    id->pid = pid;
    id->state = APP_IDENT_WANTED;
    id->icon = UI_ICON_NONE;
    app_ident_fetch_next();
}

/* Forget the processes that no longer have windows (`pids`), except the one
 * being fetched, whose answer is still to come. */
static void app_ident_keep_only(const uint32_t* pids, int32_t count) {
    int32_t kept = 0;
    for (int32_t i = 0; i < g_ident_count; ++i) {
        int keep = g_idents[i].state == APP_IDENT_ASKING;
        for (int32_t k = 0; !keep && k < count; ++k)
            keep = pids[k] == g_idents[i].pid;
        if (keep)
            g_idents[kept++] = g_idents[i];
    }
    g_ident_count = kept;
}

/* The icon for `bytes`, registered with the menu bar's window the first time. */
static uint32_t app_ident_icon(uint32_t format, const uint8_t* bytes, uint32_t size) {
    uint32_t hash = 2166136261u;
    uint32_t icon = UI_ICON_NONE;
    for (uint32_t i = 0; i < size; ++i)
        hash = (hash ^ bytes[i]) * 16777619u;
    for (int32_t i = 0; i < g_ident_icon_count; ++i)
        if (g_ident_icons[i].size == size && g_ident_icons[i].hash == hash)
            return g_ident_icons[i].icon;
    if (ui_icon_register_asset(&g_ctx, format, bytes, size, 0, &icon) != WASMOS_ERR_NONE)
        return UI_ICON_NONE;
    if (g_ident_icon_count == g_ident_icon_cap) {
        const int32_t cap = g_ident_icon_cap ? g_ident_icon_cap * 2 : 8;
        app_ident_icon_t* grown =
            (app_ident_icon_t*)realloc(g_ident_icons, (size_t)cap * sizeof(*grown));
        if (!grown)
            return icon;
        g_ident_icons = grown;
        g_ident_icon_cap = cap;
    }
    g_ident_icons[g_ident_icon_count].size = size;
    g_ident_icons[g_ident_icon_count].hash = hash;
    g_ident_icons[g_ident_icon_count].icon = icon;
    g_ident_icon_count++;
    return icon;
}

/* The fetch for g_ident_pid is over: record what it found, show it, and fetch
 * the next. */
static void app_ident_done(app_ident_state_t state) {
    app_ident_t* id = app_ident_slot(g_ident_pid);
    wasmos_app_asset_release(&g_ident_req);
    g_ident_icon_stage = 0;
    if (id) {
        id->state = state;
        if (state == APP_IDENT_KNOWN)
            printf("[workbench] app %u: %s%s\n",
                   (unsigned)id->pid,
                   id->name,
                   id->icon != UI_ICON_NONE ? " (icon)" : "");
    }
    g_ident_pid = 0;
    if (state == APP_IDENT_KNOWN)
        refresh_app_list();
    app_ident_fetch_next();
}

static void app_ident_on_asset(void* user, const wasmos_ipc_message_t* reply);

/* Ask for asset `name` of g_ident_pid with `room` bytes; 0, or -1 when it
 * cannot be asked. */
static int app_ident_ask(const char* name, uint32_t room) {
    int32_t a0, a1, a2;
    if (wasmos_app_asset_prepare(&g_ident_req, g_proc_endpoint, g_ident_pid, name, room) !=
        WASMOS_ERR_NONE)
        return -1;
    wasmos_app_asset_args(&g_ident_req, &a0, &a1, &a2);
    if (wasmos_sys_intent_send(ui_loop(&g_ctx),
                               g_proc_endpoint,
                               g_ctx.event_endpoint,
                               PROC_IPC_APP_ASSET,
                               a0,
                               a1,
                               a2,
                               0,
                               app_ident_on_asset,
                               NULL,
                               NULL) != 0) {
        wasmos_app_asset_release(&g_ident_req);
        return -1;
    }
    return 0;
}

/* The manifest of g_ident_pid arrived: its display_name names the process's
 * windows, and the icon it names is fetched next. */
static void app_ident_take_manifest(app_ident_t* id, const uint8_t* bytes, uint32_t size) {
    wasmos_cbor_item_t root, item;
    const char* text = NULL;
    uint32_t len = 0;
    if (wasmos_cbor_validate(bytes, size, &root) != WASMOS_ERR_NONE ||
        wasmos_cbor_map_get(&root, "display_name", &item) != WASMOS_ERR_NONE ||
        wasmos_cbor_text(&item, &text, &len) != WASMOS_ERR_NONE || len == 0) {
        app_ident_done(APP_IDENT_NONE);
        return;
    }
    uint32_t n = 0;
    for (; n < len && n < sizeof(id->name) - 1u; ++n)
        id->name[n] = ((unsigned char)text[n] < 0x20u || text[n] == 0x7f) ? ' ' : text[n];
    id->name[n] = '\0';
    if (wasmos_cbor_map_get(&root, "icon", &item) == WASMOS_ERR_NONE &&
        wasmos_cbor_text(&item, &text, &len) == WASMOS_ERR_NONE && len > 0 &&
        len <= WASMOS_APP_ASSET_NAME_MAX) {
        memcpy(g_ident_icon_name, text, len);
        g_ident_icon_name[len] = '\0';
        wasmos_app_asset_release(&g_ident_req);
        g_ident_icon_stage = 1;
        if (app_ident_ask(g_ident_icon_name, APP_IDENT_ICON_ROOM) == 0)
            return;
    }
    app_ident_done(APP_IDENT_KNOWN);
}

static void app_ident_on_asset(void* user, const wasmos_ipc_message_t* reply) {
    uint32_t format = 0;
    uint32_t size = 0;
    (void)user;
    app_ident_t* id = app_ident_slot(g_ident_pid);
    uint8_t* bytes = (uint8_t*)malloc(g_ident_req.data_cap ? g_ident_req.data_cap : 1u);
    const int32_t rc = bytes ? wasmos_app_asset_result(&g_ident_req, reply, &format, &size, bytes)
                             : WASMOS_ERR_PROC_PM_CALLER_FSBUF;
    if (!id) {
        free(bytes);
        app_ident_done(APP_IDENT_NONE);
        return;
    }
    if (!g_ident_icon_stage) {
        if (rc == WASMOS_ERR_NONE && format == WASMOS_APP_ASSET_FORMAT_CBOR)
            app_ident_take_manifest(id, bytes, size);
        else
            app_ident_done(APP_IDENT_NONE);
        free(bytes);
        return;
    }
    /* The icon: asked for again with room once when it is larger. */
    if (rc == WASMOS_ERR_PROC_PM_ASSET_TOO_LARGE && size > g_ident_req.data_cap &&
        size <= WASMOS_APP_MAX_ASSET_BYTES) {
        free(bytes);
        wasmos_app_asset_release(&g_ident_req);
        if (app_ident_ask(g_ident_icon_name, size) != 0)
            app_ident_done(APP_IDENT_KNOWN);
        return;
    }
    if (rc == WASMOS_ERR_NONE)
        id->icon = app_ident_icon(format, bytes, size);
    free(bytes);
    app_ident_done(APP_IDENT_KNOWN);
}

/* Start fetching the next process waiting to be asked about, unless a fetch is
 * in flight. One that cannot be asked about keeps its process name. */
static void app_ident_fetch_next(void) {
    while (g_ident_pid == 0 && g_proc_endpoint > 0) {
        app_ident_t* next = NULL;
        for (int32_t i = 0; i < g_ident_count && !next; ++i)
            if (g_idents[i].state == APP_IDENT_WANTED)
                next = &g_idents[i];
        if (!next)
            return;
        next->state = APP_IDENT_ASKING;
        g_ident_pid = next->pid;
        g_ident_icon_stage = 0;
        if (app_ident_ask(WASMOS_APP_MANIFEST_ASSET, WASMOS_APP_MANIFEST_MAX) == 0)
            return;
        next->state = APP_IDENT_NONE;
        g_ident_pid = 0;
    }
}
static int32_t g_applications_mi_id = -1;
static app_scan_t* g_scan = NULL;
/* The catalog the Applications menu shows, and a newer one that waits for the
 * menu to close: rebuilding under an open popup would destroy it. */
static app_catalog_t g_catalog;
static app_catalog_t g_pending;
static int32_t g_pending_ready = 0;
static int32_t g_applications_was_open = 0;
static int32_t g_scan_started_at = 0; /* scheduler tick the latest scan started at */
/* A scan of the search path was asked for and has not started yet. */
static int g_apps_rescan = 0;
/* Starts sent to the process manager and not answered yet, and the tick the
 * latest was sent at. */
static int32_t g_launches_out = 0;
static int32_t g_launch_sent_at = 0;
/* The tick a scan last could not start at (app_scan_start refused it), 0 for
 * none: the next attempt waits SCAN_RETRY_TICKS. */
static int32_t g_scan_refused_at = 0;
/* The first scan has finished: before it the catalog says nothing yet. */
static int32_t g_catalog_known = 0;
/* The catalog is the app registry's (appreg_client.c): set by its first
 * listing, after which the search path is not scanned here any more. */
static int g_registry_listing = 0;
/* The svc watch set of the service loop, which follows the registry. */
static wasmos_sys_svc_watch_set_t g_svc_watches;

/* The menu's vector icons, registered with the bar's window. */
static icon_cache_t g_icons;

/* ---- launching ---- */

/* A launch, from a menu click (requester -1: the user's own action) or from a
 * WORKBENCH_IPC_LAUNCH_REQ (requester: the endpoint that asked). It copies what
 * it needs, since the catalog may be replaced meanwhile.
 *
 * The decision (#557, docs/architecture/20-graphics-framebuffer-and-
 * compositor.md, "Workbench"): the workbench holds the shell's capabilities,
 * so starting a package for another process would lend that process its
 * authority. A package starts at once when the user asked from the menu, when
 * it declares nothing beyond what any app gets (ipc.basic, dma.buffer), or
 * when the requester holds spawn.grant or every kind it declares -- it could
 * have started the package itself. Otherwise the user is asked in a
 * system-modal window first, and only Start there starts it. Every start is a
 * watched spawn bounded by the capabilities that were read and shown
 * (SPAWN_WATCH_FLAG_CAP_LIMIT), so a package swapped in afterwards cannot
 * start with more.
 *
 * The trust the registry lists is advisory: it may come from the build's app
 * catalog, unread since the build. A launch of a package shown as verified
 * (SYSTEM or PUBLISHER) carries SPAWN_WATCH_FLAG_VERIFIED, and the process
 * manager refuses it with PROC_SPAWN.NOT_VERIFIED when the package no longer
 * verifies so (docs/architecture/09-process-and-ipc.md, "Watched Spawn").
 * The workbench then asks the registry about the package afresh
 * (APPREG_IPC_DESCRIBE_REQ) and puts the question to the user with what it
 * says now, whoever asked for the launch; Start sends it again, carrying the
 * flag only if the fresh trust is verified. A second refusal ends the launch.
 *
 * A process starts in its starter's working directory, which a scan moves
 * (app_scan.c), so a start asked for while a scan runs waits for it to end
 * and leave the root behind. */
typedef struct launch {
    struct launch* next; /* queued behind a scan or a prompt */
    int32_t buffer;      /* the spawn descriptor, while the spawn is out */
    char* path;
    char* args; /* a spawn argument list, args_len bytes */
    uint32_t args_len;
    char name[64];
    uint32_t cap_mask; /* 1 << WASMOS_CAP_*, meaningful iff caps_known */
    int caps_known;
    uint8_t trust;       /* APP_TRUST_* as the app registry lists it, iff trust_known */
    uint8_t trust_flags; /* WASMOS_APPREG_ENTRY_*, iff trust_known */
    int trust_known;
    int reasked;       /* refused as no longer verified: the trust above is the registry's anew */
    int32_t requester; /* the endpoint that asked, -1 for the user's click */
    int32_t requester_context; /* its owner when asked, 0 for the user's click */
    char requester_name[48];
    void (*answer)(void* user, int32_t pid_or_status);
    void* user;
} launch_t;

/* The spawn descriptor's layout in its buffer: the descriptor, then the path,
 * then the argument list. */
#define SPAWN_PATH_OFF ((uint32_t)sizeof(wasmos_spawn_watch_desc_t))

static launch_t* g_launch_queue = NULL; /* waiting for a scan to end */
static launch_t* g_prompt_queue = NULL; /* waiting for the user, first shown */
/* Refused as no longer verified, waiting for the registry's one describe slot
 * (appreg_client_describe answers WASMOS_AGAIN while the desktop holds it). */
static launch_t* g_redescribe_queue = NULL;
static ui_app_t g_app;
static ui_context_t g_confirm; /* the prompt's window, while one is shown */
static int g_confirm_open;
/* The answer given in the prompt, handled by the main loop once the prompt's
 * own dispatch has returned: 1 Start, 2 Cancel. */
static int g_confirm_answer;
/* Input answers the prompt only once it has been on screen this long, and a key
 * only when no key was pressed in the QUIET time before it: a key or click
 * meant for something else -- one held down and repeating, or typed in a hurry
 * -- cannot answer it; a deliberate press does. (A window hears no key
 * releases, so a press is all there is to judge.) */
#define PROMPT_ARM_MS 600
#define PROMPT_QUIET_MS 300
#define PROMPT_ARM_TICKS ((PROMPT_ARM_MS * WASMOS_SCHED_TICK_HZ + 999) / 1000)
#define PROMPT_QUIET_TICKS ((PROMPT_QUIET_MS * WASMOS_SCHED_TICK_HZ + 999) / 1000)
static int32_t g_confirm_shown_at;    /* scheduler tick of the first frame, 0 before */
static int32_t g_confirm_last_key;    /* tick of the last key press it heard, 0 for none */
static int g_confirm_armed_said;      /* "question armed" printed for this prompt */
static int32_t g_confirm_fail_status; /* why the prompt could not open (answer 3) */
/* A requester whose launch was just declined cannot ask again at once, so a
 * program cannot keep the screen behind question after question. */
#define DECLINE_COOLDOWN_TICKS (5 * WASMOS_SCHED_TICK_HZ)
static int32_t g_declined_context;
static int32_t g_declined_at;
static int32_t g_svc_endpoint = -1;
static wasmos_sys_event_loop_t g_svc_loop;

static void launch_free(launch_t* l) {
    free(l->path);
    free(l->args);
    free(l);
}

static void launch_end(launch_t* l, int32_t result) {
    printf("[workbench] launch %s: %d\n", l->name, (int)result);
    if (l->answer)
        l->answer(l->user, result);
    launch_free(l);
}

/* Logs why `l`'s spawn was refused: the cause chain the process manager wrote
 * into the descriptor (wasmos_spawn_watch_desc_t.error_chain), or `code` alone
 * when it wrote none. Reads `l->buffer`, so it runs before the release. */
static void launch_log_cause(const launch_t* l, int32_t code) {
    wasmos_error_t err;
    char chain[256];
    wasmos_error_init(&err);
    if (wasmos_xfer_buffer_read(l->buffer,
                                &err.flags,
                                (int32_t)sizeof(err.flags),
                                (int32_t)offsetof(wasmos_spawn_watch_desc_t, error_flags)) != 0 ||
        wasmos_xfer_buffer_read(l->buffer,
                                err.chain,
                                (int32_t)sizeof(err.chain),
                                (int32_t)offsetof(wasmos_spawn_watch_desc_t, error_chain)) != 0 ||
        err.chain[0].domain == 0) {
        wasmos_error_set(&err, WASMOS_ERR_DOMAIN_OF(code), WASMOS_ERR_CODE_OF(code), 0u);
    }
    (void)wasmos_error_names_chain(&err, chain, sizeof(chain));
    printf("[workbench] launch %s refused: %s\n", l->name, chain);
}

static void launch_redescribe(launch_t* l);
static void launch_redescribe_queued(void);

static void on_launch_reply(void* user, const wasmos_ipc_message_t* msg) {
    launch_t* l = (launch_t*)user;
    if (msg->type == PROC_IPC_ERROR && msg->arg1 < 0)
        launch_log_cause(l, msg->arg1);
    (void)wasmos_xfer_buffer_release(l->buffer);
    if (g_launches_out > 0)
        g_launches_out--;
    const int32_t result = msg->type == PROC_IPC_RESP && msg->arg0 > 0 ? msg->arg0
                           : msg->type == PROC_IPC_ERROR && msg->arg1 < 0
                               ? msg->arg1
                               : WASMOS_ERR_PROC_SPAWN_SPAWN_FAILED;
    if (result == WASMOS_ERR_PROC_SPAWN_NOT_VERIFIED && !l->reasked) {
        launch_redescribe(l);
        return;
    }
    launch_end(l, result);
}

/* Whether the trust `l` carries is one the user was shown as verified. */
static int launch_shown_verified(const launch_t* l) {
    return l->trust_known && (l->trust == APP_TRUST_SYSTEM || l->trust == APP_TRUST_PUBLISHER);
}

/* Send `l`'s watched spawn from the service endpoint, which is also where the
 * child's lifecycle events go (and are dropped: nobody waits for an app the
 * workbench started; the process manager reaps it). WASMOS_ERR_NONE when it is
 * on its way (on_launch_reply then owns `l`), else the code it failed with. */
static int32_t launch_send(launch_t* l) {
    const uint32_t path_len = (uint32_t)strlen(l->path);
    if (g_svc_endpoint < 0)
        return WASMOS_ERR_WORKBENCH_NOT_READY;
    if (path_len == 0 || path_len > SPAWN_WATCH_PATH_MAX || l->args_len > SPAWN_WATCH_ARGS_MAX)
        return WASMOS_ERR_FS_PATH_TOO_LONG;
    wasmos_spawn_watch_desc_t desc;
    memset(&desc, 0, sizeof(desc));
    desc.version = SPAWN_WATCH_DESC_VERSION;
    desc.notify_endpoint = (uint32_t)g_svc_endpoint;
    desc.path_off = SPAWN_PATH_OFF;
    desc.path_len = path_len;
    desc.args_off = SPAWN_PATH_OFF + path_len;
    desc.args_len = l->args_len;
    if (l->caps_known) {
        desc.flags = SPAWN_WATCH_FLAG_CAP_LIMIT;
        desc.cap_limit = l->cap_mask;
    }
    if (launch_shown_verified(l))
        desc.flags |= SPAWN_WATCH_FLAG_VERIFIED;
    const uint32_t total = SPAWN_PATH_OFF + path_len + l->args_len;
    l->buffer = wasmos_xfer_buffer_acquire((int32_t)total);
    if (l->buffer < 0)
        return l->buffer;
    int32_t rc = wasmos_xfer_buffer_write(l->buffer, &desc, (int32_t)sizeof(desc), 0);
    if (rc == 0)
        rc = wasmos_xfer_buffer_write(
            l->buffer, l->path, (int32_t)path_len, (int32_t)SPAWN_PATH_OFF);
    if (rc == 0 && l->args_len > 0)
        rc = wasmos_xfer_buffer_write(
            l->buffer, l->args, (int32_t)l->args_len, (int32_t)(SPAWN_PATH_OFF + path_len));
    /* The PM writes the reply fields and a refusal's cause chain back into the
     * descriptor, so it is lent READ|WRITE; the release cascades the grant. */
    if (rc == 0) {
        int32_t lent = wasmos_xfer_buffer_borrow(
            g_proc_endpoint, l->buffer, WASMOS_BUFFER_GRANT_READ | WASMOS_BUFFER_GRANT_WRITE);
        if (lent < 0)
            rc = lent;
    }
    if (rc == 0)
        rc = wasmos_sys_intent_send(&g_svc_loop,
                                    g_proc_endpoint,
                                    g_svc_endpoint,
                                    PROC_IPC_SPAWN_WATCHED,
                                    l->buffer,
                                    0,
                                    (int32_t)total,
                                    0,
                                    on_launch_reply,
                                    l,
                                    NULL) == 0
                 ? 0
                 : WASMOS_PEER_GONE;
    if (rc != 0) {
        (void)wasmos_xfer_buffer_release(l->buffer);
        return rc;
    }
    g_launches_out++;
    g_launch_sent_at = wasmos_sched_ticks();
    return 0;
}

/* Start `l` now, or once the scan in flight has ended. */
static void launch_go(launch_t* l) {
    if (app_scan_busy(g_scan)) {
        launch_t** tail = &g_launch_queue;
        while (*tail)
            tail = &(*tail)->next;
        l->next = NULL;
        *tail = l;
        return;
    }
    const int32_t rc = launch_send(l);
    if (rc != WASMOS_ERR_NONE)
        launch_end(l, rc);
}

/* The scan ended: send the launches that waited for it, in order. */
static void launch_queued(void) {
    while (g_launch_queue) {
        launch_t* l = g_launch_queue;
        g_launch_queue = l->next;
        l->next = NULL;
        const int32_t rc = launch_send(l);
        if (rc != WASMOS_ERR_NONE)
            launch_end(l, rc);
    }
}

/* What a start confirmation says of the package's trust, after its path: ""
 * for a verified package and one whose trust the registry has not told. */
static const char* trust_text(const launch_t* l) {
    if (!l->trust_known)
        return "";
    switch (l->trust) {
    case APP_TRUST_UNSIGNED:
    case APP_TRUST_ALLOWED:
        return " (unverified publisher)";
    case APP_TRUST_INVALID:
        /* UNCHECKED: the registry could not read it, which is not altered. */
        return (l->trust_flags & WASMOS_APPREG_ENTRY_UNCHECKED)
                   ? " (unverified publisher)"
                   : " (altered: the system will refuse it)";
    default:
        return "";
    }
}

/* The capability names of `mask`, comma-separated, into `out`. */
static void caps_text(uint32_t mask, char* out, size_t cap) {
    size_t at = 0;
    out[0] = '\0';
    for (uint32_t kind = 0; kind < 32u; ++kind) {
        if (!(mask & (1u << kind)))
            continue;
        const char* name = wasmos_cap_name_of(kind);
        if (!name)
            continue;
        const int n = snprintf(out + at, cap - at, "%s%s", at ? ", " : "", name);
        if (n < 0 || (size_t)n >= cap - at)
            break;
        at += (size_t)n;
    }
}

static void prompt_next(void);

/* Whether the requester could have started `l` itself: the package declares
 * nothing beyond what any app gets, or the requester holds spawn.grant, or
 * every kind it declares (wasmos_ipc_endpoint_has_cap on the request's source
 * endpoint, which the transport has verified the sender owns). */
static int requester_may_start(const launch_t* l) {
    if (l->requester < 0)
        return 1; /* the user's own click */
    if (!l->caps_known)
        return 0;
    const uint32_t beyond = l->cap_mask & ~(1u << WASMOS_CAP_DMA_BUFFER);
    if (beyond == 0u)
        return 1;
    if (wasmos_ipc_endpoint_has_cap(l->requester, WASMOS_CAP_SPAWN_GRANT) == 1)
        return 1;
    for (uint32_t kind = 0; kind < 32u; ++kind) {
        if ((beyond & (1u << kind)) &&
            wasmos_ipc_endpoint_has_cap(l->requester, (int32_t)kind) != 1)
            return 0;
    }
    return 1;
}

static void launch_decide(launch_t* l) {
    if (requester_may_start(l)) {
        launch_go(l);
        return;
    }
    if (!l->caps_known) {
        /* What it declares could not be read, so there is nothing to show the
         * user and nothing to bound the start by. */
        launch_end(l, WASMOS_ERR_WORKBENCH_BAD_PACKAGE);
        return;
    }
    const int32_t owner = wasmos_ipc_endpoint_owner(l->requester);
    l->requester_context = owner;
    for (launch_t* q = g_prompt_queue; q; q = q->next) {
        if (q->requester_context == owner) {
            launch_end(l, WASMOS_ERR_WORKBENCH_BUSY);
            return;
        }
    }
    if (owner > 0 && owner == g_declined_context &&
        wasmos_sched_ticks() - g_declined_at < DECLINE_COOLDOWN_TICKS) {
        launch_end(l, WASMOS_ERR_WORKBENCH_BUSY);
        return;
    }
    uint32_t requester_pid = 0;
    if (owner <= 0 ||
        context_to_name(
            owner, l->requester_name, (int32_t)sizeof(l->requester_name), &requester_pid) <= 0)
        snprintf(l->requester_name, sizeof(l->requester_name), "A program");
    launch_t** tail = &g_prompt_queue;
    while (*tail)
        tail = &(*tail)->next;
    l->next = NULL;
    *tail = l;
    if (!g_confirm_open)
        prompt_next();
}

static launch_t* launch_new(const char* name, const char* path, const char* args, uint32_t args_len,
                            int32_t requester, void (*answer)(void* user, int32_t result),
                            void* user) {
    launch_t* l = (launch_t*)calloc(1, sizeof(*l));
    if (!l)
        return NULL;
    l->path = strdup(path);
    l->args = (char*)malloc(args_len + 1u);
    if (!l->path || !l->args) {
        launch_free(l);
        return NULL;
    }
    if (args_len > 0)
        memcpy(l->args, args, args_len);
    l->args_len = args_len;
    l->requester = requester;
    l->answer = answer;
    l->user = user;
    snprintf(l->name, sizeof(l->name), "%s", name);
    return l;
}

/* Launch `e` for `requester` (-1: the user's click); `answer` (optional) gets
 * the pid or the packed failure. Returns WASMOS_ERR_NONE when the launch is
 * under way, queued or being asked about (and `answer` will be called), else
 * the code it failed with. */
static int32_t launch_entry(const app_entry_t* e, int32_t requester,
                            void (*answer)(void* user, int32_t result), void* user) {
    launch_t* l = launch_new(e->name, e->path, e->args, e->args_len, requester, answer, user);
    if (!l)
        return WASMOS_NOMEM;
    l->cap_mask = e->cap_mask;
    l->caps_known = e->caps_known;
    l->trust = e->trust;
    l->trust_flags = e->trust_flags;
    l->trust_known = e->trust_known;
    launch_decide(l);
    return WASMOS_ERR_NONE;
}

static void on_probed(void* user, int32_t status, uint32_t cap_mask) {
    launch_t* l = (launch_t*)user;
    if (status != WASMOS_ERR_NONE) {
        launch_end(l, status);
        return;
    }
    l->cap_mask = cap_mask;
    l->caps_known = 1;
    launch_decide(l);
}

/* Launch the package at absolute `path` with argument list `args` for
 * `requester`: what it declares is read first (pkg_probe.c). Same answer
 * contract as launch_entry. */
static const app_catalog_t* newest_catalog(void);

static int32_t launch_path(const char* path, const char* args, uint32_t args_len, int32_t requester,
                           void (*answer)(void* user, int32_t result), void* user) {
    const char* slash = strrchr(path, '/');
    launch_t* l =
        launch_new(slash ? slash + 1 : path, path, args, args_len, requester, answer, user);
    if (!l)
        return WASMOS_NOMEM;
    /* A package the registry lists has its trust known; another (a package on
     * the desktop, one named by path from outside the search path) has not. */
    const app_catalog_t* known = newest_catalog();
    for (uint32_t i = 0; i < known->count; ++i)
        if (known->items[i].trust_known && strcmp(known->items[i].path, path) == 0) {
            l->trust = known->items[i].trust;
            l->trust_flags = known->items[i].trust_flags;
            l->trust_known = 1;
            break;
        }
    const int32_t fs = wasmos_fs_endpoint();
    const int32_t rc = fs < 0 ? WASMOS_ERR_WORKBENCH_NOT_READY
                              : pkg_probe_start(ui_app_loop(&g_app), fs, path, on_probed, l);
    if (rc != WASMOS_ERR_NONE) {
        launch_free(l);
        return rc;
    }
    return WASMOS_ERR_NONE;
}

/* A double click or Enter on a desktop item: the user's own action, like a
 * menu click, with what the package declares read first (launch_path). */
static void desktop_launch(const char* package, const char* args, uint32_t args_len) {
    const int32_t rc = launch_path(package, args, args_len, -1, NULL, NULL);
    if (rc != WASMOS_ERR_NONE)
        printf("[workbench] launch %s: %d\n", package, (int)rc);
}

/* A double click or Enter on a desktop file other than a package: the first
 * app of the newest catalog that opens its type (app_catalog_openers) starts
 * on it, as the user's own action. Logs `[workbench] desktop: nothing opens
 * <path>` when no app claims it or no scan has succeeded yet. */
/* The registry's first opener of the desktop document `user` (a copy of its
 * path, freed here) arrived. */
static void desktop_on_opener(void* user, int32_t status, const char* app) {
    char* path = (char*)user;
    if (status != WASMOS_ERR_NONE || !app)
        printf("[workbench] desktop: nothing opens %s\n", path);
    else
        desktop_launch(app, path, (uint32_t)strlen(path) + 1u);
    free(path);
}

static void desktop_open_document(const char* path) {
    if (appreg_client_endpoint() >= 0) {
        /* The registry's listing carries no document types: ask it. */
        const size_t n = strlen(path) + 1u;
        char* copy = (char*)malloc(n);
        if (copy) {
            memcpy(copy, path, n);
            if (appreg_client_first_opener(path, desktop_on_opener, copy) == WASMOS_ERR_NONE)
                return;
            free(copy);
        }
        printf("[workbench] desktop: nothing opens %s\n", path);
        return;
    }
    const app_doc_t* first = NULL;
    if (!g_catalog_known || app_catalog_openers(newest_catalog(), path, &first, 1) == 0) {
        printf("[workbench] desktop: nothing opens %s\n", path);
        return;
    }
    /* The document's path as the app's one argument, NUL-terminated
     * (PROC_IPC_SPAWN_PATH). */
    desktop_launch(first->path, path, (uint32_t)strlen(path) + 1u);
}

/* ---- a launch refused as no longer verified ---- */

/* The registry's fresh answer about the package of `user` (a launch_t):
 * its trust replaces the listed one, and the user is asked, whoever asked for
 * the launch -- the question bypasses the requester checks of launch_decide,
 * since the launch was already decided on what the listing said. An answer
 * that is an error fails closed: unchecked, which the question shows as an
 * unverified publisher, and the start carries no VERIFIED flag. */
static void on_launch_described(void* user, const char* path, int32_t status, uint8_t trust,
                                uint8_t flags, const char* name) {
    (void)path;
    (void)name;
    launch_t* l = (launch_t*)user;
    l->trust = status == WASMOS_ERR_NONE ? trust : (uint8_t)APP_TRUST_INVALID;
    l->trust_flags = status == WASMOS_ERR_NONE ? flags : (uint8_t)WASMOS_APPREG_ENTRY_UNCHECKED;
    l->trust_known = 1;
    printf("[workbench] %s is not as listed: now %s\n", l->path, wasmos_app_trust_name(l->trust));
    if (l->requester >= 0)
        l->requester_context = wasmos_ipc_endpoint_owner(l->requester);
    launch_t** tail = &g_prompt_queue;
    while (*tail)
        tail = &(*tail)->next;
    l->next = NULL;
    *tail = l;
    if (!g_confirm_open)
        prompt_next();
    desktop_describe_more(); /* the describe slot is free again */
    launch_redescribe_queued();
}

/* Ask the registry about `l`'s package afresh, now or once its describe slot
 * is free. A launch that cannot be described ends refused as it was. */
static void launch_redescribe(launch_t* l) {
    l->reasked = 1;
    l->next = NULL;
    if (g_redescribe_queue == NULL) {
        const int32_t rc = appreg_client_describe(l->path, on_launch_described, l);
        if (rc == WASMOS_ERR_NONE)
            return;
        if (rc != WASMOS_AGAIN) {
            launch_end(l, WASMOS_ERR_PROC_SPAWN_NOT_VERIFIED);
            return;
        }
    }
    launch_t** tail = &g_redescribe_queue;
    while (*tail)
        tail = &(*tail)->next;
    *tail = l;
}

/* Per pass of the main loop, and after each fresh answer: describe the oldest
 * launch waiting for the slot. */
static void launch_redescribe_queued(void) {
    launch_t* l = g_redescribe_queue;
    if (!l)
        return;
    const int32_t rc = appreg_client_describe(l->path, on_launch_described, l);
    if (rc == WASMOS_AGAIN)
        return;
    g_redescribe_queue = l->next;
    l->next = NULL;
    if (rc != WASMOS_ERR_NONE)
        launch_end(l, WASMOS_ERR_PROC_SPAWN_NOT_VERIFIED);
}

/* ---- the prompt ---- */

/* Enter starts, Esc cancels: the prompt's one canvas has the focus, and takes
 * the keys (set-1 scancodes 0x1C and 0x01). */
static int prompt_armed(void) {
    return g_confirm_shown_at != 0 && wasmos_sched_ticks() - g_confirm_shown_at >= PROMPT_ARM_TICKS;
}

static void prompt_key(ui_context_t* ctx, int32_t id, uint32_t key, uint32_t flags, void* user) {
    (void)ctx;
    (void)id;
    (void)user;
    if (!(flags & UI_KEY_FLAG_DOWN))
        return;
    const int32_t now = wasmos_sched_ticks();
    const int quiet = g_confirm_last_key == 0 || now - g_confirm_last_key >= PROMPT_QUIET_TICKS;
    g_confirm_last_key = now != 0 ? now : 1;
    const uint32_t sc = ui_key_scancode(key);
    if (sc != 0x1Cu && sc != 0x01u)
        return;
    /* An Enter or Esc that does not answer says why: it is the one input the
     * question waits for, and a dropped one leaves it up. */
    if (!prompt_armed()) {
        printf("[workbench] key ignored: the question is not armed yet\n");
        return;
    }
    if (!quiet) {
        printf("[workbench] key ignored: another key came just before it\n");
        return;
    }
    g_confirm_answer = sc == 0x1Cu ? 1 : 2;
}

static void prompt_paint(ui_context_t* ctx, int32_t id, ui_rect_t bounds, ui_rect_t clip,
                         void* user) {
    (void)ctx;
    (void)id;
    (void)bounds;
    (void)clip;
    (void)user;
}

static void prompt_start(ui_context_t* ctx, int32_t id, void* user) {
    (void)ctx;
    (void)id;
    (void)user;
    if (prompt_armed())
        g_confirm_answer = 1;
}

static void prompt_cancel(ui_context_t* ctx, int32_t id, void* user) {
    (void)ctx;
    (void)id;
    (void)user;
    if (prompt_armed())
        g_confirm_answer = 2;
}

/* The prompt's first frame is on its way: the arming delay starts now. A window
 * that could not open (the modal flag refused, the compositor gone) is a launch
 * that cannot be asked about. */
static void prompt_on_ready(ui_context_t* ctx, int32_t status, void* user) {
    (void)ctx;
    (void)user;
    if (status == WASMOS_ERR_NONE) {
        g_confirm_shown_at = wasmos_sched_ticks();
        if (g_confirm_shown_at == 0)
            g_confirm_shown_at = 1;
    } else if (!g_confirm_answer) {
        g_confirm_answer = 3; /* failed: prompt_tick ends the launch with `status` */
        g_confirm_fail_status = status;
    }
}

/* Show the first queued launch's question in a system-modal window: the
 * screen beneath is blurred and nothing else takes input until it is
 * answered (GFX_WINDOW_FLAG_SYSTEM_MODAL, which takes system.control). */
static void prompt_next(void) {
    launch_t* l;
    /* A requester that has ended has nobody to start anything for. */
    while ((l = g_prompt_queue) != NULL && l->requester >= 0 &&
           wasmos_ipc_endpoint_owner(l->requester) != l->requester_context) {
        g_prompt_queue = l->next;
        launch_end(l, WASMOS_PEER_GONE);
    }
    if (!l || g_confirm_open)
        return;
    char caps[192], line[320], args[192];
    caps_text(l->cap_mask, caps, sizeof(caps));
    /* The argument list shown as it will be passed: each argument in quotes. */
    size_t at = 0;
    args[0] = '\0';
    for (uint32_t i = 0; i < l->args_len && at + 4 < sizeof(args);) {
        const char* a = l->args + i;
        const size_t n = strnlen(a, l->args_len - i);
        const int w =
            snprintf(args + at, sizeof(args) - at, "%s\"%.*s\"", at ? " " : "", (int)n, a);
        if (w < 0)
            break;
        at += (size_t)w < sizeof(args) - at ? (size_t)w : sizeof(args) - at - 1;
        i += (uint32_t)n + 1u;
    }
    if (!l->caps_known)
        snprintf(caps, sizeof(caps), "not known");
    else if (caps[0] == '\0')
        snprintf(caps, sizeof(caps), "nothing beyond any app's");
    if (l->reasked)
        printf("[workbench] asking again: %s changed since it was listed (%s)\n", l->name, caps);
    else
        printf("[workbench] asking: %s wants to start %s (%s)\n", l->requester_name, l->name, caps);
    if (trust_text(l)[0])
        printf("[workbench] %s is from%s\n", l->name, trust_text(l));
    const int32_t rc = ui_app_open(
        &g_app, &g_confirm, 560, 230, GFX_WINDOW_FLAG_SYSTEM_MODAL, prompt_on_ready, NULL);
    if (rc != 0) {
        g_prompt_queue = l->next;
        ui_destroy(&g_confirm);
        launch_end(l, WASMOS_NOMEM);
        prompt_next();
        return;
    }
    g_confirm_open = 1;
    g_confirm_answer = 0;
    g_confirm_shown_at = 0;
    g_confirm_last_key = 0;
    g_confirm_armed_said = 0;
    (void)ui_window_set_title(&g_confirm, "Start a program?");
    const int32_t ask = ui_component_create_label(&g_confirm);
    const int32_t where = ui_component_create_label(&g_confirm);
    const int32_t with = ui_component_create_label(&g_confirm);
    const int32_t gets = ui_component_create_label(&g_confirm);
    const int32_t keys = ui_component_create_canvas(&g_confirm);
    const int32_t start = ui_component_create_button(&g_confirm);
    const int32_t cancel = ui_component_create_button(&g_confirm);
    if (l->reasked)
        snprintf(line, sizeof(line), "%s changed since it was listed.", l->name);
    else
        snprintf(line, sizeof(line), "%s wants to start %s.", l->requester_name, l->name);
    ui_component_set_text(&g_confirm, ask, line);
    snprintf(line, sizeof(line), "From: %s%s", l->path, trust_text(l));
    ui_component_set_text(&g_confirm, where, line);
    snprintf(line, sizeof(line), "Arguments: %s", l->args_len ? args : "none");
    ui_component_set_text(&g_confirm, with, line);
    snprintf(line, sizeof(line), "It gets: %s", caps);
    ui_component_set_text(&g_confirm, gets, line);
    ui_component_set_text(&g_confirm, start, "Start (Enter)");
    ui_component_set_text(&g_confirm, cancel, "Cancel (Esc)");
    ui_component_set_button_action(&g_confirm, start, prompt_start, NULL);
    ui_component_set_button_action(&g_confirm, cancel, prompt_cancel, NULL);
    (void)ui_component_set_canvas(&g_confirm, keys, prompt_paint, prompt_key, NULL);
    const int32_t ids[7] = {ask, where, with, gets, keys, start, cancel};
    const int32_t heights[7] = {24, 24, 24, 24, 2, 32, 32};
    for (int i = 0; i < 7; ++i) {
        ui_component_t* c = ui_component_by_id(&g_confirm, ids[i]);
        if (c)
            c->preferred_h = heights[i];
        (void)ui_component_append_child(&g_confirm, g_confirm.root_id, ids[i]);
    }
    (void)ui_component_focus(&g_confirm, keys);
    ui_component_set_default_focus(&g_confirm, keys);
    ui_mark_dirty(&g_confirm);
}

/* Per pass of the main loop: act on the prompt's answer -- or on its window
 * closing, which is a Cancel -- once its own dispatch has returned, close it,
 * and show the next question. */
static void prompt_tick(void) {
    if (!g_confirm_open)
        return;
    /* The moment input can answer it, said once: until then Enter and Esc are
     * ignored (PROMPT_ARM_MS after its first frame). */
    if (!g_confirm_armed_said && prompt_armed()) {
        g_confirm_armed_said = 1;
        printf("[workbench] question armed\n");
    }
    int answer = g_confirm_answer;
    if (!answer && (g_confirm.close_requested || g_confirm.peer_gone))
        answer = 2;
    if (!answer)
        return;
    launch_t* l = g_prompt_queue;
    g_prompt_queue = l->next;
    ui_destroy(&g_confirm);
    g_confirm_open = 0;
    g_confirm_answer = 0;
    if (answer == 1) {
        printf("[workbench] confirmed %s\n", l->name);
        launch_go(l);
    } else if (answer == 3) {
        launch_end(l, g_confirm_fail_status);
    } else {
        printf("[workbench] cancelled %s\n", l->name);
        g_declined_context = l->requester_context;
        g_declined_at = wasmos_sched_ticks();
        launch_end(l, WASMOS_ERR_WORKBENCH_CANCELLED);
    }
    prompt_next();
}

/* A click on an Applications entry: `user` is the entry's index in g_catalog,
 * which is only replaced while the menu is closed. */
static void on_application(ui_context_t* ctx, int32_t id, void* user) {
    (void)ctx;
    (void)id;
    const uint32_t index = (uint32_t)(uintptr_t)user;
    if (index < g_catalog.count)
        (void)launch_entry(&g_catalog.items[index], -1, NULL, NULL);
}

/* The padlock an entry's row shows: none for a verified package (system,
 * publisher) or one whose trust is not known, a crossed-out one for an altered
 * package, an open one for any other. */
static uint32_t entry_badge(const app_entry_t* e) {
    if (!e->trust_known || e->trust == APP_TRUST_SYSTEM || e->trust == APP_TRUST_PUBLISHER)
        return UI_BADGE_NONE;
    return e->trust == APP_TRUST_INVALID && !(e->trust_flags & WASMOS_APPREG_ENTRY_UNCHECKED)
               ? UI_BADGE_ALTERED
               : UI_BADGE_UNVERIFIED;
}

/* Rebuild the Applications menu from g_catalog: one submenu per category (the
 * catalog is sorted by category), one entry per launcher. */
static void applications_build(void) {
    ui_component_remove_children(&g_ctx, g_applications_mi_id);
    int32_t category_id = -1;
    const char* category = NULL;
    for (uint32_t i = 0; i < g_catalog.count; ++i) {
        const app_entry_t* e = &g_catalog.items[i];
        if (!category || strcmp(category, e->category) != 0) {
            category = e->category;
            category_id = ui_menu_item_add_item(&g_ctx, g_applications_mi_id, category);
        }
        if (category_id < 0)
            continue;
        const int32_t item = ui_menu_item_add_item(&g_ctx, category_id, e->name);
        if (item < 0)
            continue;
        ui_menu_item_set_icon(
            &g_ctx, item, icon_cache_entry_icon(&g_icons, &g_ctx, e, UI_ICON_APP_WINDOW));
        const uint32_t badge = entry_badge(e);
        ui_menu_item_set_badge(&g_ctx, item, badge);
        if (badge != UI_BADGE_NONE)
            printf("[workbench] badge %s: %s\n",
                   e->name,
                   badge == UI_BADGE_ALTERED ? "altered" : "unverified");
        ui_component_set_button_action(&g_ctx, item, on_application, (void*)(uintptr_t)i);
    }
    ui_mark_dirty(&g_ctx);
}

static int applications_open(void) {
    const ui_component_t* mi = ui_component_by_id(&g_ctx, g_applications_mi_id);
    const ui_menu_item_data_t* md = mi ? (const ui_menu_item_data_t*)mi->component_data : NULL;
    return md && md->dropdown_open;
}

/* Show the pending catalog unless the menu is open. */
static void applications_apply(void) {
    if (!g_pending_ready || applications_open())
        return;
    app_catalog_clear(&g_catalog);
    g_catalog = g_pending;
    memset(&g_pending, 0, sizeof(g_pending));
    g_pending_ready = 0;
    applications_build();
}

static void on_scan_done(void* user, app_scan_result_t* result, int32_t status) {
    (void)user;
    launch_queued();
    if (result->what & APP_SCAN_DESKTOP) {
        if (status == WASMOS_ERR_NONE)
            desktop_set_listing(&result->desktop); /* else the desktop keeps what it shows */
        desktop_listing_clear(&result->desktop);
    }
    if (!(result->what & APP_SCAN_APPS))
        return;
    app_catalog_t* catalog = &result->catalog;
    if (g_registry_listing) {
        app_catalog_clear(catalog); /* begun before the registry's listing came */
        return;
    }
    printf("[workbench] applications: %d (status %d)\n", (int)catalog->count, (int)status);
    if (status != WASMOS_ERR_NONE) {
        app_catalog_clear(catalog);
        return; /* the menu keeps what it shows */
    }
    app_catalog_clear(&g_pending);
    g_pending = *catalog;
    memset(catalog, 0, sizeof(*catalog));
    g_pending_ready = 1;
    g_catalog_known = 1;
    applications_apply();
}

/* A listing of the app registry arrived: while the registry runs it is the
 * catalog. */
static void on_registry_listing(void* user, app_catalog_t* catalog, uint32_t generation) {
    (void)user;
    printf("[workbench] applications: %d (registry generation %u)\n",
           (int)catalog->count,
           (unsigned)generation);
    g_registry_listing = 1;
    g_apps_rescan = 0;
    /* A scan of the search path in flight is the fallback this listing
     * replaces: it stops reading packages, and the launches waiting for it go
     * once it has moved the working directory back to the root. */
    app_scan_drop_apps(g_scan);
    app_catalog_clear(&g_pending);
    g_pending = *catalog;
    memset(catalog, 0, sizeof(*catalog));
    g_pending_ready = 1;
    g_catalog_known = 1;
    applications_apply();
    desktop_registry_listing(generation); /* its packages are described anew */
}

/* ---- the workbench service (WORKBENCH_IPC_*) ---- */

/* Requests arrive on an endpoint of their own, registered as "workbench", with
 * a loop that the main loop pumps. A client lends the request descriptor's
 * buffer READ|WRITE (wasmos_driver_abi.h, wasmos_workbench_request_t). */
static int32_t g_register_buffer = -1;

/* The newest catalog: one waiting for the menu to close, else the shown one. */
static const app_catalog_t* newest_catalog(void) {
    return g_pending_ready ? &g_pending : &g_catalog;
}

static void svc_reply(const wasmos_ipc_message_t* req, int32_t type, int32_t a1, int32_t a2,
                      int32_t a3) {
    (void)wasmos_ipc_send(req->source,
                          g_svc_endpoint,
                          type,
                          req->request_id,
                          type == WORKBENCH_IPC_ERROR ? a1 : 0,
                          type == WORKBENCH_IPC_ERROR ? 0 : a1,
                          a2,
                          a3);
}

/* Read and check a request's descriptor: the buffer must be lent READ|WRITE by
 * the requester and the descriptor lie inside the region. */
static int32_t svc_parse(const wasmos_ipc_message_t* msg, wasmos_workbench_request_t* d) {
    const int32_t buffer = msg->arg0;
    const int32_t offset = msg->arg1;
    const int32_t size = msg->arg2;
    const int32_t owner = wasmos_ipc_endpoint_owner(msg->source);
    if (offset < 0 || size < (int32_t)sizeof(*d) || (int64_t)offset + size > INT32_MAX ||
        owner <= 0 ||
        wasmos_xfer_buffer_lent_by(
            buffer, owner, WASMOS_BUFFER_GRANT_READ | WASMOS_BUFFER_GRANT_WRITE) != 0 ||
        wasmos_xfer_buffer_read(buffer, d, (int32_t)sizeof(*d), offset) != 0 ||
        d->version != WASMOS_WORKBENCH_VERSION || d->bytes != sizeof(*d))
        return WASMOS_ERR_WORKBENCH_BAD_REQUEST;
    return WASMOS_ERR_NONE;
}

static void applications_rescan(void);

/* `s` as a LIST field: fields are tab-separated and a line ends at its
 * newline, so either inside a manifest's text becomes a space. */
static void list_field(char* out, size_t cap, const char* s) {
    size_t i = 0;
    for (; s[i] && i + 1 < cap; ++i)
        out[i] = (s[i] == '\t' || s[i] == '\n') ? ' ' : s[i];
    out[i] = '\0';
}

static void on_svc_list(void* user, const wasmos_ipc_message_t* msg) {
    (void)user;
    wasmos_workbench_request_t d;
    int32_t rc = svc_parse(msg, &d);
    if (rc == WASMOS_ERR_NONE &&
        (d.result_off > (uint32_t)msg->arg2 || d.result_cap > (uint32_t)msg->arg2 - d.result_off))
        rc = WASMOS_ERR_WORKBENCH_BAD_REQUEST;
    if (rc == WASMOS_ERR_NONE && !g_catalog_known)
        rc = WASMOS_ERR_WORKBENCH_NOT_READY;
    if (rc != WASMOS_ERR_NONE) {
        svc_reply(msg, WORKBENCH_IPC_ERROR, rc, 0, 0);
        return;
    }
    const app_catalog_t* c = newest_catalog();
    uint32_t at = 0, entries = 0, cursor = d.cursor;
    char line[512];
    for (; cursor < c->count; ++cursor) {
        const app_entry_t* e = &c->items[cursor];
        if (strlen(e->name) >= WORKBENCH_NAME_MAX)
            continue; /* a name LAUNCH could not take is not listed */
        char category[128], name[WORKBENCH_NAME_MAX];
        list_field(category, sizeof(category), e->category);
        list_field(name, sizeof(name), e->name);
        const int n = snprintf(line, sizeof(line), "%s\t%s\t%s\n", category, name, e->path);
        if (n <= 0 || (size_t)n >= sizeof(line))
            continue; /* longer than a line may be: not listed */
        if (at + (uint32_t)n > d.result_cap)
            break;
        if (wasmos_xfer_buffer_write(
                msg->arg0, line, n, msg->arg1 + (int32_t)(d.result_off + at)) != 0) {
            svc_reply(msg, WORKBENCH_IPC_ERROR, WASMOS_ERR_WORKBENCH_BAD_REQUEST, 0, 0);
            return;
        }
        at += (uint32_t)n;
        entries++;
    }
    if (entries == 0 && cursor < c->count) {
        /* Not even the next line fits: an answer naming the same cursor again
         * would have the client ask forever. */
        svc_reply(msg, WORKBENCH_IPC_ERROR, WASMOS_ERR_WORKBENCH_BAD_REQUEST, 0, 0);
        return;
    }
    svc_reply(msg,
              WORKBENCH_IPC_RESP,
              (int32_t)entries,
              (int32_t)at,
              cursor < c->count ? (int32_t)cursor : 0);
    /* Each listing looks again, so a package installed since the last scan
     * reaches the next one. */
    applications_rescan();
}

/* The answer a LAUNCH waits for: where the reply goes. */
typedef struct {
    wasmos_ipc_message_t request;
} svc_launch_t;

static void on_svc_launched(void* user, int32_t result) {
    svc_launch_t* l = (svc_launch_t*)user;
    if (result > 0)
        svc_reply(&l->request, WORKBENCH_IPC_RESP, result, 0, 0);
    else
        svc_reply(&l->request, WORKBENCH_IPC_ERROR, result, 0, 0);
    free(l);
}

/* Read the `len` bytes at `off` of the request's region into `out` (cap
 * bytes, NUL-terminated); BAD_REQUEST when they lie outside it or do not fit. */
static int32_t svc_read_field(const wasmos_ipc_message_t* msg, uint32_t off, uint32_t len,
                              char* out, uint32_t cap) {
    if (len >= cap || off > (uint32_t)msg->arg2 || len > (uint32_t)msg->arg2 - off ||
        (len > 0 &&
         wasmos_xfer_buffer_read(msg->arg0, out, (int32_t)len, msg->arg1 + (int32_t)off) != 0))
        return WASMOS_ERR_WORKBENCH_BAD_REQUEST;
    out[len] = '\0';
    return WASMOS_ERR_NONE;
}

static void on_svc_launch(void* user, const wasmos_ipc_message_t* msg) {
    (void)user;
    wasmos_workbench_request_t d;
    char name[WORKBENCH_PATH_MAX];
    char args[SPAWN_WATCH_ARGS_MAX + 1];
    int32_t rc = svc_parse(msg, &d);
    const int by_path = rc == WASMOS_ERR_NONE && (d.flags & WASMOS_WORKBENCH_LAUNCH_PATH) != 0;
    if (rc == WASMOS_ERR_NONE &&
        ((d.flags & ~(uint32_t)WASMOS_WORKBENCH_LAUNCH_PATH) != 0 || d.name_len == 0 ||
         d.name_len >= (by_path ? sizeof(name) : WORKBENCH_NAME_MAX) ||
         (!by_path && d.args_len != 0)))
        rc = WASMOS_ERR_WORKBENCH_BAD_REQUEST;
    if (rc == WASMOS_ERR_NONE)
        rc = svc_read_field(msg, d.name_off, d.name_len, name, sizeof(name));
    if (rc == WASMOS_ERR_NONE && by_path)
        rc = svc_read_field(msg, d.args_off, d.args_len, args, sizeof(args));
    if (rc == WASMOS_ERR_NONE && by_path && name[0] != '/')
        rc = WASMOS_ERR_WORKBENCH_BAD_REQUEST;
    if (rc == WASMOS_ERR_NONE && !by_path && !g_catalog_known)
        rc = WASMOS_ERR_WORKBENCH_NOT_READY;
    const app_entry_t* e = NULL;
    if (rc == WASMOS_ERR_NONE && !by_path) {
        e = app_catalog_find(newest_catalog(), name);
        if (!e)
            rc = WASMOS_ERR_WORKBENCH_UNKNOWN_APP;
    }
    svc_launch_t* l = rc == WASMOS_ERR_NONE ? (svc_launch_t*)calloc(1, sizeof(*l)) : NULL;
    if (rc == WASMOS_ERR_NONE && !l)
        rc = WASMOS_NOMEM;
    if (rc == WASMOS_ERR_NONE) {
        l->request = *msg;
        rc = by_path ? launch_path(name, args, d.args_len, msg->source, on_svc_launched, l)
                     : launch_entry(e, msg->source, on_svc_launched, l);
        if (rc != WASMOS_ERR_NONE)
            free(l);
    }
    if (rc != WASMOS_ERR_NONE)
        svc_reply(msg, WORKBENCH_IPC_ERROR, rc, 0, 0);
}

/* A child the workbench started became ready or ended: nothing to do -- the
 * process manager reaps it -- but the events are claimed here rather than left
 * for the default handler. */
/* A peer the service loop awaits ended. When it is the app registry, the menu
 * goes back to the scan of the search path until a registry is bound again. */
static void on_svc_hangup(void* user, const wasmos_ipc_message_t* msg) {
    (void)user;
    if (!appreg_client_hangup(msg->arg0))
        return;
    printf("[workbench] the app registry ended\n");
    desktop_registry_gone();
    g_registry_listing = 0; /* its catalog serves until the scan replaces it */
    g_apps_rescan = 1;
}

static void on_child_event(void* user, const wasmos_ipc_message_t* msg) {
    (void)user;
    (void)msg;
}

static void on_registered(void* user, const wasmos_ipc_message_t* msg) {
    (void)user;
    if (g_register_buffer >= 0)
        (void)wasmos_xfer_buffer_release(g_register_buffer);
    g_register_buffer = -1;
    if (msg->type != SVC_IPC_REGISTER_RESP)
        printf("[workbench] registering \"workbench\" failed: %d/%d\n",
               (int)msg->arg0,
               (int)msg->arg1);
}

/* Open the service endpoint, add it to `sel`, and register it as "workbench".
 * Without it the menu still works; only the requests are not served. */
static void svc_start(int32_t proc_endpoint, int32_t sel) {
    svc_register_desc_t desc;
    g_svc_endpoint = wasmos_ipc_create_endpoint();
    if (g_svc_endpoint < 0)
        return;
    wasmos_sys_event_loop_init(&g_svc_loop, g_svc_endpoint, 0x5000);
    if (g_svc_loop.select_id >= 0) {
        (void)wasmos_ipc_select_destroy(g_svc_loop.select_id);
        g_svc_loop.select_id = -1; /* pumped by the main loop's select set */
    }
    if (wasmos_ipc_select_add(sel, g_svc_endpoint) != 0 ||
        wasmos_sys_event_register(&g_svc_loop, WORKBENCH_IPC_LIST_REQ, on_svc_list, NULL) != 0 ||
        wasmos_sys_event_register(&g_svc_loop, WORKBENCH_IPC_LAUNCH_REQ, on_svc_launch, NULL) !=
            0 ||
        wasmos_sys_event_register(&g_svc_loop, PROC_IPC_CHILD_READY, on_child_event, NULL) != 0 ||
        wasmos_sys_event_register(&g_svc_loop, PROC_IPC_CHILD_EXITED, on_child_event, NULL) != 0 ||
        wasmos_sys_event_register(&g_svc_loop, WASMOS_IPC_HANGUP, on_svc_hangup, NULL) != 0)
        return;
    /* The app registry's listing replaces the scan of the search path once it
     * comes; without a registry the scan goes on. */
    const int32_t reg_rc =
        wasmos_sys_svc_watch_set_init(&g_svc_watches, &g_svc_loop, proc_endpoint) != 0
            ? WASMOS_NOMEM
            : appreg_client_start(
                  &g_svc_loop, &g_svc_watches, g_svc_endpoint, on_registry_listing, NULL);
    if (reg_rc != WASMOS_ERR_NONE)
        printf("[workbench] not following the app registry: %d\n", (int)reg_rc);
    memset(&desc, 0, sizeof(desc));
    desc.version = WASMOS_SVC_REGISTER_DESC_VERSION;
    desc.service_endpoint = (uint32_t)g_svc_endpoint;
    memcpy(desc.name, WASMOS_WORKBENCH_NAME, sizeof(WASMOS_WORKBENCH_NAME));
    g_register_buffer = wasmos_xfer_stage(&desc, (int32_t)sizeof(desc));
    if (g_register_buffer < 0) {
        g_register_buffer = -1;
        return;
    }
    if (wasmos_sys_intent_send(&g_svc_loop,
                               proc_endpoint,
                               g_svc_endpoint,
                               SVC_IPC_REGISTER_DESC_REQ,
                               0,
                               (int32_t)sizeof(desc),
                               g_register_buffer,
                               0,
                               on_registered,
                               NULL,
                               NULL) != 0) {
        (void)wasmos_xfer_buffer_release(g_register_buffer);
        g_register_buffer = -1;
    }
}

/* Whether a scan may start now: none is in flight, and no start is on its way
 * to the process manager, which gives the new process its starter's working
 * directory -- the one a scan moves. */
static int scan_may_start(void) {
    if (!g_scan || app_scan_busy(g_scan))
        return 0;
    if (g_scan_refused_at != 0 && wasmos_sched_ticks() - g_scan_refused_at <= SCAN_RETRY_TICKS)
        return 0;
    /* A start the process manager never answers holds no scan back for good. */
    return g_launches_out == 0 || wasmos_sched_ticks() - g_launch_sent_at > SCAN_STALL_TICKS;
}

/* Start a scan of `what` (APP_SCAN_*). While the desktop is open its
 * directory is listed with every scan of the search path, and with any scan
 * while a listing is due. */
static void scan_start(uint32_t what) {
    char path[256]; /* a kenv value is at most 128 bytes (doc 24) */
    const int32_t now = wasmos_sched_ticks();
    if (g_registry_listing) {
        what &= ~APP_SCAN_APPS; /* the registry lists the search path */
        g_apps_rescan = 0;
    }
    if (what & APP_SCAN_APPS)
        g_scan_started_at = now;
    const int32_t fs = wasmos_fs_endpoint();
    if (fs < 0)
        return;
    static const char key[] = "APP_PATH";
    const int32_t n = wasmos_env_get(key, (int32_t)sizeof(key) - 1, path, (int32_t)sizeof(path));
    if (desktop_scan_due(now) || ((what & APP_SCAN_APPS) && desktop_is_open()))
        what |= APP_SCAN_DESKTOP;
    if (what == 0)
        return;
    const int32_t rc = app_scan_start(g_scan,
                                      ui_loop(&g_ctx),
                                      fs,
                                      what,
                                      n > 0 ? path : DEFAULT_APP_PATH,
                                      DESKTOP_DIR,
                                      on_scan_done,
                                      NULL);
    if (rc != WASMOS_ERR_NONE) {
        /* Tried again once SCAN_RETRY_TICKS have passed (scan_may_start). */
        printf("[workbench] scan not started: %d\n", (int)rc);
        g_scan_refused_at = now != 0 ? now : 1;
        return;
    }
    g_scan_refused_at = 0;
    if (what & APP_SCAN_APPS)
        g_apps_rescan = 0;
    desktop_scan_started(now);
}

/* Scan the search path again, now or as soon as a scan may start. */
static void applications_rescan(void) {
    if (g_registry_listing)
        return; /* the registry says when the listing changes */
    g_apps_rescan = 1;
    if (scan_may_start())
        scan_start(APP_SCAN_APPS);
}

/* Per pass of the main loop: rescan when the menu opens, apply a pending
 * catalog once it closes, and give up on a stalled scan. */
static void applications_tick(void) {
    const int open = applications_open();
    if (open && !g_applications_was_open)
        applications_rescan();
    g_applications_was_open = open;
    applications_apply();
    const int32_t now = wasmos_sched_ticks();
    appreg_client_tick(now);
    app_scan_tick(g_scan, now, SCAN_STALL_TICKS);
    pkg_probe_tick(now, SCAN_STALL_TICKS);
    /* Until a scan has succeeded, LIST and LAUNCH answer NOT_READY: try again
     * on a timer rather than wait for someone to open the menu. */
    if (!g_catalog_known && !g_registry_listing && !app_scan_busy(g_scan) &&
        now - g_scan_started_at > SCAN_RETRY_TICKS)
        g_apps_rescan = 1;
    if (!scan_may_start())
        return;
    if (g_apps_rescan)
        scan_start(APP_SCAN_APPS);
    else if (desktop_scan_due(now))
        scan_start(APP_SCAN_DESKTOP);
}

/* ---- main ---- */

/* The bar's window is open (or failed to open): set up what needs the
 * compositor's endpoint, then fill the app list and the clock. */
static void workbench_on_ready(ui_context_t* ctx, int32_t status, void* user) {
    (void)user;
    if (status != WASMOS_ERR_NONE) {
        return; /* close_requested is set; main returns */
    }
    /* Title fetch buffer: owned here, borrowed WRITE to the compositor so it can
     * fill it in, mapped here so the reply needs no copy back. */
    g_title_buffer_id = wasmos_xfer_buffer_acquire(4096);
    if (g_title_buffer_id > 0) {
        g_title_borrow_id = wasmos_xfer_buffer_borrow(
            g_ctx.gfx_endpoint, g_title_buffer_id, WASMOS_BUFFER_GRANT_WRITE);
        int32_t mapped = wasmos_xfer_buffer_map(g_title_buffer_id);
        if (g_title_borrow_id > 0 && mapped >= 0) {
            g_title_ptr = ptr_cast(uint8_t, (uint32_t)mapped);
        } else {
            (void)wasmos_xfer_buffer_release(g_title_buffer_id);
            g_title_buffer_id = -1;
            g_title_borrow_id = -1;
        }
    }
    /* The bar is on every space and keeps its strip at the top: maximized and
     * fullscreen-with-bar windows fill the area below it. Both take the
     * system.control the workbench holds. */
    (void)ui_window_set_flags(ctx,
                              GFX_WINDOW_FLAG_TOPMOST | GFX_WINDOW_FLAG_NO_CHROME |
                                  GFX_WINDOW_FLAG_NO_TASK_LIST | GFX_WINDOW_FLAG_ALL_SPACES |
                                  GFX_WINDOW_FLAG_RESERVE_TOP);
    ui_window_on_spaces(ctx, on_spaces_event, NULL);
    space_request(ctx, GFX_IPC_SPACE_INFO, 0, on_space_info, "info");
    refresh_app_list();
    update_clock();
    applications_rescan();
}

int main(int argc, char** argv) {
    (void)argc;
    (void)argv;
    const int32_t proc_ep = (int32_t)(uint32_t)wasmos_startup_arg(0);
    g_proc_endpoint = proc_ep;
    g_scan = app_scan_create();

    /* TODO(#533): ui_open_menu_bar reports every failure as a bare -1, so the
     * supervisor sees an undecodable exit status here. */
    if (ui_app_init(&g_app, proc_ep) != 0 ||
        ui_app_open_menu_bar(&g_app, &g_ctx, workbench_on_ready, NULL) != 0)
        return 1;
    /* The desktop, below every window; the workbench goes on without it. */
    if (desktop_open(&g_app, desktop_launch, desktop_open_document) != 0)
        printf("[workbench] desktop not opened\n");

    /* "WasmOS" system menu */
    const int32_t brand_id = ui_component_create_menu_item(&g_ctx);

    ui_component_t* brand = ui_component_by_id(&g_ctx, brand_id);
    if (brand) {
        brand->bg_color = 0xFF1A2233u;
        brand->fg_color = 0xFF88C4EEu;
        brand->padding_px = 10;
        brand->preferred_h = 90;
    }
    ui_component_set_text(&g_ctx, brand_id, "WasmOS");
    ui_component_append_child(&g_ctx, g_ctx.root_id, brand_id);

    /* Reboot and Shutdown as leaf children */
    const int32_t reboot_id = ui_menu_item_add_item(&g_ctx, brand_id, "Reboot");
    ui_component_t* reboot_mi = ui_component_by_id(&g_ctx, reboot_id);
    if (reboot_mi) {
        reboot_mi->clickable = 1;
        reboot_mi->on_click = on_reboot;
    }

    const int32_t shutdown_id = ui_menu_item_add_item(&g_ctx, brand_id, "Shutdown");
    ui_component_t* shutdown_mi = ui_component_by_id(&g_ctx, shutdown_id);
    if (shutdown_mi) {
        shutdown_mi->clickable = 1;
        shutdown_mi->on_click = on_shutdown;
    }

    /* "Applications": the installed apps, filled by the first scan. */
    g_applications_mi_id = ui_component_create_menu_item(&g_ctx);
    ui_component_t* applications_mi = ui_component_by_id(&g_ctx, g_applications_mi_id);
    if (applications_mi) {
        applications_mi->bg_color = 0xFF1A2233u;
        applications_mi->fg_color = 0xFFDDE8F0u;
        applications_mi->padding_px = 10;
        applications_mi->preferred_h = 110;
    }
    ui_component_set_text(&g_ctx, g_applications_mi_id, "Applications");
    ui_component_append_child(&g_ctx, g_ctx.root_id, g_applications_mi_id);

    /* "Windows": the running applications' windows. */
    g_windows_mi_id = ui_component_create_menu_item(&g_ctx);

    ui_component_t* windows_mi = ui_component_by_id(&g_ctx, g_windows_mi_id);
    if (windows_mi) {
        windows_mi->bg_color = 0xFF1A2233u;
        windows_mi->fg_color = 0xFFDDE8F0u;
        windows_mi->padding_px = 10;
        windows_mi->preferred_h = 90;
    }
    ui_component_set_text(&g_ctx, g_windows_mi_id, "Windows");
    ui_component_append_child(&g_ctx, g_ctx.root_id, g_windows_mi_id);

    /* "Space <n>/<count>": the active space, and making and removing them. */
    g_spaces_mi_id = ui_component_create_menu_item(&g_ctx);
    ui_component_t* spaces_mi = ui_component_by_id(&g_ctx, g_spaces_mi_id);
    if (spaces_mi) {
        spaces_mi->bg_color = 0xFF1A2233u;
        spaces_mi->fg_color = 0xFFDDE8F0u;
        spaces_mi->padding_px = 10;
        spaces_mi->preferred_h = 110;
    }
    ui_component_set_text(&g_ctx, g_spaces_mi_id, "Space 1/1");
    ui_component_append_child(&g_ctx, g_ctx.root_id, g_spaces_mi_id);
    const int32_t space_new_id = ui_menu_item_add_item(&g_ctx, g_spaces_mi_id, "New space");
    ui_component_t* space_new_mi = ui_component_by_id(&g_ctx, space_new_id);
    if (space_new_mi) {
        space_new_mi->clickable = 1;
        space_new_mi->on_click = on_space_new;
    }
    const int32_t space_remove_id =
        ui_menu_item_add_item(&g_ctx, g_spaces_mi_id, "Remove this space");
    ui_component_t* space_remove_mi = ui_component_by_id(&g_ctx, space_remove_id);
    if (space_remove_mi) {
        space_remove_mi->clickable = 1;
        space_remove_mi->on_click = on_space_remove;
    }

    int32_t refresh_ctr = 0;
    int32_t clock_ctr = 0;

    /* Park on the app loop's select set -- the app's endpoint, the doorbell of
     * its fs channel (the scans and the launch probes), and the rtc and
     * service endpoints added below -- with a periodic bound so the clock and
     * the app list still update at idle, instead of busy-polling the
     * compositor. Events wake the park at once; the bound (~1/4 s, the loop's
     * poll_timeout_ms, which libui shortens while a window waits on a
     * deadline) only limits the idle sleep. */
    const int32_t WORKBENCH_TICK_MS = 250;
    const int32_t CLOCK_WAKES = 4;    /* ~1 s clock refresh */
    const int32_t REFRESH_WAKES = 40; /* ~10 s app-list refresh */
    wasmos_sys_event_loop_t* app_loop = ui_app_loop(&g_app);
    const int32_t sel = app_loop->select_id;
    if (sel <= 0) { /* no set: the loop's poll could not park (event_loop.c) */
        ui_destroy(&g_ctx);
        /* TODO(#533): a bare status, like the ui_open_menu_bar failure above. */
        return 1;
    }
    app_loop->poll_timeout_ms = WORKBENCH_TICK_MS;
    (void)rtc_watch_start(proc_ep, sel);
    svc_start(proc_ep, sel);

    while (!g_ctx.close_requested) {
        /* The app's loop: its windows' compositor events, libui's replies and
         * the fs channel's completions. */
        (void)wasmos_sys_event_loop_poll(app_loop, 64);

        (void)wasmos_sys_event_loop_poll(&g_rtc_loop, 4);
        if (g_svc_endpoint >= 0)
            (void)wasmos_sys_event_loop_poll(&g_svc_loop, 8);
        if (g_ctx.open_step != UI_OPEN_READY) {
            continue;
        }
        if (++clock_ctr >= CLOCK_WAKES) {
            clock_ctr = 0;
            update_clock();
        }
        if (++refresh_ctr >= REFRESH_WAKES) {
            refresh_ctr = 0;
            refresh_app_list();
        }

        applications_tick();
        launch_redescribe_queued();
        prompt_tick();
        desktop_tick();
        (void)ui_app_pump(&g_app);
    }

    /* The compositor or the font service ended under workbench: its
     * supervisor (sysinit.rc, restart=always) starts it again. */
    const int32_t status = g_ctx.peer_gone ? WASMOS_PEER_GONE : 0;
    ui_destroy(&g_ctx);
    return status;
}
