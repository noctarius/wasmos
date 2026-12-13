/* spaces - exercise the compositor's spaces and the fullscreen flags
 * (docs/architecture/20-graphics-framebuffer-and-compositor.md, "Spaces").
 *
 * Packed twice from this source (examples/c/BUILD.py): `spaces` holds
 * system.control, `spaces_unprivileged` does not.
 *
 * With system.control, three windows on one libui app: S, invisible and on
 * every space (ALL_SPACES), which hears the compositor's GFX_EVENT_SPACES and
 * prints `[test] spaces event <active> <count>`; A, an ordinary window; and B,
 * opened on a space the probe creates. A and B lie on the same spot near the
 * display's lower-right corner, one canvas each whose pointer callback prints
 * `[test] spaces click A|B` for a left click. The steps, each printed as it
 * passes, and where the test acts:
 *
 *   info       SPACE_INFO answers the active space and the count
 *   created    SPACE_CREATE appends a space at position `count`
 *   ready      SWITCH to it, B opens there and is placed over A:
 *              `[test] spaces ready click <x> <y>` -- the test clicks (B hears
 *              it: A is on another space), presses Ctrl+Left, clicks (A),
 *              presses Ctrl+Right and clicks (B)
 *   grab       B sets GRAB_SPACE_KEYS: the test presses Ctrl+Left, which
 *              reaches B as a key (`[test] spaces key B ctrl-left`) instead of
 *              switching spaces
 *   refusals   FULLSCREEN with FULLSCREEN_WITH_BAR, and with TOPMOST, are
 *              GFX.INVALID
 *   fullscreen B sets FULLSCREEN: it fills the display on a space of its own
 *              after B's, which is shown. `[test] spaces fullscreen <w>x<h>
 *              info <active> <count> click <x> <y>`: the test clicks at the
 *              top right, where the bar lies on other spaces, and B hears it
 *   with bar   FULLSCREEN_WITH_BAR: B fills the area below the bar's strip,
 *              `[test] spaces with bar <w>x<h>`
 *   restored   flags cleared: the fullscreen space is gone and B has its
 *              space, size and place back -- `[test] spaces restored info
 *              <active> <count> click <x> <y>`, and a click there is B's
 *   maximize   `[test] spaces maximize <x> <y>`: the test clicks B's maximize
 *              button, and B fills the area below the strip,
 *              `[test] spaces maximized <w>x<h>`
 *   removed    SPACE_REMOVE of B's (active) space: B moves to the space
 *              before it, which is shown, `[test] spaces removed info
 *              <active> <count>`
 *
 * and `[test] spaces done` ends the run. Without system.control (argument
 * `refused`): SPACE_INFO is answered, and SPACE_CREATE, SPACE_SWITCH,
 * SPACE_REMOVE, ALL_SPACES and RESERVE_TOP are refused GFX.PERMISSION,
 * `[test] spaces unprivileged refused`. A step that fails prints
 * `[test] spaces failed: <step> (<code>)`. */
#include <stdint.h>

#include "stdio.h"
#include "string.h"
#include "wasmos/api.h"
#include "wasmos/gfx_ipc.h"
#include "wasmos/libsys.h"
#include "wasmos/libui.h"
#include "wasmos/startup.h"

/* A's and B's content size, and where their outer top-left goes: (W - RIGHT,
 * H - BOTTOM). */
#define WIN_W 160
#define WIN_H 100
#define RIGHT 260
#define BOTTOM 200
/* The compositor's chrome (gfx_compositor.zig CHROME_*): a 1 px border and a
 * 24 px title bar, the maximize button's 14 px disc at 6 + 14 + 4 + 3 px plus
 * its own width from the right edge, centred in the title bar. */
#define CHROME_BORDER 1
#define CHROME_TITLE_H 24
#define MAX_BUTTON_FROM_RIGHT (6 + 14 + 4 + 3 + 14)
#define MAX_BUTTON_SZ 14
/* Set-1 scancode of Left (extended). */
#define SCANCODE_LEFT 0x4B

/* The run gives up after this long without finishing (scheduler ticks). */
#define GIVE_UP_TICKS (180 * WASMOS_SCHED_TICK_HZ)

