/* surface_revoke - a native service's borrowed mapping ends with its borrow.
 *
 * gfx_compositor is a native service: it maps every window surface an app
 * lends it with nd_xfer_buffer_map_borrowed and composites out of that
 * mapping. When the app releases the surface while the compositor still maps
 * it, the release revokes the borrow, and the compositor must stop reaching the
 * surface's frames: they go back to the allocator. Its mapping then shows
 * zeroed frames until the compositor unmaps it.
 *
 * The app attaches a surface filled with one distinctive colour, presents it,
 * raises it and prints "shown" (the harness checks the colour is on screen).
 * Then it releases the buffer WITHOUT detaching it -- what a crashing or
 * misbehaving app does -- raises the window again so the compositor repaints
 * out of its mapping, and prints "refocused" (the colour must be gone). The window stays up until
 * the harness has looked.
 *
 * Every request goes through the libsys event loop: nothing here sends and
 * then blocks on its own reply. */
#include <stdint.h>

#include "stdio.h"
#include "string.h"
#include "wasmos/api.h"
#include "wasmos/gfx_ipc.h"
#include "wasmos/ipc.h"
#include "wasmos/libsys.h"
#include "wasmos/startup.h"
#include "wasmos_driver_abi.h"

#define WIN_W 96
#define WIN_H 64
#define WIN_X 200
#define WIN_Y 150

/* The surface colour, 0xAARRGGBB: a green no window decoration uses. */
#define FILL_PIXEL 0xFF1EE5A0u

/* How long the window stays up after each step, so the harness can take a
 * screendump before the next one. */
#define HOLD_MS 4000
#define LINGER_MS 30000

static wasmos_sys_event_loop_t g_loop;
static int32_t g_proc_ep;
static int32_t g_ep;
static int32_t g_gfx_ep;
static int32_t g_window;
static int32_t g_stride;
static int32_t g_size;
static int32_t g_bid;
static volatile int g_step;
static volatile int g_failed;

static void say(const char* line) {
    putsn(line, (int32_t)strlen(line));
}

static void fail(const char* what, int32_t value) {
    printf("[surface-revoke] %s failed %d\n", what, (int)value);
    g_failed = 1;
}

static int32_t gfx(int32_t opcode, int32_t a0, int32_t a1, int32_t a2,
                   void (*cb)(void*, const wasmos_ipc_message_t*)) {
    return wasmos_sys_intent_send(&g_loop, g_gfx_ep, g_ep, opcode, a0, a1, a2, 0, cb, 0, 0);
}

static int ok(const wasmos_ipc_message_t* msg) {
    return msg && msg->type == GFX_IPC_RESP && msg->arg0 == WASMOS_ERR_NONE;
}

static void on_focused(void* user, const wasmos_ipc_message_t* msg) {
    (void)user;
    if (!ok(msg)) {
        fail("focus", msg ? msg->arg0 : -1);
        return;
    }
    g_step++;
}

/* Raising and focusing the window repaints the whole screen, which composites
 * the window out of the compositor's mapping of its surface. */
static int32_t refocus(void) {
    return gfx(GFX_IPC_FOCUS_WINDOW, g_window, 0, 0, on_focused);
}

static void on_presented(void* user, const wasmos_ipc_message_t* msg) {
    (void)user;
    if (!ok(msg)) {
        fail("present", msg ? msg->arg0 : -1);
        return;
    }
    if (refocus() != 0) {
        fail("focus send", -1);
    }
}

static void on_attached(void* user, const wasmos_ipc_message_t* msg) {
    (void)user;
    if (!ok(msg)) {
        fail("attach", msg ? msg->arg0 : -1);
        return;
    }
    if (gfx(GFX_IPC_PRESENT_WINDOW, g_window, g_bid, 0, on_presented) != 0) {
        fail("present send", -1);
    }
}

static void on_spec(void* user, const wasmos_ipc_message_t* msg) {
    (void)user;
    if (!ok(msg)) {
        fail("spec", msg ? msg->arg0 : -1);
        return;
    }
    g_stride = msg->arg1;
    g_size = msg->arg2;
    g_bid = wasmos_xfer_buffer_acquire(g_size);
    if (g_bid <= 0) {
        fail("acquire", g_bid);
        return;
    }
    int32_t off = wasmos_xfer_buffer_map(g_bid);
    if (off < 0) {
        fail("map", off);
        return;
    }
    for (int32_t y = 0; y < WIN_H; ++y) {
        uint32_t* row = addr_cast(uint32_t*, off + y * g_stride);
        for (int32_t x = 0; x < WIN_W; ++x) {
            row[x] = FILL_PIXEL;
        }
    }
    int32_t borrow = wasmos_xfer_buffer_borrow(g_gfx_ep, g_bid, WASMOS_BUFFER_GRANT_READ);
    if (borrow <= 0) {
        fail("borrow", borrow);
        return;
    }
    if (gfx(GFX_IPC_ATTACH_SURFACE, g_window, g_bid, borrow, on_attached) != 0) {
        fail("attach send", -1);
    }
}

