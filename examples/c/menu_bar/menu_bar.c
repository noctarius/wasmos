/* menu_bar - the system menu bar, and the reference for libui's menu system.
 *
 * A full application rather than a smoke test: it owns the top-of-screen bar
 * with a "WasmOS" system menu (Reboot, Shutdown) and an "Apps" menu that lists
 * the running applications, grouped by owning process, with one entry per
 * window that focuses it.
 *
 * What it demonstrates:
 *   - ui_open_menu_bar, which opens a topmost, chrome-less, task-list-less
 *     window spanning the display, roots the tree in a MENU_BAR at once, and
 *     reports through menu_bar_on_ready when the window can be drawn (what
 *     needs the compositor's endpoint is set up there);
 *   - building menus as a component tree: ui_component_create_menu_item for a
 *     bar item, ui_menu_item_add_item for each entry, and a leaf's on_click for
 *     the action. Popups are separate compositor windows managed by libui;
 *   - an app-owned outer loop around libui's: wasmos_ipc_select_wait_timeout
 *     parks on the window's endpoint (and the rtc watch) with a ~250 ms bound,
 *     so pushed events and libui's replies wake it at once while the clock and
 *     the app list still refresh at idle; the window's own loop is then drained
 *     without parking (wasmos_sys_event_loop_drain) and the frame repainted;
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
 * The app-list rebuild tears down and recreates the Apps subtree, so it is
 * skipped while that menu is open — rebuilding under an open popup would
 * destroy the popup windows and drop focus.
 *
 * Preconditions: the "gfx" and "font" services must be running; when either
 * ends, the window goes with it and the menu bar exits with WASMOS_PEER_GONE
 * for its supervisor to start it again. The "rtc" service is optional and
 * followed by name: without it the clock is not drawn, and a restarted rtc is
 * picked up when it registers. */
#include <stdint.h>
#include <stdlib.h>
#include <string.h>
#include "wasmos/api.h"
#include "wasmos/gfx_ipc.h"
#include "wasmos/ipc.h"
#include "wasmos/libsys.h"
#include "wasmos/libui.h"
#include "wasmos/proc.h"
#include "wasmos/startup.h"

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

/* TODO: the read is a synchronous call on the UI loop (docs/TASKS.md, removal
 * of sync request/reply); it should be an intent answered on g_rtc_loop. */