typedef enum {
    PHASE_OPENING,
    PHASE_CLICK_B1,
    PHASE_CLICK_A,
    PHASE_CLICK_B2,
    PHASE_GRAB_KEY,
    PHASE_WAIT_FULLSCREEN,
    PHASE_CLICK_FULLSCREEN,
    PHASE_WAIT_WITH_BAR,
    PHASE_WAIT_RESTORED,
    PHASE_CLICK_B3,
    PHASE_WAIT_MAXIMIZED,
    PHASE_FINISHING,
} phase_t;

static ui_app_t g_app;
static ui_context_t g_s, g_a, g_b;
static int g_unprivileged;
static int g_ready;
static int g_failed, g_done;
static phase_t g_phase = PHASE_OPENING;
static int32_t g_display_w, g_display_h;
static int32_t g_count0;  /* the space count when the probe started */
static int32_t g_b_space; /* the space the probe made and opened B on */

static void fail(const char* step, int32_t code) {
    printf("[test] spaces failed: %s (%d)\n", step, (int)code);
    g_failed = 1;
}

static int32_t answer(const wasmos_ipc_message_t* reply) {
    if (reply->type != GFX_IPC_RESP && reply->type != GFX_IPC_ERROR)
        return WASMOS_INVAL;
    return reply->arg0;
}

static int send(int32_t type, int32_t a0, int32_t a1, int32_t a2,
                void (*next)(void* user, const wasmos_ipc_message_t* reply)) {
    if (wasmos_sys_intent_send(ui_app_loop(&g_app),
                               g_app.gfx_endpoint,
                               g_app.endpoint,
                               type,
                               a0,
                               a1,
                               a2,
                               0,
                               next,
                               NULL,
                               NULL) != 0) {
        fail("send", WASMOS_PEER_GONE);
        return -1;
    }
    return 0;
}

/* The outer top-left of A and B, and a point in the middle of their content. */
static int32_t win_x(void) {
    return g_display_w - RIGHT;
}
static int32_t win_y(void) {
    return g_display_h - BOTTOM;
}
static void print_click_point(const char* what) {
    printf("[test] spaces %s click %d %d\n",
           what,
           (int)(win_x() + CHROME_BORDER + WIN_W / 2),
           (int)(win_y() + CHROME_TITLE_H + WIN_H / 2));
}

/* ---- unprivileged: every shell request refused ---- */

static void on_u_reserve(void* user, const wasmos_ipc_message_t* reply) {
    (void)user;
    if (answer(reply) != WASMOS_ERR_GFX_PERMISSION) {
        fail("RESERVE_TOP was not refused PERMISSION", answer(reply));
        return;
    }
    printf("[test] spaces unprivileged refused\n");
    g_done = 1;
}

static void on_u_all_spaces(void* user, const wasmos_ipc_message_t* reply) {
    (void)user;
    if (answer(reply) != WASMOS_ERR_GFX_PERMISSION) {
        fail("ALL_SPACES was not refused PERMISSION", answer(reply));
        return;
    }
    (void)send(GFX_IPC_SET_WINDOW_FLAGS,
               g_a.window_id,
               (int32_t)GFX_WINDOW_FLAG_RESERVE_TOP,
               0,
               on_u_reserve);
}

static void on_u_remove(void* user, const wasmos_ipc_message_t* reply) {
    (void)user;
    if (answer(reply) != WASMOS_ERR_GFX_PERMISSION) {
        fail("SPACE_REMOVE was not refused PERMISSION", answer(reply));
        return;
    }
    (void)send(GFX_IPC_SET_WINDOW_FLAGS,
               g_a.window_id,
               (int32_t)GFX_WINDOW_FLAG_ALL_SPACES,
               0,
               on_u_all_spaces);
}

static void on_u_switch(void* user, const wasmos_ipc_message_t* reply) {
    (void)user;
    if (answer(reply) != WASMOS_ERR_GFX_PERMISSION) {
        fail("SPACE_SWITCH was not refused PERMISSION", answer(reply));
        return;
    }
    (void)send(GFX_IPC_SPACE_REMOVE, 0, 0, 0, on_u_remove);
}

