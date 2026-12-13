/* desktop_layer - exercise GFX_WINDOW_FLAG_BOTTOM, the compositor's desktop
 * layer (docs/architecture/20-graphics-framebuffer-and-compositor.md).
 *
 * Two windows on one libui app: D, opened BOTTOM | NO_CHROME, and N, an
 * ordinary window. Each is one canvas whose pointer callback reports the left
 * clicks it hears. Once both are up the probe places them in the display's
 * lower-right corner, N overlapping D, and checks the requests:
 *
 *   refuses   BOTTOM with TOPMOST, and BOTTOM with SYSTEM_MODAL, are
 *             GFX.INVALID (the layers exclude each other)
 *   focusable FOCUS_WINDOW on D succeeds
 *
 * and prints where the test is to click:
 *
 *     [test] desktop layer ready overlap <x> <y> only <x> <y>
 *
 * `overlap` lies in both windows' content, `only` in D's alone. The test
 * clicks overlap, only, overlap: N must hear the first and the last -- D lies
 * below N although D was focused and then clicked, neither of which raises a
 * BOTTOM window -- and D the middle one. Each click prints
 *
 *     [test] desktop layer click N|D
 *
 * and once N heard two and D one, `[test] desktop layer done` ends the run.
 * A step that fails prints `[test] desktop layer failed: <step> (<code>)`. */
#include <stdint.h>

#include "stdio.h"
#include "wasmos/api.h"
#include "wasmos/gfx_ipc.h"
#include "wasmos/libsys.h"
#include "wasmos/libui.h"
#include "wasmos/startup.h"

/* D and N's content sizes, and where they go: D's top-left at (W - D_RIGHT,
 * H - D_BOTTOM), N's (outer) top-left at (W - N_RIGHT, H - N_BOTTOM). */
#define D_W 240
#define D_H 160
#define N_W 140
#define N_H 80
#define D_RIGHT 320
#define D_BOTTOM 240
#define N_RIGHT 220
#define N_BOTTOM 200

/* The run gives up after this long without its clicks (scheduler ticks). */
#define GIVE_UP_TICKS (120 * WASMOS_SCHED_TICK_HZ)

static ui_app_t g_app;
static ui_context_t g_d, g_n;
static int g_ready;
static int g_failed, g_done;
static int g_clicks_d, g_clicks_n;
static int32_t g_display_w, g_display_h;