static void update_clock(void) {
    if (g_rtc_endpoint < 0)
        return;
    wasmos_ipc_message_t reply;
    if (wasmos_ipc_call(g_rtc_endpoint,
                        g_ctx.reply_endpoint,
                        RTC_IPC_READ_REQ,
                        g_ctx.req_id++,
                        0,
                        0,
                        0,
                        0,
                        &reply) != 0) {
        /* That rtc is gone (or refused): wait for the watch's next binding. */
        g_rtc_endpoint = -1;
        return;
    }
    if (reply.type != RTC_IPC_READ_RESP)
        return;
    const int32_t a0 = reply.arg0, a1 = reply.arg1;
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

/* ---- app list globals ---- */

/* single "Apps" menu item */
static int32_t g_apps_mi_id = -1;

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

static void on_window_focus(ui_context_t* ctx, int32_t id, void* user) {
    (void)id;
    int32_t wid = (int32_t)(intptr_t)user;
    int32_t status = 0;
    ui_send_gfx(ctx->gfx_endpoint,
                ctx->reply_endpoint,
                ctx->req_id++,
                GFX_IPC_FOCUS_WINDOW,
                wid,
                0,
                0,
                0,
                &status,
                0,
                0,
                0);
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
 * borrow_id to the owner.
 *
 * No refresh before the read. The mapping IS the buffer's frames under both
 * runtimes (tests/test_xfer_map_alias.py), so the bytes the compositor wrote are
 * already here; the shared-memory path this replaces needed the copy because
 * its mapping only rewrote the process page tables, which the wasm3
 * interpreter does not read through. */
static int32_t fetch_title(int32_t window_id, char* out, int32_t cap) {
    if (!g_title_ptr || g_title_buffer_id <= 0 || g_title_borrow_id <= 0)
        return 0;
    int32_t status = 0, tlen = 0;
    ui_send_gfx(g_ctx.gfx_endpoint,
                g_ctx.reply_endpoint,
                g_ctx.req_id++,
                GFX_IPC_GET_WINDOW_TITLE,
                window_id,
                g_title_buffer_id,
                g_title_borrow_id,
                cap - 1,
                &status,
                &tlen,
                0,
                0);
    if (status != WASMOS_ERR_NONE || tlen <= 0)
        return 0;
    /* One line per boot, the first time a title actually round-trips. The
     * failure this catches is silent: GFX_IPC_GET_WINDOW_TITLE replies
     * WASMOS_ERR_NONE with a length when the buffer or borrow id is rejected,
     * so a broken exchange renders an empty menu on a healthy-looking desktop.
     * tests/test_menu_bar_title.py asserts it. */
    if (!g_title_fetch_logged) {
        g_title_fetch_logged = 1;
        printf("[test] menu bar title bytes=%d first=%c\n", (int)tlen, (char)g_title_ptr[0]);
    }
    for (int32_t k = 0; k < tlen && k < cap - 1; ++k)
        out[k] = (char)g_title_ptr[k];
    out[tlen < cap - 1 ? tlen : cap - 1] = '\0';
    return tlen;
}

/* wasmos_ipc_endpoint_owner() returns a context_id, NOT a PID.
 * wasmos_proc_info_stats() returns a stats struct that contains context_id,
 * which is what makes the match correct. */
static int32_t context_to_name(int32_t context_id, char* out, int32_t cap) {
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
        /* Kernel writes into WASM linear memory via mm_copy_to_user; sync
         * is required for the data to be visible on the WASM side. */
        if (wasmos_sync_user_read(addr_cast(int32_t, namebuf), (int32_t)sizeof(namebuf)) != 0 ||
            wasmos_sync_user_read(addr_cast(int32_t, &parent_pid), (int32_t)sizeof(parent_pid)) !=
                0 ||
            wasmos_sync_user_read(addr_cast(int32_t, &stats), (int32_t)sizeof(stats)) != 0) {
            continue;
        }
        if ((int32_t)stats.context_id == context_id) {
            int32_t n = 0;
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

/* Remove all children of parent_id (and their descendants) from the component pool. */
static void remove_all_children(ui_context_t* ctx, int32_t parent_id) {
    ui_component_t* parent = ui_component_by_id(ctx, parent_id);
    if (!parent)
        return;
    int32_t child_id = parent->first_child_id;
    while (child_id > 0) {
        ui_component_t* child = ui_component_by_id(ctx, child_id);
        if (!child)
            break;
        int32_t next = child->next_sibling_id;
        remove_all_children(ctx, child_id);
        /* Close any open popup */
        ui_menu_item_data_t* d = (ui_menu_item_data_t*)child->component_data;
        if (d && d->popup_win_id > 0)
            ui_menu_item_popup_close(ctx, child);
        /* Reclaim slot */
        if (d) {
            if (d->text.text) {
                free(d->text.text);
                d->text.text = NULL;
            }
            if (d->popup_buf_id > 0) {
                (void)wasmos_xfer_buffer_unmap(d->popup_buf_id);
                (void)wasmos_xfer_buffer_release(d->popup_buf_id);
                d->popup_buf_id = 0;
                d->popup_borrow_id = 0;
            }
            free(d);
            child->component_data = NULL;
        }
        child->in_use = 0;
        child->parent_id = 0;
        child->first_child_id = 0;
        child->next_sibling_id = 0;
        child_id = next;
    }
    parent->first_child_id = 0;
}

/* ---- app list refresh ---- */

/* Large scratch buffers for refresh_app_list — kept static to avoid stack overflow
 * (default WASM stack is 4 KB; these arrays total ~6 KB). */
typedef struct {
    int32_t ctx_id;
    char name[32];
    int32_t win_ids[MAX_WINS_PER_APP];
    char win_titles[MAX_WINS_PER_APP][TITLE_MAX];
    int32_t count;
} AppGroup;

static AppGroup g_groups[MAX_APP_GROUPS];
static int32_t g_group_ctx_ids[MAX_APP_GROUPS];
static int32_t g_group_wids[MAX_APP_GROUPS][MAX_WINS_PER_APP];
static int32_t g_group_counts[MAX_APP_GROUPS];

static void refresh_app_list(void) {
    /* Don't tear down the component tree while the Apps popup is open —
     * remove_all_children destroys sub-popups and clears focus. */

    const ui_component_t* mi = ui_component_by_id(&g_ctx, g_apps_mi_id);
    if (mi) {
        const ui_menu_item_data_t* md = (const ui_menu_item_data_t*)mi->component_data;
        if (md && md->dropdown_open)
            return;
    }

    int32_t ngroups = 0;
    for (int32_t i = 0; i < MAX_APP_GROUPS; ++i)
        g_group_ctx_ids[i] = g_group_counts[i] = 0;

    for (int32_t idx = 0; idx < 32; ++idx) {
        int32_t status = 0, wid = 0, owner_ep = 0;
        if (ui_send_gfx(g_ctx.gfx_endpoint,
                        g_ctx.reply_endpoint,
                        g_ctx.req_id++,
                        GFX_IPC_LIST_WINDOWS,
                        idx,
                        0,
                        0,
                        0,
                        &status,
                        &wid,
                        &owner_ep,
                        0) != 0)
            break;
        if (status != WASMOS_ERR_NONE || wid == 0)
            break;

        const int32_t ctx_id = wasmos_ipc_endpoint_owner(owner_ep);

        int32_t gi = -1;
        for (int32_t g = 0; g < ngroups; ++g)
            if (g_group_ctx_ids[g] == ctx_id) {
                gi = g;
                break;
            }
        if (gi < 0) {
            if (ngroups >= MAX_APP_GROUPS)
                continue;
            gi = ngroups++;
            g_group_ctx_ids[gi] = ctx_id;
            g_group_counts[gi] = 0;
        }
        if (g_group_counts[gi] < MAX_WINS_PER_APP)
            g_group_wids[gi][g_group_counts[gi]++] = wid;
    }

    /* Build groups with names and titles */
    for (int32_t i = 0; i < ngroups; ++i) {
        AppGroup* ag = &g_groups[i];
        ag->ctx_id = g_group_ctx_ids[i];
        ag->count = g_group_counts[i];
        for (int32_t w = 0; w < ag->count; ++w) {
            ag->win_ids[w] = g_group_wids[i][w];
            ag->win_titles[w][0] = '\0';
            fetch_title(ag->win_ids[w], ag->win_titles[w], TITLE_MAX);
        }
        ag->name[0] = '\0';
        if (!context_to_name(ag->ctx_id, ag->name, 32)) {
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

    /* Rebuild the Apps menu item tree from scratch */
    remove_all_children(&g_ctx, g_apps_mi_id);

    for (int32_t i = 0; i < ngroups; ++i) {
        AppGroup* ag = &g_groups[i];
        if (ag->count <= 0)
            continue;

        if (ag->count == 1) {
            /* Single window: leaf item that focuses the window directly */
            const int32_t app_item_id = ui_menu_item_add_item(&g_ctx, g_apps_mi_id, ag->name);
            ui_component_t* app_mi = ui_component_by_id(&g_ctx, app_item_id);
            if (app_mi) {
                app_mi->clickable = 1;
                app_mi->on_click = on_window_focus;
                app_mi->on_click_user = (void*)(intptr_t)ag->win_ids[0];
            }
        } else {
            /* Multiple windows: app group item with per-window children */
            const int32_t app_item_id = ui_menu_item_add_item(&g_ctx, g_apps_mi_id, ag->name);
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

/* ---- main ---- */

/* The bar's window is open (or failed to open): set up what needs the
 * compositor's endpoint, then fill the app list and the clock. */
static void menu_bar_on_ready(ui_context_t* ctx, int32_t status, void* user) {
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
    (void)ctx;
    refresh_app_list();
    update_clock();
}

int main(int argc, char** argv) {
    (void)argc;
    (void)argv;
    const int32_t proc_ep = (int32_t)(uint32_t)wasmos_startup_arg(0);

    if (ui_open_menu_bar(&g_ctx, proc_ep, menu_bar_on_ready, NULL) != 0)
        return 1;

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

    /* "Apps" menu item */
    g_apps_mi_id = ui_component_create_menu_item(&g_ctx);

    ui_component_t* apps_mi = ui_component_by_id(&g_ctx, g_apps_mi_id);
    if (apps_mi) {
        apps_mi->bg_color = 0xFF1A2233u;
        apps_mi->fg_color = 0xFFDDE8F0u;
        apps_mi->padding_px = 10;
        apps_mi->preferred_h = 70;
    }
    ui_component_set_text(&g_ctx, g_apps_mi_id, "Apps");
    ui_component_append_child(&g_ctx, g_ctx.root_id, g_apps_mi_id);

    int32_t refresh_ctr = 0;
    int32_t clock_ctr = 0;

    /* Block on pushed events with a periodic timeout so the clock/app-list
     * still update at idle, instead of busy-polling the compositor. Events wake
     * the wait immediately; the timeout (~1/4 s) only bounds the idle sleep. */
    const int32_t MENU_BAR_TICK_MS = 250;
    const int32_t CLOCK_WAKES = 4;    /* ~1 s clock refresh */
    const int32_t REFRESH_WAKES = 40; /* ~10 s app-list refresh */
    int32_t sel = wasmos_ipc_select_create();
    if (sel < 0 || wasmos_ipc_select_add(sel, g_ctx.event_endpoint) != 0) {
        ui_destroy(&g_ctx);
        return 1;
    }
    (void)rtc_watch_start(proc_ep, sel);

    while (!g_ctx.close_requested) {
        (void)wasmos_ipc_select_wait_timeout(sel, MENU_BAR_TICK_MS);
        /* The bar's own loop: compositor events and libui's replies. */
        (void)wasmos_sys_event_loop_drain(ui_loop(&g_ctx), 64);

        (void)wasmos_sys_event_loop_poll(&g_rtc_loop, 4);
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

        ui_loop_drain(&g_ctx);
    }

    /* The compositor or the font service ended under the menu bar: its
     * supervisor (sysinit.rc, restart=always) starts it again. */
    const int32_t status = g_ctx.peer_gone ? WASMOS_PEER_GONE : 0;
    ui_destroy(&g_ctx);
    return status;
}