static void on_u_create(void* user, const wasmos_ipc_message_t* reply) {
    (void)user;
    if (answer(reply) != WASMOS_ERR_GFX_PERMISSION) {
        fail("SPACE_CREATE was not refused PERMISSION", answer(reply));
        return;
    }
    (void)send(GFX_IPC_SPACE_SWITCH, 0, 0, 0, on_u_switch);
}

static void on_u_info(void* user, const wasmos_ipc_message_t* reply) {
    (void)user;
    if (answer(reply) != WASMOS_ERR_NONE || reply->arg2 < 1) {
        fail("SPACE_INFO for anyone", answer(reply));
        return;
    }
    (void)send(GFX_IPC_SPACE_CREATE, 0, 0, 0, on_u_create);
}

/* ---- privileged: the steps, each the continuation of the previous answer ---- */

static void on_removed(void* user, const wasmos_ipc_message_t* reply) {
    (void)user;
    if (answer(reply) != WASMOS_ERR_NONE || reply->arg1 != g_b_space - 1 ||
        reply->arg2 != g_count0) {
        fail("remove B's space", answer(reply));
        return;
    }
    printf("[test] spaces removed info %d %d\n", (int)reply->arg1, (int)reply->arg2);
    printf("[test] spaces done\n");
    g_done = 1;
}

static void on_restored_info(void* user, const wasmos_ipc_message_t* reply) {
    (void)user;
    if (answer(reply) != WASMOS_ERR_NONE || reply->arg1 != g_b_space ||
        reply->arg2 != g_count0 + 1) {
        fail("the fullscreen space did not go", answer(reply));
        return;
    }
    printf("[test] spaces restored info %d %d\n", (int)reply->arg1, (int)reply->arg2);
    print_click_point("restored");
    g_phase = PHASE_CLICK_B3;
}

static void on_flags_set(void* user, const wasmos_ipc_message_t* reply) {
    const char* what = (const char*)user;
    if (answer(reply) != WASMOS_ERR_NONE)
        fail(what ? what : "set B's flags", answer(reply));
}

static void on_fullscreen_info(void* user, const wasmos_ipc_message_t* reply) {
    (void)user;
    if (answer(reply) != WASMOS_ERR_NONE || reply->arg1 != g_b_space + 1 ||
        reply->arg2 != g_count0 + 2) {
        fail("the fullscreen space is not after B's and shown", answer(reply));
        return;
    }
    /* Top right: the bar's clock on a space that shows the bar. */
    printf("[test] spaces fullscreen %dx%d info %d %d click %d %d\n",
           (int)g_b.width,
           (int)g_b.height,
           (int)reply->arg1,
           (int)reply->arg2,
           (int)(g_display_w - 40),
           10);
    g_phase = PHASE_CLICK_FULLSCREEN;
}

static void on_topmost_refused(void* user, const wasmos_ipc_message_t* reply) {
    (void)user;
    if (answer(reply) != WASMOS_ERR_GFX_INVALID) {
        fail("FULLSCREEN with TOPMOST was not refused INVALID", answer(reply));
        return;
    }
    printf("[test] spaces refusals\n");
    g_phase = PHASE_WAIT_FULLSCREEN;
    (void)send(GFX_IPC_SET_WINDOW_FLAGS,
               g_b.window_id,
               (int32_t)GFX_WINDOW_FLAG_FULLSCREEN,
               0,
               on_flags_set);
}

static void on_both_refused(void* user, const wasmos_ipc_message_t* reply) {
    (void)user;
    if (answer(reply) != WASMOS_ERR_GFX_INVALID) {
        fail("FULLSCREEN with FULLSCREEN_WITH_BAR was not refused INVALID", answer(reply));
        return;
    }
    (void)send(GFX_IPC_SET_WINDOW_FLAGS,
               g_a.window_id,
               (int32_t)(GFX_WINDOW_FLAG_FULLSCREEN | GFX_WINDOW_FLAG_TOPMOST),
               0,
               on_topmost_refused);
}