static void on_placed(void* user, const wasmos_ipc_message_t* msg) {
    (void)user;
    if (!ok(msg)) {
        fail("move", msg ? msg->arg0 : -1);
        return;
    }
    if (gfx(GFX_IPC_GET_SURFACE_SPEC, g_window, 0, 0, on_spec) != 0) {
        fail("spec send", -1);
    }
}

static void on_created(void* user, const wasmos_ipc_message_t* msg) {
    (void)user;
    if (!ok(msg) || msg->arg1 <= 0) {
        fail("create", msg ? msg->arg0 : -1);
        return;
    }
    g_window = msg->arg1;
    /* Placed before the surface is attached: a move resets the window's
     * current surface, like a resize. */
    if (gfx(GFX_IPC_MOVE_WINDOW, g_window, WIN_X, WIN_Y, on_placed) != 0) {
        fail("move send", -1);
    }
}

static void on_lookup(void* user, const wasmos_ipc_message_t* msg) {
    (void)user;
    if (!msg || msg->type != SVC_IPC_LOOKUP_RESP || (uint32_t)msg->arg0 == 0xFFFFFFFFu) {
        fail("gfx lookup", msg ? msg->arg0 : -1);
        return;
    }
    g_gfx_ep = msg->arg0;
    if (gfx(GFX_IPC_CREATE_WINDOW, WIN_W, WIN_H, 0, on_created) != 0) {
        fail("create send", -1);
    }
}

/* One poll parks at most POLL_MS (the loop's poll_timeout_ms), so these loops
 * count time in polls. A poll that delivered messages returned early; the
 * count then runs ahead of the clock, which only makes the waits shorter. */
#define POLL_MS 50

/* Run the loop until `step` is reached, a request failed, or `ms` passed. */
static void run_until(int step, int32_t ms) {
    for (int32_t waited = 0; waited < ms && g_step < step && !g_failed; waited += POLL_MS) {
        (void)wasmos_sys_event_loop_poll(&g_loop, 8);
    }
}

/* Keep answering the loop for `ms` (the window must stay up meanwhile). */
static void hold(int32_t ms) {
    for (int32_t waited = 0; waited < ms; waited += POLL_MS) {
        (void)wasmos_sys_event_loop_poll(&g_loop, 8);
    }
}

int main(int argc, char** argv) {
    (void)argc;
    (void)argv;
    g_proc_ep = wasmos_startup_arg(0);
    g_ep = wasmos_ipc_create_endpoint();
    if (g_proc_ep <= 0 || g_ep < 0) {
        say("[surface-revoke] no endpoints\n");
        return 1;
    }
    wasmos_sys_event_loop_init(&g_loop, g_ep, 0x100);
    g_loop.poll_timeout_ms = POLL_MS;
    int32_t name[4];
    wasmos_ipc_pack_name16("gfx", name);
    if (wasmos_sys_intent_send(&g_loop,
                               g_proc_ep,
                               g_ep,
                               SVC_IPC_LOOKUP_REQ,
                               name[0],
                               name[1],
                               name[2],
                               name[3],
                               on_lookup,
                               0,
                               0) != 0) {
        say("[surface-revoke] lookup send failed\n");
        return 1;
    }
    run_until(1, 60000);
    if (g_step < 1) {
        say("[surface-revoke] never shown\n");
        return 1;
    }
    say("[surface-revoke] shown\n");
    hold(HOLD_MS);

    /* The release revokes the compositor's borrow; no detach comes first. */
    int32_t rc = wasmos_xfer_buffer_release(g_bid);
    printf("[surface-revoke] released rc=%d\n", (int)rc);
    if (refocus() != 0) {
        say("[surface-revoke] refocus send failed\n");
        return 1;
    }
    run_until(2, 10000);
    say(g_step >= 2 ? "[surface-revoke] refocused\n" : "[surface-revoke] refocus failed\n");
    hold(LINGER_MS);
    say("[surface-revoke] done\n");
    return 0;
}