static void fail(const char* step, int32_t code) {
    printf("[test] desktop layer failed: %s (%d)\n", step, (int)code);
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
                               g_n.gfx_endpoint,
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

/* ---- the steps, each the continuation of the previous answer ---- */

static void on_focused(void* user, const wasmos_ipc_message_t* reply) {
    (void)user;
    if (answer(reply) != WASMOS_ERR_NONE) {
        fail("focus D", answer(reply));
        return;
    }
    printf("[test] desktop layer focusable\n");
    /* Each well inside its region, so a few pixels of pointer drift land in it:
     * the overlap's middle, and the middle of the strip of D left of N. */
    const int32_t ox = g_display_w - N_RIGHT + 70, oy = g_display_h - N_BOTTOM + 60;
    const int32_t sx = g_display_w - (D_RIGHT + N_RIGHT) / 2, sy = g_display_h - D_BOTTOM + 80;
    printf("[test] desktop layer ready overlap %d %d only %d %d\n",
           (int)ox,
           (int)oy,
           (int)sx,
           (int)sy);
}

static void on_modal_refused(void* user, const wasmos_ipc_message_t* reply) {
    (void)user;
    if (answer(reply) != WASMOS_ERR_GFX_INVALID) {
        fail("BOTTOM with SYSTEM_MODAL was not refused INVALID", answer(reply));
        return;
    }
    printf("[test] desktop layer refuses modal\n");
    (void)send(GFX_IPC_FOCUS_WINDOW, g_d.window_id, 0, 0, on_focused);
}

static void on_topmost_refused(void* user, const wasmos_ipc_message_t* reply) {
    (void)user;
    if (answer(reply) != WASMOS_ERR_GFX_INVALID) {
        fail("BOTTOM with TOPMOST was not refused INVALID", answer(reply));
        return;
    }
    printf("[test] desktop layer refuses topmost\n");
    (void)send(GFX_IPC_SET_WINDOW_FLAGS,
               g_d.window_id,
               (int32_t)(GFX_WINDOW_FLAG_BOTTOM | GFX_WINDOW_FLAG_SYSTEM_MODAL |
                         GFX_WINDOW_FLAG_NO_CHROME),
               0,
               on_modal_refused);
}

static void on_n_moved(void* user, const wasmos_ipc_message_t* reply) {
    (void)user;
    if (answer(reply) != WASMOS_ERR_NONE) {
        fail("move N", answer(reply));
        return;
    }
    (void)send(
        GFX_IPC_SET_WINDOW_FLAGS,
        g_d.window_id,
        (int32_t)(GFX_WINDOW_FLAG_BOTTOM | GFX_WINDOW_FLAG_TOPMOST | GFX_WINDOW_FLAG_NO_CHROME),
        0,
        on_topmost_refused);
}

static void on_d_moved(void* user, const wasmos_ipc_message_t* reply) {
    (void)user;
    if (answer(reply) != WASMOS_ERR_NONE) {
        fail("move D", answer(reply));
        return;
    }
    (void)send(GFX_IPC_MOVE_WINDOW,
               g_n.window_id,
               g_display_w - N_RIGHT,
               g_display_h - N_BOTTOM,
               on_n_moved);
}

static void on_display(void* user, const wasmos_ipc_message_t* reply) {
    (void)user;
    if (answer(reply) != WASMOS_ERR_NONE || reply->arg1 < D_RIGHT || reply->arg2 < D_BOTTOM) {
        fail("display info", answer(reply));
        return;
    }
    g_display_w = reply->arg1;
    g_display_h = reply->arg2;
    (void)send(GFX_IPC_MOVE_WINDOW,
               g_d.window_id,
               g_display_w - D_RIGHT,
               g_display_h - D_BOTTOM,
               on_d_moved);
}

/* ---- the windows ---- */

static void on_click(ui_context_t* ctx, int32_t id, int32_t x, int32_t y, uint32_t button,
                     uint32_t gesture, void* user) {
    (void)ctx;
    (void)id;
    (void)x;
    (void)y;
    if (gesture != GFX_POINTER_GESTURE_CLICK || button != GFX_POINTER_BUTTON_LEFT)
        return;
    const int is_d = user == &g_d;
    printf("[test] desktop layer click %s\n", is_d ? "D" : "N");
    if (is_d)
        g_clicks_d++;
    else
        g_clicks_n++;
    if (g_clicks_d == 1 && g_clicks_n == 2) {
        printf("[test] desktop layer done\n");
        g_done = 1;
    }
}

static void on_paint(ui_context_t* ctx, int32_t id, ui_rect_t bounds, ui_rect_t clip, void* user) {
    (void)id;
    ui_canvas_fill(ctx,
                   bounds.x,
                   bounds.y,
                   bounds.w,
                   bounds.h,
                   user == &g_d ? 0xFF305070u : 0xFF705030u,
                   clip);
}

static void on_ready(ui_context_t* ctx, int32_t status, void* user) {
    (void)user;
    if (status != WASMOS_ERR_NONE) {
        fail(ctx == &g_d ? "open D" : "open N", status);
        return;
    }
    if (++g_ready == 2)
        (void)send(GFX_IPC_GET_DISPLAY_INFO, 0, 0, 0, on_display);
}

/* One canvas filling the window's content. */
static void window_fill(ui_context_t* ctx, int32_t h) {
    ui_component_t* root = ui_component_by_id(ctx, ctx->root_id);
    if (root)
        root->padding_px = 0;
    const int32_t canvas = ui_component_create_canvas(ctx);
    ui_component_t* c = ui_component_by_id(ctx, canvas);
    if (c)
        c->preferred_h = h;
    (void)ui_component_set_canvas(ctx, canvas, on_paint, NULL, ctx);
    (void)ui_component_set_canvas_pointer(ctx, canvas, on_click);
    (void)ui_component_append_child(ctx, ctx->root_id, canvas);
}

int main(void) {
    const int32_t proc_ep = wasmos_startup_arg(0);
    if (ui_app_init(&g_app, proc_ep) != 0 ||
        ui_app_open(&g_app,
                    &g_d,
                    D_W,
                    D_H,
                    GFX_WINDOW_FLAG_BOTTOM | GFX_WINDOW_FLAG_NO_CHROME,
                    on_ready,
                    NULL) != 0 ||
        ui_app_open(&g_app, &g_n, N_W, N_H, 0, on_ready, NULL) != 0) {
        printf("[test] desktop layer failed: open (%d)\n", (int)WASMOS_NOMEM);
        return 1;
    }
    window_fill(&g_d, D_H);
    window_fill(&g_n, N_H);
    const int32_t started = wasmos_sched_ticks();
    while (!g_done && !g_failed) {
        (void)wasmos_ipc_select_wait_timeout(g_app.loop.select_id, 100);
        if (ui_app_pump(&g_app) != 0) {
            fail("repaint", WASMOS_ERR_GFX_IO);
            break;
        }
        if (g_d.close_requested || g_n.close_requested) {
            fail("a window closed", WASMOS_PEER_GONE);
            break;
        }
        if (wasmos_sched_ticks() - started > GIVE_UP_TICKS) {
            fail("no clicks", WASMOS_TIMEOUT);
            break;
        }
    }
    ui_destroy(&g_n);
    ui_destroy(&g_d);
    return g_failed ? 1 : 0;
}