static void on_grab_dropped(void* user, const wasmos_ipc_message_t* reply) {
    (void)user;
    if (answer(reply) != WASMOS_ERR_NONE) {
        fail("drop the grab", answer(reply));
        return;
    }
    (void)send(GFX_IPC_SET_WINDOW_FLAGS,
               g_a.window_id,
               (int32_t)(GFX_WINDOW_FLAG_FULLSCREEN | GFX_WINDOW_FLAG_FULLSCREEN_WITH_BAR),
               0,
               on_both_refused);
}

static void on_grab_set(void* user, const wasmos_ipc_message_t* reply) {
    (void)user;
    if (answer(reply) != WASMOS_ERR_NONE) {
        fail("set GRAB_SPACE_KEYS", answer(reply));
        return;
    }
    printf("[test] spaces grab\n");
    g_phase = PHASE_GRAB_KEY;
}

static void on_b_moved(void* user, const wasmos_ipc_message_t* reply) {
    (void)user;
    if (answer(reply) != WASMOS_ERR_NONE) {
        fail("move B", answer(reply));
        return;
    }
    print_click_point("ready");
    g_phase = PHASE_CLICK_B1;
}

static void on_ready(ui_context_t* ctx, int32_t status, void* user);
static void window_fill(ui_context_t* ctx, int32_t h);

static void on_switched(void* user, const wasmos_ipc_message_t* reply) {
    (void)user;
    if (answer(reply) != WASMOS_ERR_NONE || reply->arg1 != g_b_space) {
        fail("switch to the new space", answer(reply));
        return;
    }
    /* B opens on the space now shown. */
    if (ui_app_open(&g_app, &g_b, WIN_W, WIN_H, 0, on_ready, NULL) != 0) {
        fail("open B", WASMOS_NOMEM);
        return;
    }
    window_fill(&g_b, WIN_H);
}

static void on_created(void* user, const wasmos_ipc_message_t* reply) {
    (void)user;
    if (answer(reply) != WASMOS_ERR_NONE || reply->arg1 != g_count0 ||
        reply->arg2 != g_count0 + 1) {
        fail("create a space", answer(reply));
        return;
    }
    g_b_space = reply->arg1;
    printf("[test] spaces created %d\n", (int)g_b_space);
    (void)send(GFX_IPC_SPACE_SWITCH, g_b_space, 0, 0, on_switched);
}

static void on_info(void* user, const wasmos_ipc_message_t* reply) {
    (void)user;
    if (answer(reply) != WASMOS_ERR_NONE || reply->arg2 < 1 || reply->arg1 >= reply->arg2) {
        fail("space info", answer(reply));
        return;
    }
    g_count0 = reply->arg2;
    printf("[test] spaces info %d %d\n", (int)reply->arg1, (int)reply->arg2);
    (void)send(GFX_IPC_SPACE_CREATE, 0, 0, 0, on_created);
}

static void on_a_moved(void* user, const wasmos_ipc_message_t* reply) {
    (void)user;
    if (answer(reply) != WASMOS_ERR_NONE) {
        fail("move A", answer(reply));
        return;
    }
    (void)send(GFX_IPC_SPACE_INFO, 0, 0, 0, on_info);
}

static void on_display(void* user, const wasmos_ipc_message_t* reply) {
    (void)user;
    if (answer(reply) != WASMOS_ERR_NONE || reply->arg1 < RIGHT || reply->arg2 < BOTTOM) {
        fail("display info", answer(reply));
        return;
    }
    g_display_w = reply->arg1;
    g_display_h = reply->arg2;
    (void)send(GFX_IPC_MOVE_WINDOW, g_a.window_id, win_x(), win_y(), on_a_moved);
}

/* ---- what the windows hear ---- */

