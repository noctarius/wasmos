/* window_resize_churn - a libui window resized again and again keeps its linear
 * memory.
 *
 * The window resizes itself: ROUNDS times it asks the compositor for a new size
 * (GFX_IPC_RESIZE_WINDOW), alternating between two. The compositor answers
 * with GFX_EVENT_RESIZE, the event a drag of the resize grip ends in, and
 * libui runs the exchange it runs for every resize: GET_SURFACE_SPEC, a new
 * pair of surfaces mapped into this app's linear memory and attached, a
 * repaint, and the old pair detached, unmapped and released once the present
 * is answered. A round is complete when the window has the size asked for, no
 * exchange is in flight and no retired surface is left. Each round prints
 *
 *     [test] resize churn round <n> <w>x<h> back <offset> front <offset>
 *
 * and the end of the run prints the lowest window offset and the highest
 * window end any round saw:
 *
 *     [test] resize churn span <lowest> <highest end> rounds <n>
 *
 * With unmapped windows reused, the span stays within the two pairs live
 * during an exchange whatever ROUNDS is. Without reuse each pair lands above
 * the last until a map fails; the window then keeps its old size and the run
 * stops short of ROUNDS.
 *
 * Every step is a request on the window's loop answered by a message, so the
 * loop parks between them and the run needs no timer.
 *
 * Regression: #418 -- placement never reused an unmapped window's range, so a
 * resizing libui window (the graphical terminal) climbed its linear memory
 * until mapping failed. */
#include <stdint.h>

#include "stdio.h"
#include "wasmos/api.h"
#include "wasmos/gfx_ipc.h"
#include "wasmos/libsys.h"
#include "wasmos/libui.h"
#include "wasmos/startup.h"

#define ROUNDS 32

/* The two sizes the window alternates between; it opens at the first. */
static const int32_t SIZES[2][2] = {{360, 240}, {480, 320}};

static ui_context_t g_ui;
static int32_t g_round;
static int32_t g_pending; /* a resize was asked for and its round is not complete */
static int32_t g_want_w, g_want_h;
static int32_t g_done;
static uint32_t g_lowest = 0xFFFFFFFFu;
static uint32_t g_highest_end;

static void on_resize_answer(void* user, const wasmos_ipc_message_t* reply) {
    (void)user;
    const int32_t status = ui_gfx_status(reply);
    if (status != WASMOS_ERR_NONE) {
        printf("[test] resize churn resize refused: %s\n",
               wasmos_error_code_name((wasmos_error_code_t)status));
        g_ui.close_requested = 1;
    }
}

/* Record where one mapped surface of the current pair lies. */
static void note_window(const uint8_t* base) {
    if (base == NULL)
        return;
    const uint32_t start = (uint32_t)(uintptr_t)base;
    const uint32_t end = start + (uint32_t)(g_ui.stride_bytes * g_ui.height);
    if (start < g_lowest)
        g_lowest = start;
    if (end > g_highest_end)
        g_highest_end = end;
}

/* Called after every drained batch of messages: complete the round in flight,
 * then ask for the next size, or end the run. */
static void churn_step(void) {
    if (g_done || g_ui.open_step != UI_OPEN_READY)
        return;
    if (g_pending) {
        if (g_ui.surface_busy || g_ui.retiring != NULL || g_ui.width != g_want_w ||
            g_ui.height != g_want_h)
            return;
        note_window(g_ui.mapped_base);
        note_window(g_ui.front_mapped);
        printf("[test] resize churn round %d %dx%d back %u front %u\n",
               (int)g_round,
               (int)g_ui.width,
               (int)g_ui.height,
               (unsigned)(uintptr_t)g_ui.mapped_base,
               (unsigned)(uintptr_t)g_ui.front_mapped);
        g_pending = 0;
        ++g_round;
    }
    if (g_round == ROUNDS) {
        printf("[test] resize churn span %u %u rounds %d\n",
               (unsigned)g_lowest,
               (unsigned)g_highest_end,
               (int)g_round);
        g_done = 1;
        g_ui.close_requested = 1;
        return;
    }
    const int32_t* size = SIZES[(g_round + 1) % 2];
    g_want_w = size[0];
    g_want_h = size[1];
    g_pending = 1;
    if (ui_gfx_request(&g_ui,
                       GFX_IPC_RESIZE_WINDOW,
                       g_ui.window_id,
                       g_want_w,
                       g_want_h,
                       0,
                       on_resize_answer) != 0) {
        puts("[test] resize churn resize could not be sent");
        g_ui.close_requested = 1;
    }
}

static void on_ready(ui_context_t* ctx, int32_t status, void* user) {
    (void)ctx;
    (void)user;
    if (status != WASMOS_ERR_NONE) {
        printf("[test] resize churn window failed: %s\n",
               wasmos_error_code_name((wasmos_error_code_t)status));
        return;
    }
    note_window(g_ui.mapped_base);
    note_window(g_ui.front_mapped);
    puts("[test] resize churn window ready");
}

int main(void) {
    const int32_t proc_ep = (int32_t)(uint32_t)wasmos_startup_arg(0);
    if (ui_open(&g_ui, proc_ep, SIZES[0][0], SIZES[0][1], on_ready, NULL) != 0) {
        puts("[test] resize churn window could not be opened");
        return 1;
    }
    while (!g_ui.close_requested) {
        if (ui_loop_drain(&g_ui) != 0)
            break;
        churn_step();
        if (g_ui.close_requested)
            break;
        (void)wasmos_sys_event_loop_poll(ui_loop(&g_ui), 64);
    }
    /* close_requested is set: ui_run destroys the window and releases its
     * surfaces without entering its own loop. */
    const int32_t rc = ui_run(&g_ui);
    ui_destroy(&g_ui);
    return g_done && rc == 0 ? 0 : 1;
}