static void on_click(ui_context_t* ctx, int32_t id, int32_t x, int32_t y, uint32_t button,
                     uint32_t gesture, void* user) {
    (void)ctx;
    (void)id;
    (void)x;
    (void)y;
    if (gesture != GFX_POINTER_GESTURE_CLICK || button != GFX_POINTER_BUTTON_LEFT)
        return;
    const int is_b = user == &g_b;
    printf("[test] spaces click %s\n", is_b ? "B" : "A");
    switch (g_phase) {
    case PHASE_CLICK_B1:
        if (is_b)
            g_phase = PHASE_CLICK_A;
        break;
    case PHASE_CLICK_A:
        if (!is_b)
            g_phase = PHASE_CLICK_B2;
        break;
    case PHASE_CLICK_B2:
        if (is_b) {
            g_phase = PHASE_FINISHING;
            (void)send(GFX_IPC_SET_WINDOW_FLAGS,
                       g_b.window_id,
                       (int32_t)GFX_WINDOW_FLAG_GRAB_SPACE_KEYS,
                       0,
                       on_grab_set);
        }
        break;
    case PHASE_CLICK_FULLSCREEN:
        if (is_b) {
            g_phase = PHASE_WAIT_WITH_BAR;
            (void)send(GFX_IPC_SET_WINDOW_FLAGS,
                       g_b.window_id,
                       (int32_t)GFX_WINDOW_FLAG_FULLSCREEN_WITH_BAR,
                       0,
                       on_flags_set);
        }
        break;
    case PHASE_CLICK_B3:
        if (is_b) {
            g_phase = PHASE_WAIT_MAXIMIZED;
            printf("[test] spaces maximize %d %d\n",
                   (int)(win_x() + CHROME_BORDER * 2 + WIN_W - MAX_BUTTON_FROM_RIGHT +
                         MAX_BUTTON_SZ / 2),
                   (int)(win_y() + CHROME_TITLE_H / 2));
        }
        break;
    default:
        break;
    }
}

static void on_key(ui_context_t* ctx, int32_t id, uint32_t key, uint32_t flags, void* user) {
    (void)ctx;
    (void)id;
    if (user != &g_b || ui_key_scancode(key) != SCANCODE_LEFT ||
        (flags & (UI_KEY_FLAG_DOWN | UI_KEY_FLAG_CTRL | UI_KEY_FLAG_EXTENDED)) !=
            (UI_KEY_FLAG_DOWN | UI_KEY_FLAG_CTRL | UI_KEY_FLAG_EXTENDED))
        return;
    printf("[test] spaces key B ctrl-left\n");
    if (g_phase == PHASE_GRAB_KEY) {
        g_phase = PHASE_FINISHING;
        (void)send(GFX_IPC_SET_WINDOW_FLAGS, g_b.window_id, 0, 0, on_grab_dropped);
    }
}

static void on_spaces(ui_context_t* ctx, int32_t active, int32_t count, void* user) {
    (void)ctx;
    (void)user;
    printf("[test] spaces event %d %d\n", (int)active, (int)count);
}

/* B's size reaches what a step asked for through the RESIZE event libui
 * handles; the main loop looks after every pass. */
static void watch_b_size(void) {
    switch (g_phase) {
    case PHASE_WAIT_FULLSCREEN:
        if (g_b.width == g_display_w && g_b.height == g_display_h) {
            g_phase = PHASE_FINISHING;
            (void)send(GFX_IPC_SPACE_INFO, 0, 0, 0, on_fullscreen_info);
        }
        break;
    case PHASE_WAIT_WITH_BAR:
        if (g_b.width == g_display_w && g_b.height > 0 && g_b.height < g_display_h) {
            printf("[test] spaces with bar %dx%d\n", (int)g_b.width, (int)g_b.height);
            g_phase = PHASE_WAIT_RESTORED;
            (void)send(GFX_IPC_SET_WINDOW_FLAGS, g_b.window_id, 0, 0, on_flags_set);
        }
        break;
    case PHASE_WAIT_RESTORED:
        if (g_b.width == WIN_W && g_b.height == WIN_H) {
            g_phase = PHASE_FINISHING;
            (void)send(GFX_IPC_SPACE_INFO, 0, 0, 0, on_restored_info);
        }
        break;
    case PHASE_WAIT_MAXIMIZED:
        if (g_b.width == g_display_w - CHROME_BORDER * 2) {
            printf("[test] spaces maximized %dx%d\n", (int)g_b.width, (int)g_b.height);
            g_phase = PHASE_FINISHING;
            (void)send(GFX_IPC_SPACE_REMOVE, g_b_space, 0, 0, on_removed);
        }
        break;
    default:
        break;
    }
}

static void on_paint(ui_context_t* ctx, int32_t id, ui_rect_t bounds, ui_rect_t clip, void* user) {
    (void)id;
    ui_canvas_fill(ctx,
                   bounds.x,
                   bounds.y,
                   bounds.w,
                   bounds.h,
                   user == &g_b ? 0xFF705030u : 0xFF305070u,
                   clip);
}

static void on_ready(ui_context_t* ctx, int32_t status, void* user) {
    (void)user;
    if (status != WASMOS_ERR_NONE) {
        fail(ctx == &g_b ? "open B" : ctx == &g_a ? "open A" : "open S", status);
        return;
    }
    if (ctx == &g_b) {
        (void)send(GFX_IPC_MOVE_WINDOW, g_b.window_id, win_x(), win_y(), on_b_moved);
        return;
    }
    if (ctx == &g_s)
        ui_window_on_spaces(ctx, on_spaces, NULL);
    if (g_unprivileged) {
        (void)send(GFX_IPC_SPACE_INFO, 0, 0, 0, on_u_info);
        return;
    }
    if (++g_ready == 2)
        (void)send(GFX_IPC_GET_DISPLAY_INFO, 0, 0, 0, on_display);
}

/* One canvas filling the window's content, its height following the window. */
static void window_fill(ui_context_t* ctx, int32_t h) {
    ui_component_t* root = ui_component_by_id(ctx, ctx->root_id);
    if (root)
        root->padding_px = 0;
    const int32_t canvas = ui_component_create_canvas(ctx);
    ui_component_t* c = ui_component_by_id(ctx, canvas);
    if (c)
        c->preferred_h = h;
    (void)ui_component_set_canvas(ctx, canvas, on_paint, on_key, ctx);
    (void)ui_component_set_canvas_pointer(ctx, canvas, on_click);
    (void)ui_component_append_child(ctx, ctx->root_id, canvas);
}

int main(int argc, char** argv) {
    const int32_t proc_ep = wasmos_startup_arg(0);
    g_unprivileged = argc > 1 && strcmp(argv[1], "refused") == 0;
    if (ui_app_init(&g_app, proc_ep) != 0) {
        printf("[test] spaces failed: init (%d)\n", (int)WASMOS_NOMEM);
        return 1;
    }
    if (g_unprivileged) {
        if (ui_app_open(&g_app, &g_a, WIN_W, WIN_H, 0, on_ready, NULL) != 0) {
            printf("[test] spaces failed: open (%d)\n", (int)WASMOS_NOMEM);
            return 1;
        }
        window_fill(&g_a, WIN_H);
    } else {
        if (ui_app_open(&g_app,
                        &g_s,
                        16,
                        16,
                        GFX_WINDOW_FLAG_ALL_SPACES | GFX_WINDOW_FLAG_INVISIBLE |
                            GFX_WINDOW_FLAG_NO_TASK_LIST,
                        on_ready,
                        NULL) != 0 ||
            ui_app_open(&g_app, &g_a, WIN_W, WIN_H, 0, on_ready, NULL) != 0) {
            printf("[test] spaces failed: open (%d)\n", (int)WASMOS_NOMEM);
            return 1;
        }
        window_fill(&g_a, WIN_H);
    }
    const int32_t started = wasmos_sched_ticks();
    while (!g_done && !g_failed) {
        (void)wasmos_ipc_select_wait_timeout(g_app.loop.select_id, 100);
        if (ui_app_pump(&g_app) != 0) {
            fail("repaint", WASMOS_ERR_GFX_IO);
            break;
        }
        watch_b_size();
        if (g_a.close_requested || g_b.close_requested) {
            fail("a window closed", WASMOS_PEER_GONE);
            break;
        }
        if (wasmos_sched_ticks() - started > GIVE_UP_TICKS) {
            fail("did not finish", WASMOS_TIMEOUT);
            break;
        }
    }
    if (g_b.window_id > 0)
        ui_destroy(&g_b);
    ui_destroy(&g_a);
    if (!g_unprivileged)
        ui_destroy(&g_s);
    return g_failed ? 1 : 0;
}
