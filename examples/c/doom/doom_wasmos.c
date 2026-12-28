/* doom_wasmos.c - the WASMOS platform layer of doomgeneric (libs/doomgeneric).
 *
 * doomgeneric is the portable Doom engine; a port supplies the six DG_*
 * functions declared in doomgeneric.h and a main() that drives
 * doomgeneric_Tick(). This file is that port, and the only WASMOS-specific code
 * the game has: the subtree is built unmodified.
 *
 * Everything the app asks of another process is an event-loop intent on one
 * endpoint (docs/architecture/32-coroutines-futures-promises.md, "IPC
 * Integration"); nothing here waits on a reply. Bring-up is a chain of intents,
 * each started by the previous one's reply:
 *
 *   await "gfx" -> CREATE_WINDOW -> GET_SURFACE_SPEC -> acquire, borrow READ,
 *   map -> ATTACH_SURFACE -> ready
 *
 * and, in parallel, an FS_IPC_CHDIR_REQ into the game directory, so the IWAD,
 * the config file and the savegames resolve there: fs-manager keeps one
 * working directory per process, so libc's own file requests see it too.
 *
 * Sound effects are doom_sound.c, on the same loop (doom_port.h).
 *
 * Doom's loop is synchronous: doomgeneric_Tick() runs game tics and draws a
 * frame, and while it waits for the next tic it calls DG_SleepMs. The loop is
 * pumped from both places. Its select set is taken away from it at init, which
 * makes wasmos_sys_event_loop_poll a non-blocking drain; DG_SleepMs parks on
 * that select set itself, bounded by the requested sleep, and a tick that never
 * sleeps (a frame slower than a tic) still drains the loop once per tick.
 *
 * The surface is the app's: it acquires it, lends it READ to the compositor
 * and releases it (docs/architecture/12-dma-transfers.md). A frame is copied in
 * only while no PRESENT is outstanding, so the compositor never composites a
 * half-written frame; a frame finished while one is in flight is dropped.
 *
 * Every change of the window's extent or position, the app's own request or
 * the compositor's (maximize, a drag of the resize grip), retires the attached
 * surface: GFX_EVENT_RESIZE announces it. The answer is a new surface at the
 * new spec; nothing is presented until it is attached. The old one is detached
 * and released only after a frame was presented into the new one, because a
 * grip resize leaves it the window's current buffer until then. Doom renders 640x400 and the frame
 * is scaled into whatever extent the surface has, nearest-neighbour and at
 * Doom's 8:5 aspect, with black bars filling the rest.
 *
 * The window opens centred on the display. Fullscreen (Alt+Enter, the port's
 * own config file, -fullscreen and -window) is GFX_WINDOW_FLAG_FULLSCREEN:
 * the compositor gives the window a space of its own, without chrome or the
 * bar, at the display's size, and clearing the flag returns the window to its
 * space, position and size. The window holds GFX_WINDOW_FLAG_GRAB_SPACE_KEYS
 * throughout, so Ctrl+Left/Right -- turning while firing -- stay Doom's keys
 * instead of switching spaces.
 */
#include <stdint.h>

#include "doom_port.h"
#include "doom_sound.h"
#include "doomgeneric.h"
#include "doomkeys.h"
#include "g_game.h"
#include "i_system.h"
#include "m_argv.h"
#include "m_controls.h"

#include "stdio.h"
#include "stdlib.h"
#include "string.h"
#include "wasmos/api.h"
#include "wasmos/gfx_events.h"
#include "wasmos/gfx_ipc.h"
#include "wasmos/libsys.h"
#include "wasmos/startup.h"
#include "wasmos_driver_abi.h"

/* The directory the game data image provides (scripts/system/BUILD.py,
 * games.img, mounted at /games by the device-manager rules). */
#define DOOM_GAME_DIR "/games/doom"
/* DOOM_DEFAULT_IWAD is the file name the build chose (WASMOS_DOOM_IWAD, else
 * the configured WAD pack's; examples/c/BUILD.py), passed as -iwad when the
 * command line names none. Empty leaves the choice to Doom's own search of the
 * working directory, which is the game directory. */
#ifndef DOOM_DEFAULT_IWAD
#define DOOM_DEFAULT_IWAD ""
#endif
/* Doom's zone heap. doomgeneric defaults to 6 MiB, which the Freedoom maps
 * outgrow; linear memory is demand-committed, so asking for more costs nothing
 * until the zone actually uses it. */
#define DOOM_ZONE_MB "32"

/* How long bring-up waits for the compositor's name to be bound. */
#define DOOM_GFX_AWAIT_MS 15000
/* Attaches in a row a size change may refuse before Doom gives up: each
 * one reads the window's spec afresh, so only a window resized faster than a
 * round trip, for this many round trips, exhausts them. */
#define DOOM_REATTACH_RETRIES 8
/* Bound on a bring-up park, so the svc watch deadline is checked. */
#define DOOM_BRINGUP_PARK_MS 100
/* Messages handled per drain pass. */
#define DOOM_DRAIN_BUDGET 32
/* The window title the compositor accepts (gfx_ipc.h: 1..47 bytes). */
#define DOOM_TITLE_MAX 47

typedef enum {
    DOOM_GFX_AWAIT,
    DOOM_GFX_CREATE,
    DOOM_GFX_SPEC,
    DOOM_GFX_ATTACH,
    DOOM_GFX_READY,
    DOOM_GFX_FAILED,
} doom_gfx_phase_t;

/* A surface replaced by a re-attach. It may still be the window's current
 * buffer, so it is detached only once a frame has been presented into its
 * successor; detaching marks a DETACH in flight. */
struct doom_retired {
    int32_t surface_id;
    int detaching;
};

typedef struct {
    wasmos_sys_event_loop_t loop;
    wasmos_gfx_events_t events; /* pulls the window's events (wasmos/gfx_events.h) */
    wasmos_sys_svc_watch_set_t watches;
    wasmos_sys_svc_watch_t gfx_watch;
    int32_t endpoint;
    int32_t select_id; /* the loop's select set, parked on here, not by poll() */
    int32_t gfx_ep;

    doom_gfx_phase_t phase;
    int32_t window_id;
    int32_t surface_id;
    int32_t stride;
    int32_t surface_bytes;
    int32_t surface_w;
    int32_t surface_h;
    uint8_t* pixels;
    /* Where the 640x400 frame lands in the surface, and for each column of
     * that view the source column it samples (view_w entries). */
    int32_t view_x;
    int32_t view_y;
    int32_t view_w;
    int32_t view_h;
    uint16_t* view_src_x;
    int present_in_flight;
    int32_t present_surface_id;
    int present_error_reported;
    int announce_present; /* report the extent of the next presented frame */
    uint32_t frames_presented;

    /* The compositor retired the attached surface's window generation (a MOVE
     * or RESIZE): nothing is presented until a new surface is attached. */
    int surface_stale;
    int reattach_in_flight;
    /* Attaches refused in a row because the window outgrew the surface
     * before it arrived (GFX.INVALID); reset by a successful one. */
    int reattach_refusals;
    /* Surfaces replaced by a re-attach and not yet released, oldest first
     * (retired_count of retired_cap entries; see doom_retired_detach). */
    struct doom_retired* retired;
    uint32_t retired_count;
    uint32_t retired_cap;
    /* The new surface while its ATTACH is outstanding. */
    int32_t next_surface_id;
    int32_t next_stride;
    int32_t next_surface_bytes;
    int32_t next_surface_w;
    int32_t next_surface_h;
    uint8_t* next_pixels;
    int32_t next_view_x;
    int32_t next_view_y;
    int32_t next_view_w;
    int32_t next_view_h;
    uint16_t* next_view_src_x;

    /* Fullscreen. fullscreen_cfg is the choice saved in DOOM_PORT_CONFIG; fullscreen is the mode
     * wanted for this run (the command line may override the saved one) and fullscreen_applied the
     * mode the window's flags were last set to, -1 before the first set. */
    int fullscreen_cfg;
    int fullscreen;
    int fullscreen_applied;
    int fullscreen_reported;
    int engine_started; /* config loaded: the wanted mode is meaningful */
    int mode_in_flight; /* a placement or SET_WINDOW_FLAGS request is unanswered */
    int placed;         /* the window was centred on the display (doom_place) */
    int mode_target;
    int alt_down;
    int enter_swallowed; /* the Enter of Alt+Enter is down: its release is the port's */

    /* The CHDIR request's path buffer; owned until its reply. */
    int32_t chdir_buffer;
    int chdir_done;
    int chdir_ok;

    /* The title request's buffer; owned until its reply. One at a time: a
     * title set while one is in flight replaces the pending text. */
    int32_t title_buffer;
    char pending_title[DOOM_TITLE_MAX + 1];
    int title_pending;

    int keylog; /* -keylog: echo every key Doom receives (tests/test_doom.py) */
    int quitting;
    int window_gone; /* DESTROY_WINDOW answered: the surface may be detached */
} doom_app_t;

static doom_app_t g_app;

/* ------------------------------------------------------------------ keys */

/* Keys as Doom sees them, queued by the event handler and drained by
 * DG_GetKey: (pressed << 8) | doom_key. A full queue drops the newest event; it
 * holds far more than one tic of typing. */
#define DOOM_KEY_QUEUE 64
static uint16_t g_keys[DOOM_KEY_QUEUE];
static uint32_t g_key_head;
static uint32_t g_key_tail;

/* The keys queued to Doom as pressed and not yet released, one bit per Doom
 * key code. A release reaches only the focused window, so these are the keys
 * Doom would keep holding if focus moved away mid-press (doom_release_held). */
static uint8_t g_held[256 / 8];

static void key_push(int pressed, unsigned char key) {
    uint32_t next = (g_key_tail + 1u) % DOOM_KEY_QUEUE;
    if (key == 0 || next == g_key_head) {
        return;
    }
    g_keys[g_key_tail] = (uint16_t)(((pressed ? 1u : 0u) << 8) | key);
    g_key_tail = next;
    if (pressed) {
        g_held[key / 8] |= (uint8_t)(1u << (key % 8));
    } else {
        g_held[key / 8] &= (uint8_t)~(1u << (key % 8));
    }
}

/* Raw set-1 scancode (the vt's decoder output, docs/architecture/19) to a Doom
 * key. Keys are mapped by POSITION, not by the character the active keymap
 * decoded: a press and its release must name the same key even when a
 * modifier changed in between, and Doom's bindings are positional anyway.
 *
 * A key is reported as itself (a letter as its character, Space as ' ', Ctrl
 * as KEY_RCTRL), never as an action: what a key does in play is the engine's
 * key_* binding (doom_bind_keys), consulted only by the game responder, so the
 * menu, save names and cheats still see the characters typed. */
static unsigned char doom_key_from_scancode(uint32_t scancode, int extended) {
    static const char row_top[] = "1234567890-="; /* 0x02..0x0D */
    static const char row_q[] = "qwertyuiop[]";   /* 0x10..0x1B */
    static const char row_a[] = "asdfghjkl;'`";   /* 0x1E..0x29 */
    static const char row_z[] = "\\zxcvbnm,./";   /* 0x2B..0x35 */

    switch (scancode) {
    case 0x48:
        return KEY_UPARROW;
    case 0x50:
        return KEY_DOWNARROW;
    case 0x4B:
        return KEY_LEFTARROW;
    case 0x4D:
        return KEY_RIGHTARROW;
    case 0x1D:
        return KEY_RCTRL; /* either Ctrl */
    case 0x38:
        return KEY_LALT; /* either Alt: strafe */
    case 0x1C:
        return KEY_ENTER;
    default:
        break;
    }
    if (extended) {
        switch (scancode) {
        case 0x47:
            return KEY_HOME;
        case 0x4F:
            return KEY_END;
        case 0x49:
            return KEY_PGUP;
        case 0x51:
            return KEY_PGDN;
        case 0x52:
            return KEY_INS;
        case 0x53:
            return KEY_DEL;
        default:
            return 0;
        }
    }
    switch (scancode) {
    case 0x01:
        return KEY_ESCAPE;
    case 0x0E:
        return KEY_BACKSPACE;
    case 0x0F:
        return KEY_TAB;
    case 0x2A:
    case 0x36:
        return KEY_RSHIFT; /* either Shift: run */
    case 0x39:
        return ' ';
    case 0x57:
        return KEY_F11;
    case 0x58:
        return KEY_F12;
    case 0x45:
        return KEY_PAUSE;
    default:
        break;
    }
    if (scancode >= 0x3B && scancode <= 0x44) {
        return (unsigned char)(KEY_F1 + (scancode - 0x3B));
    }
    if (scancode >= 0x02 && scancode <= 0x0D) {
        return (unsigned char)row_top[scancode - 0x02];
    }
    if (scancode >= 0x10 && scancode <= 0x1B) {
        return (unsigned char)row_q[scancode - 0x10];
    }
    if (scancode >= 0x1E && scancode <= 0x29) {
        return (unsigned char)row_a[scancode - 0x1E];
    }
    if (scancode >= 0x2B && scancode <= 0x35) {
        return (unsigned char)row_z[scancode - 0x2B];
    }
    return 0;
}

/* The play layout: W/S/A/D move and strafe, the left/right arrows turn, Space
 * fires, E uses, Shift runs, Alt held turns the arrows into strafes. These
 * replace the engine's 1993 defaults (arrows, Ctrl fire, Space use). This
 * doomgeneric build neither loads nor saves Doom's config file (m_config.c's
 * LoadDefaultCollection and SaveDefaultCollection are compiled out without
 * ORIGCODE), so these are the bindings every run plays with. Each action takes exactly one key
 * (G_BuildTiccmd), so the up/down arrows no longer move; they still drive the menus. */
static void doom_bind_keys(void) {
    key_up = 'w';
    key_down = 's';
    key_strafeleft = 'a';
    key_straferight = 'd';
    key_fire = ' ';
    key_use = 'e';
    key_speed = KEY_RSHIFT;
    key_strafe = KEY_RALT;
}

/* The play binding `key` triggers, for -keylog; NULL when it has none. */
static const char* doom_key_action(int key) {
    if (key == key_fire) {
        return "fire";
    }
    if (key == key_use) {
        return "use";
    }
    if (key == key_up) {
        return "forward";
    }
    if (key == key_down) {
        return "back";
    }
    if (key == key_strafeleft) {
        return "strafe-left";
    }
    if (key == key_straferight) {
        return "strafe-right";
    }
    if (key == key_left) {
        return "turn-left";
    }
    if (key == key_right) {
        return "turn-right";
    }
    if (key == key_speed) {
        return "run";
    }
    if (key == key_strafe) {
        return "strafe";
    }
    return NULL;
}

/* ----------------------------------------------------------- the event loop */

/* Each drain is a turn the game hands the loop: the OPL music renews its
 * render budget first (doom_sound.h), so a drain always returns to the game. */
static void doom_drain(void) {
    doom_opl_turn();
    while (wasmos_sys_event_loop_poll(&g_app.loop, DOOM_DRAIN_BUDGET) == DOOM_DRAIN_BUDGET) {
    }
}

/* Park until a message arrives or `ms` elapse, then drain: how bring-up and
 * shutdown wait for the compositor's replies. A failed wait is reported once
 * and then degrades to a drain, since the caller's own deadline still bounds
 * the loop. */
static void doom_park(uint32_t ms) {
    static int wait_failure_reported;
    if (ms > 0 && g_app.select_id > 0) {
        int32_t rc = wasmos_ipc_select_wait_timeout(g_app.select_id, (int32_t)ms);
        if (!wasmos_sys_wait_parked(rc) && !wait_failure_reported) {
            wait_failure_reported = 1;
            printf("[doom] select wait failed rc=%d\n", (int)rc);
        }
    }
    doom_drain();
}

static void doom_fail(const char* stage, int32_t status) {
    printf("[doom] %s failed status=%d\n", stage, (int)status);
    g_app.phase = DOOM_GFX_FAILED;
}

/* A gfx reply's verdict: GFX_IPC_RESP with WASMOS_ERR_NONE, or the packed
 * reason (also when the compositor answered with GFX_IPC_ERROR). */
static int32_t gfx_status(const wasmos_ipc_message_t* reply) {
    if (reply->type != GFX_IPC_RESP && reply->type != GFX_IPC_ERROR) {
        return WASMOS_ERR_GFX_INVALID;
    }
    return reply->arg0;
}

static int gfx_send(int32_t opcode, int32_t a0, int32_t a1, int32_t a2, int32_t a3,
                    void (*on_reply)(void*, const wasmos_ipc_message_t*), void* user) {
    return wasmos_sys_intent_send(
        &g_app.loop, g_app.gfx_ep, g_app.endpoint, opcode, a0, a1, a2, a3, on_reply, user, NULL);
}

/* ------------------------------------------------------------------ surfaces */

/* Acquire, lend READ and map a surface for a GET_SURFACE_SPEC reply (arg1 =
 * stride, arg2 = byte size, arg3 = (width << 16) | height) into the next_*
 * fields, and lay the view out in it: the largest 8:5 rectangle that fits,
 * centred, with its column map. The surface is filled opaque black, so the bars
 * around the view need no per-frame writes. READ is all the compositor needs:
 * it composites from the surface and never writes into it.
 *
 * Returns the borrow id, or -1 with the reason printed and nothing left
 * acquired; the caller fails bring-up. */
static int32_t doom_surface_prepare(const wasmos_ipc_message_t* reply) {
    int32_t stride = reply->arg1;
    int32_t bytes = reply->arg2;
    int32_t width = (int32_t)(((uint32_t)reply->arg3 >> 16) & 0xFFFFu);
    int32_t height = (int32_t)((uint32_t)reply->arg3 & 0xFFFFu);
    int32_t vw;
    int32_t vh;
    uint16_t* map;
    int32_t id;
    int32_t borrow;
    int32_t offset;

    if (width <= 0 || height <= 0 || stride < width * 4 || bytes / stride < height) {
        printf("[doom] surface spec %dx%d stride=%d bytes=%d unusable\n",
               (int)width,
               (int)height,
               (int)stride,
               (int)bytes);
        return -1;
    }
    if ((int64_t)width * DOOMGENERIC_RESY >= (int64_t)height * DOOMGENERIC_RESX) {
        vh = height;
        vw = (int32_t)((int64_t)height * DOOMGENERIC_RESX / DOOMGENERIC_RESY);
    } else {
        vw = width;
        vh = (int32_t)((int64_t)width * DOOMGENERIC_RESY / DOOMGENERIC_RESX);
    }
    vw = vw < 1 ? 1 : vw;
    vh = vh < 1 ? 1 : vh;
    map = (uint16_t*)malloc(sizeof(uint16_t) * (size_t)vw);
    if (!map) {
        printf("[doom] no memory for a %d-column view\n", (int)vw);
        return -1;
    }
    for (int32_t x = 0; x < vw; ++x) {
        map[x] = (uint16_t)((int64_t)x * DOOMGENERIC_RESX / vw);
    }

    id = wasmos_xfer_buffer_acquire(bytes);
    borrow = id > 0 ? wasmos_xfer_buffer_borrow(g_app.gfx_ep, id, WASMOS_BUFFER_GRANT_READ) : 0;
    offset = borrow > 0 ? wasmos_xfer_buffer_map(id) : -1;
    if (id <= 0 || borrow <= 0 || offset < 0) {
        printf("[doom] surface of %d bytes: acquire=%d borrow=%d map=%d\n",
               (int)bytes,
               (int)id,
               (int)borrow,
               (int)offset);
        if (id > 0) {
            (void)wasmos_xfer_buffer_release(id);
        }
        free(map);
        return -1;
    }
    for (int32_t y = 0; y < height; ++y) {
        uint32_t* row = addr_cast(uint32_t*, offset + y * stride);
        for (int32_t x = 0; x < width; ++x) {
            row[x] = 0xFF000000u;
        }
    }
    g_app.next_surface_id = id;
    g_app.next_stride = stride;
    g_app.next_surface_bytes = bytes;
    g_app.next_surface_w = width;
    g_app.next_surface_h = height;
    g_app.next_pixels = addr_cast(uint8_t*, offset);
    g_app.next_view_x = (width - vw) / 2;
    g_app.next_view_y = (height - vh) / 2;
    g_app.next_view_w = vw;
    g_app.next_view_h = vh;
    g_app.next_view_src_x = map;
    return borrow;
}

/* Give up a prepared surface the compositor never attached. */
static void doom_surface_drop_next(void) {
    if (g_app.next_surface_id > 0) {
        (void)wasmos_xfer_buffer_unmap(g_app.next_surface_id);
        (void)wasmos_xfer_buffer_release(g_app.next_surface_id);
    }
    free(g_app.next_view_src_x);
    g_app.next_view_src_x = NULL;
    g_app.next_surface_id = 0;
    g_app.next_pixels = NULL;
}

/* Make the attached next_* surface and its view current. */
static void doom_surface_commit(void) {
    free(g_app.view_src_x);
    g_app.view_src_x = g_app.next_view_src_x;
    g_app.view_x = g_app.next_view_x;
    g_app.view_y = g_app.next_view_y;
    g_app.view_w = g_app.next_view_w;
    g_app.view_h = g_app.next_view_h;
    g_app.surface_id = g_app.next_surface_id;
    g_app.stride = g_app.next_stride;
    g_app.surface_bytes = g_app.next_surface_bytes;
    g_app.surface_w = g_app.next_surface_w;
    g_app.surface_h = g_app.next_surface_h;
    g_app.pixels = g_app.next_pixels;
    g_app.next_view_src_x = NULL;
    g_app.next_surface_id = 0;
    g_app.next_pixels = NULL;
}

/* ------------------------------------------------------------- window bring-up */

static void on_attach(void* user, const wasmos_ipc_message_t* reply);
static void doom_reattach_kick(void);

static void on_spec(void* user, const wasmos_ipc_message_t* reply) {
    int32_t status = gfx_status(reply);
    int32_t borrow;
    (void)user;
    if (status != WASMOS_ERR_NONE) {
        doom_fail("surface spec", status);
        return;
    }
    borrow = doom_surface_prepare(reply);
    if (borrow < 0) {
        g_app.phase = DOOM_GFX_FAILED;
        return;
    }
    g_app.phase = DOOM_GFX_ATTACH;
    if (gfx_send(GFX_IPC_ATTACH_SURFACE,
                 g_app.window_id,
                 g_app.next_surface_id,
                 borrow,
                 0,
                 on_attach,
                 NULL) != 0) {
        doom_surface_drop_next();
        doom_fail("surface attach send", WASMOS_ERR_GFX_NO_REPLY);
    }
}

static void on_attach(void* user, const wasmos_ipc_message_t* reply) {
    int32_t status = gfx_status(reply);
    (void)user;
    if (status == WASMOS_ERR_GFX_INVALID && g_app.reattach_refusals < DOOM_REATTACH_RETRIES) {
        /* The compositor resized the window (a maximize, a grip drag)
         * between the spec and the attach: ask for the spec again. */
        g_app.reattach_refusals++;
        doom_surface_drop_next();
        g_app.phase = DOOM_GFX_SPEC;
        if (gfx_send(GFX_IPC_GET_SURFACE_SPEC, g_app.window_id, 0, 0, 0, on_spec, NULL) != 0) {
            doom_fail("surface spec send", WASMOS_ERR_GFX_NO_REPLY);
        }
        return;
    }
    if (status != WASMOS_ERR_NONE) {
        doom_surface_drop_next();
        doom_fail("surface attach", status);
        return;
    }
    g_app.reattach_refusals = 0;
    doom_surface_commit();
    g_app.phase = DOOM_GFX_READY;
    printf("[doom] window ready %dx%d stride=%d\n",
           (int)g_app.surface_w,
           (int)g_app.surface_h,
           (int)g_app.stride);
    /* A resize that landed during bring-up retired this surface already. */
    doom_reattach_kick();
}

/* -------------------------------------------------------------- re-attach */

static void doom_mode_report(void);

static void doom_retired_remove(uint32_t index) {
    g_app.retired_count--;
    for (uint32_t i = index; i < g_app.retired_count; ++i) {
        g_app.retired[i] = g_app.retired[i + 1u];
    }
}

/* Queue the surface a re-attach replaced. A MOVE or RESIZE request clears the
 * window's current buffer, but a resize by the window's grip does not (the
 * compositor keeps compositing the old surface until the new one is presented),
 * so the old surface cannot be detached yet. Returns 0, or -1 when the queue
 * cannot grow; the surface is then left to process exit. */
static int doom_retire(int32_t surface_id) {
    if (g_app.retired_count == g_app.retired_cap) {
        uint32_t cap = g_app.retired_cap ? g_app.retired_cap * 2u : 4u;
        struct doom_retired* grown =
            (struct doom_retired*)realloc(g_app.retired, sizeof(*grown) * (size_t)cap);
        if (!grown) {
            printf("[doom] no memory to retire surface %d\n", (int)surface_id);
            return -1;
        }
        g_app.retired = grown;
        g_app.retired_cap = cap;
    }
    g_app.retired[g_app.retired_count].surface_id = surface_id;
    g_app.retired[g_app.retired_count].detaching = 0;
    g_app.retired_count++;
    return 0;
}

/* A retired surface's DETACH answered. Detached (or unknown to the
 * compositor, which then maps nothing of it), it is the app's alone to
 * release. BUSY means it is still the window's current buffer: it stays queued
 * and is detached again after the next present. Any other refusal leaves it
 * acquired; process exit reclaims it. */
static void on_detach_retired(void* user, const wasmos_ipc_message_t* reply) {
    int32_t id = (int32_t)(intptr_t)user;
    int32_t status = gfx_status(reply);
    for (uint32_t i = 0; i < g_app.retired_count; ++i) {
        if (g_app.retired[i].surface_id != id) {
            continue;
        }
        if (status == WASMOS_ERR_GFX_BUSY) {
            g_app.retired[i].detaching = 0;
            return;
        }
        doom_retired_remove(i);
        break;
    }
    if (status != WASMOS_ERR_NONE && status != WASMOS_ERR_GFX_INVALID) {
        printf("[doom] surface detach failed status=%d\n", (int)status);
        return;
    }
    (void)wasmos_xfer_buffer_unmap(id);
    (void)wasmos_xfer_buffer_release(id);
}

/* Detach every retired surface not already being detached. Called after a
 * frame was presented into the current surface: from then on no retired one
 * is the window's current buffer. */
static void doom_retired_detach(void) {
    for (uint32_t i = 0; i < g_app.retired_count; ++i) {
        struct doom_retired* r = &g_app.retired[i];
        if (r->detaching) {
            continue;
        }
        if (gfx_send(GFX_IPC_DETACH_SURFACE,
                     g_app.window_id,
                     r->surface_id,
                     0,
                     0,
                     on_detach_retired,
                     (void*)(intptr_t)r->surface_id) != 0) {
            return; /* intent table full: retried after the next present */
        }
        r->detaching = 1;
    }
}

static void on_reattach(void* user, const wasmos_ipc_message_t* reply) {
    int32_t status = gfx_status(reply);
    int32_t retired = g_app.surface_id;
    (void)user;
    g_app.reattach_in_flight = 0;
    if (status == WASMOS_ERR_GFX_INVALID && g_app.reattach_refusals < DOOM_REATTACH_RETRIES) {
        /* The window changed size between the spec and the attach (a
         * fullscreen switch lands that way): the surface is smaller than the
         * window is now. Ask for the spec again; nothing is presented until
         * a surface is attached. */
        g_app.reattach_refusals++;
        doom_surface_drop_next();
        g_app.surface_stale = 1;
        doom_reattach_kick();
        return;
    }
    if (status != WASMOS_ERR_NONE) {
        doom_surface_drop_next();
        doom_fail("surface re-attach", status);
        return;
    }
    g_app.reattach_refusals = 0;
    doom_surface_commit();
    g_app.announce_present = 1;
    if (retired > 0) {
        (void)doom_retire(retired);
    }
    doom_reattach_kick();
    doom_mode_report();
}

static void on_respec(void* user, const wasmos_ipc_message_t* reply) {
    int32_t status = gfx_status(reply);
    int32_t borrow;
    (void)user;
    if (status != WASMOS_ERR_NONE) {
        g_app.reattach_in_flight = 0;
        doom_fail("surface re-spec", status);
        return;
    }
    borrow = doom_surface_prepare(reply);
    if (borrow < 0) {
        g_app.reattach_in_flight = 0;
        g_app.phase = DOOM_GFX_FAILED;
        return;
    }
    if (gfx_send(GFX_IPC_ATTACH_SURFACE,
                 g_app.window_id,
                 g_app.next_surface_id,
                 borrow,
                 0,
                 on_reattach,
                 NULL) != 0) {
        g_app.reattach_in_flight = 0;
        doom_surface_drop_next();
        doom_fail("surface re-attach send", WASMOS_ERR_GFX_NO_REPLY);
    }
}

/* Replace a retired surface. One re-attach runs at a time; a generation change
 * that lands while one is in flight is picked up when it completes, so the
 * surface finally attached always matches the window's last extent. */
static void doom_reattach_kick(void) {
    if (g_app.phase != DOOM_GFX_READY || g_app.reattach_in_flight || !g_app.surface_stale ||
        g_app.quitting) {
        return;
    }
    g_app.surface_stale = 0;
    g_app.reattach_in_flight = 1;
    if (gfx_send(GFX_IPC_GET_SURFACE_SPEC, g_app.window_id, 0, 0, 0, on_respec, NULL) != 0) {
        g_app.reattach_in_flight = 0;
        doom_fail("surface re-spec send", WASMOS_ERR_GFX_NO_REPLY);
    }
}

static void doom_surface_retired(void) {
    g_app.surface_stale = 1;
    doom_reattach_kick();
}

/* ---------------------------------------------------------------- fullscreen */

static void doom_mode_send(void);

/* Report a finished switch once its surface is in place. */
static void doom_mode_report(void) {
    if (g_app.mode_in_flight || g_app.reattach_in_flight || g_app.surface_stale ||
        g_app.phase != DOOM_GFX_READY || g_app.fullscreen_applied < 0 ||
        g_app.fullscreen_reported == g_app.fullscreen_applied) {
        return;
    }
    g_app.fullscreen_reported = g_app.fullscreen_applied;
    if (g_app.fullscreen_applied) {
        printf("[doom] fullscreen on %dx%d\n", (int)g_app.surface_w, (int)g_app.surface_h);
    } else {
        printf("[doom] fullscreen off\n");
    }
}

static void doom_place(void);

/* Centre the window first (once), then set the window's flags when the
 * wanted mode differs from the applied one (or none was set yet); one request
 * at a time. */
static void doom_mode_apply(void) {
    if (!g_app.engine_started || g_app.phase != DOOM_GFX_READY || g_app.mode_in_flight ||
        g_app.quitting) {
        return;
    }
    if (!g_app.placed) {
        doom_place();
        return;
    }
    if (g_app.fullscreen == g_app.fullscreen_applied) {
        return;
    }
    g_app.mode_target = g_app.fullscreen;
    doom_mode_send();
}

/* The window opens centred on the display, once: GET_DISPLAY_INFO, then MOVE.
 * Leaving fullscreen brings it back there because the compositor restores the
 * place it had. A failed step leaves it where the compositor put it. */
static void on_placed(void* user, const wasmos_ipc_message_t* reply) {
    (void)user;
    g_app.mode_in_flight = 0;
    g_app.placed = 1;
    if (gfx_status(reply) == WASMOS_ERR_NONE) {
        /* A move retires the surface; its GFX_EVENT_RESIZE may still be queued
         * behind this reply. */
        doom_surface_retired();
    }
    doom_mode_apply();
}

static void on_display_info(void* user, const wasmos_ipc_message_t* reply) {
    (void)user;
    const int32_t w = reply->arg1;
    const int32_t h = reply->arg2;
    if (gfx_status(reply) != WASMOS_ERR_NONE || w <= DOOMGENERIC_RESX || h <= DOOMGENERIC_RESY ||
        gfx_send(GFX_IPC_MOVE_WINDOW,
                 g_app.window_id,
                 (w - DOOMGENERIC_RESX) / 2,
                 (h - DOOMGENERIC_RESY) / 2,
                 0,
                 on_placed,
                 NULL) != 0) {
        g_app.mode_in_flight = 0;
        g_app.placed = 1;
        doom_mode_apply();
    }
}

static void doom_place(void) {
    g_app.mode_in_flight = 1;
    if (gfx_send(GFX_IPC_GET_DISPLAY_INFO, 0, 0, 0, 0, on_display_info, NULL) != 0) {
        g_app.mode_in_flight = 0;
        g_app.placed = 1;
    }
}

/* A set that fails gives up on the wanted mode, so it is not retried every
 * tick: the window stays as it was (windowed when no set ever succeeded). */
static void doom_mode_abandon(const char* step, int32_t status) {
    printf("[doom] fullscreen %s failed status=%d\n", step, (int)status);
    g_app.mode_in_flight = 0;
    if (g_app.fullscreen_applied < 0) {
        g_app.fullscreen_applied = 0;
    }
    g_app.fullscreen = g_app.fullscreen_applied;
}

static void on_mode_set(void* user, const wasmos_ipc_message_t* reply) {
    int32_t status = gfx_status(reply);
    (void)user;
    if (status != WASMOS_ERR_NONE) {
        doom_mode_abandon("flags", status);
        return;
    }
    g_app.mode_in_flight = 0;
    /* Entering or leaving moved and resized the window (the window starts
     * windowed); its GFX_EVENT_RESIZE may still be queued behind this reply. */
    if (g_app.mode_target != (g_app.fullscreen_applied > 0)) {
        doom_surface_retired();
    }
    g_app.fullscreen_applied = g_app.mode_target;
    doom_mode_report();
    doom_mode_apply();
}

/* Fullscreen is a window flag (docs/architecture/20-graphics-framebuffer-and-
 * compositor.md, "Spaces"): the compositor gives the window a space of its
 * own without chrome or the bar, sized to the display and following its mode
 * changes, and clearing the flag gives the window back its space, position
 * and size. Doom fires with Ctrl, so the window keeps Ctrl+Left/Right as keys
 * (GRAB_SPACE_KEYS) in both modes rather than switching spaces. */
static void doom_mode_send(void) {
    const uint32_t flags =
        GFX_WINDOW_FLAG_GRAB_SPACE_KEYS | (g_app.mode_target ? GFX_WINDOW_FLAG_FULLSCREEN : 0u);
    g_app.mode_in_flight = 1;
    if (gfx_send(
            GFX_IPC_SET_WINDOW_FLAGS, g_app.window_id, (int32_t)flags, 0, 0, on_mode_set, NULL) !=
        0) {
        doom_mode_abandon("send", WASMOS_ERR_GFX_NO_REPLY);
    }
}

/* The port's settings, one "name value" line each, in the game directory.
 * Doom's own config file is never read or written in this build (see
 * doom_bind_keys), so a setting the port owns is kept here, and written when it
 * changes rather than at quit. */
#define DOOM_PORT_CONFIG ".wasmos.cfg"

static void doom_load_port_config(void) {
    char line[64];
    FILE* f = fopen(DOOM_PORT_CONFIG, "r");
    if (!f) {
        return; /* first run */
    }
    while (fgets(line, (int)sizeof(line), f)) {
        if (strncmp(line, "fullscreen ", 11) == 0) {
            g_app.fullscreen_cfg = atoi(line + 11) != 0;
        }
    }
    fclose(f);
}

static void doom_save_port_config(void) {
    FILE* f = fopen(DOOM_PORT_CONFIG, "w");
    if (!f) {
        printf("[doom] cannot write %s\n", DOOM_PORT_CONFIG);
        return;
    }
    fprintf(f, "fullscreen %d\n", g_app.fullscreen_cfg);
    fclose(f);
}

static void doom_toggle_fullscreen(void) {
    g_app.fullscreen = !g_app.fullscreen;
    g_app.fullscreen_cfg = g_app.fullscreen;
    doom_save_port_config();
    doom_mode_apply();
}

static void on_create(void* user, const wasmos_ipc_message_t* reply) {
    int32_t status = gfx_status(reply);
    (void)user;
    if (status != WASMOS_ERR_NONE || reply->arg1 <= 0) {
        doom_fail("create window", status != WASMOS_ERR_NONE ? status : WASMOS_ERR_GFX_INVALID);
        return;
    }
    g_app.window_id = reply->arg1;
    g_app.phase = DOOM_GFX_SPEC;
    if (gfx_send(GFX_IPC_GET_SURFACE_SPEC, g_app.window_id, 0, 0, 0, on_spec, NULL) != 0) {
        doom_fail("surface spec send", WASMOS_ERR_GFX_NO_REPLY);
    }
}

static void on_gfx_bound(void* user, wasmos_sys_svc_watch_t* watch, int32_t endpoint) {
    (void)user;
    /* The first binding is the one this window is created on.
     * TODO: a compositor restart takes the window with it and Doom keeps
     * presenting to a dead endpoint; re-create the window on a new bind
     * (docs/TASKS.md). */
    wasmos_sys_svc_watch_stop(watch);
    g_app.gfx_ep = endpoint;
    if (wasmos_gfx_events_bind(&g_app.events, endpoint) != 0) {
        printf("[doom] event buffer setup failed\n");
        g_app.phase = DOOM_GFX_FAILED;
        return;
    }
    g_app.phase = DOOM_GFX_CREATE;
    if (gfx_send(GFX_IPC_CREATE_WINDOW,
                 DOOMGENERIC_RESX,
                 DOOMGENERIC_RESY,
                 (int32_t)GFX_IPC_ABI_MAGIC,
                 (int32_t)gfx_ipc_header_pack(GFX_IPC_ABI_VERSION, GFX_IPC_CREATE_WINDOW),
                 on_create,
                 NULL) != 0) {
        doom_fail("create window send", WASMOS_ERR_GFX_NO_REPLY);
    }
}

static void on_gfx_await_failed(void* user, wasmos_sys_svc_watch_t* watch, int32_t status) {
    (void)user;
    (void)watch;
    doom_fail("gfx lookup", status);
}

/* --------------------------------------------------------- working directory */

static void on_chdir(void* user, const wasmos_ipc_message_t* reply) {
    (void)user;
    (void)wasmos_xfer_buffer_release(g_app.chdir_buffer);
    g_app.chdir_buffer = 0;
    g_app.chdir_done = 1;
    g_app.chdir_ok = reply->type == FS_IPC_RESP && reply->arg0 == WASMOS_ERR_NONE;
    if (!g_app.chdir_ok) {
        printf("[doom] cannot enter %s status=%d\n", DOOM_GAME_DIR, (int)reply->arg0);
    }
}

/* FS_IPC_CHDIR_REQ: arg0 = path length, arg2 = the client's buffer, arg3 = the
 * grant (abi/opcodes.yaml). The resolved path is reported back into the same
 * buffer, so it is lent READ|WRITE. */
static void doom_start_chdir(void) {
    static const char path[] = DOOM_GAME_DIR;
    int32_t fs_ep = wasmos_fs_endpoint();
    int32_t grant;
    int32_t size = wasmos_xfer_buffer_size();

    g_app.chdir_done = 1;
    if (fs_ep < 0 || size < (int32_t)sizeof(path)) {
        printf("[doom] no fs-manager to enter %s\n", DOOM_GAME_DIR);
        return;
    }
    g_app.chdir_buffer = wasmos_xfer_buffer_acquire(size);
    if (g_app.chdir_buffer <= 0 ||
        wasmos_xfer_buffer_write(g_app.chdir_buffer, path, (int32_t)sizeof(path), 0) != 0) {
        printf("[doom] chdir buffer failed\n");
        if (g_app.chdir_buffer > 0) {
            (void)wasmos_xfer_buffer_release(g_app.chdir_buffer);
        }
        g_app.chdir_buffer = 0;
        return;
    }
    /* TODO(#1062): this request goes to fs-manager as plain IPC, which fs-manager
     * serves only up to its client cap and refuses with WASMOS_FULL when its
     * queue is full; it moves to the fs channel (the libsys fs layer) in PR 4. */
    grant = wasmos_xfer_buffer_borrow(
        fs_ep, g_app.chdir_buffer, WASMOS_BUFFER_GRANT_READ | WASMOS_BUFFER_GRANT_WRITE);
    if (grant <= 0 || wasmos_sys_intent_send(&g_app.loop,
                                             fs_ep,
                                             g_app.endpoint,
                                             FS_IPC_CHDIR_REQ,
                                             (int32_t)(sizeof(path) - 1u),
                                             0,
                                             g_app.chdir_buffer,
                                             grant,
                                             on_chdir,
                                             0,
                                             NULL) != 0) {
        printf("[doom] chdir request failed\n");
        (void)wasmos_xfer_buffer_release(g_app.chdir_buffer);
        g_app.chdir_buffer = 0;
        return;
    }
    g_app.chdir_done = 0;
}

/* ------------------------------------------------------------------- events */

/* Focus moved away: the releases of keys held now go to another window, so
 * Doom is sent them here instead, and the Alt+Enter state starts clean. */
static void doom_release_held(void) {
    for (int key = 1; key < 256; ++key) {
        if ((g_held[key / 8] & (1u << (key % 8))) == 0) {
            continue;
        }
        key_push(0, (unsigned char)key);
        if (g_app.keylog) {
            printf("[doom] key doom=0x%02x up (focus lost)\n", (unsigned)key);
        }
    }
    g_app.alt_down = 0;
    g_app.enter_swallowed = 0;
}

static void on_gfx_event(void* user, const gfx_event_record_t* ev) {
    (void)user;
    switch (ev->event_type) {
    case GFX_EVENT_KEY: {
        /* arg1 = character | scancode << 8, arg2 = flags (bit0 down, bit1
         * extended); gfx_ipc.h. */
        uint32_t scancode = ((uint32_t)ev->arg1 >> 8) & 0xFFu;
        int pressed = (ev->arg2 & 1) != 0;
        int extended = (ev->arg2 & 2) != 0;
        unsigned char key = doom_key_from_scancode(scancode, extended);
        if (scancode == 0x38) {
            g_app.alt_down = pressed; /* the flags word carries AltGr only */
        }
        /* Alt+Enter (either Enter) is the port's fullscreen toggle and never
         * reaches Doom; Alt itself still does, as strafe. Auto-repeat of a held
         * Enter toggles nothing, and its release belongs to the toggle even
         * if Alt went up first. */
        if (scancode == 0x1C) {
            if (pressed && (g_app.alt_down || g_app.enter_swallowed)) {
                if (!g_app.enter_swallowed) {
                    g_app.enter_swallowed = 1;
                    doom_toggle_fullscreen();
                }
                break;
            }
            if (!pressed && g_app.enter_swallowed) {
                g_app.enter_swallowed = 0;
                break;
            }
        }
        if (g_app.keylog) {
            const char* action = pressed ? doom_key_action(key) : NULL;
            printf("[doom] key sc=0x%02x doom=0x%02x %s%s%s\n",
                   (unsigned)scancode,
                   (unsigned)key,
                   pressed ? "down" : "up",
                   action ? " " : "",
                   action ? action : "");
        }
        key_push(pressed, key);
        break;
    }
    case GFX_EVENT_FOCUS_LOST:
        if ((int32_t)ev->arg1 == g_app.window_id) {
            doom_release_held();
        }
        break;
    case GFX_EVENT_RESIZE:
        /* The compositor moved or resized the window (a maximize, a drag, or
         * one of this app's own requests): the attached surface is retired. */
        if ((int32_t)ev->arg1 == g_app.window_id) {
            doom_surface_retired();
        }
        break;
    case GFX_EVENT_CLOSE_REQUEST:
        if ((int32_t)ev->arg1 == g_app.window_id) {
            g_app.quitting = 1;
        }
        break;
    default:
        break;
    }
}

/* Anything else on the endpoint: a reply to an intent that was given up on, or
 * a peer's notification. Nothing here owes an answer to unsolicited traffic. */
static void on_other(void* user, const wasmos_ipc_message_t* msg) {
    (void)user;
    (void)msg;
}

wasmos_sys_event_loop_t* doom_port_loop(void) {
    return &g_app.loop;
}

int32_t doom_port_endpoint(void) {
    return g_app.endpoint;
}

wasmos_sys_svc_watch_set_t* doom_port_watches(void) {
    return &g_app.watches;
}

/* ------------------------------------------------------------- doomgeneric API */

/* Window bring-up happened in main() before the engine started; see the
 * comment at the top of this file. */
void DG_Init(void) {
    doom_bind_keys();
}

/* G_CheckDemoStatus returns a boolean, and D_DoomMain registers it as an exit
 * function through a cast to atexit_func_t (void (*)(void)). A native ABI
 * ignores the unused return value; wasm's call_indirect checks the callee's
 * type, so I_Quit trapped on it before M_SaveDefaults or doom_shutdown ran.
 * This adapter has the exit-function type and calls it directly. */
static void doom_check_demo_status_at_exit(void) {
    (void)G_CheckDemoStatus();
}

void __real_I_AtExit(atexit_func_t func, boolean run_on_error);
extern int show_endoom; /* d_main.c; declared in no header */

/* Every engine call to I_AtExit lands here: the module links with
 * -Wl,--wrap=I_AtExit (examples/c/BUILD.py), so the subtree stays unmodified.
 * Function addresses are unique table slots, so the cast pointer compares
 * equal to the one D_DoomMain registers. */
void __wrap_I_AtExit(atexit_func_t func, boolean run_on_error) {
    if (func == (atexit_func_t)G_CheckDemoStatus) {
        func = doom_check_demo_status_at_exit;
    }
    __real_I_AtExit(func, run_on_error);
}

static void on_present(void* user, const wasmos_ipc_message_t* reply) {
    int32_t status = gfx_status(reply);
    (void)user;
    g_app.present_in_flight = 0;
    if (status != WASMOS_ERR_NONE) {
        /* A present into a surface retired while it was in flight fails by
         * design; the re-attach replaces the surface. */
        if (g_app.present_surface_id != g_app.surface_id || g_app.surface_stale ||
            g_app.reattach_in_flight) {
            return;
        }
        if (!g_app.present_error_reported) {
            g_app.present_error_reported = 1;
            printf("[doom] present failed status=%d\n", (int)status);
        }
        return;
    }
    g_app.frames_presented++;
    if (g_app.present_surface_id == g_app.surface_id && g_app.retired_count > 0) {
        doom_retired_detach();
    }
    if (g_app.announce_present && g_app.present_surface_id == g_app.surface_id) {
        g_app.announce_present = 0;
        printf("[doom] presenting %dx%d\n", (int)g_app.surface_w, (int)g_app.surface_h);
    }
    if (g_app.frames_presented == 1 || g_app.frames_presented == 35u ||
        g_app.frames_presented % 350u == 0) {
        printf("[doom] frames presented %u\n", (unsigned)g_app.frames_presented);
    }
}

/* Nearest-neighbour from DG_ScreenBuffer into the view rectangle, row by row:
 * the surface stride is the compositor's to choose, and Doom leaves the alpha
 * byte zero, so every pixel is made opaque. A destination row that samples the
 * same source row as the one above it is a copy of that row. */
static void doom_scale_frame(void) {
    size_t stride = (size_t)g_app.stride;
    uint8_t* base = g_app.pixels + (size_t)g_app.view_y * stride + (size_t)g_app.view_x * 4u;
    const uint16_t* src_x = g_app.view_src_x;
    int32_t prev_sy = -1;
    for (int32_t y = 0; y < g_app.view_h; ++y) {
        int32_t sy = (int32_t)((int64_t)y * DOOMGENERIC_RESY / g_app.view_h);
        uint32_t* dst = (uint32_t*)(base + (size_t)y * stride);
        const uint32_t* src;
        if (sy == prev_sy) {
            memcpy(dst, base + (size_t)(y - 1) * stride, (size_t)g_app.view_w * 4u);
            continue;
        }
        prev_sy = sy;
        src = (const uint32_t*)DG_ScreenBuffer + (size_t)sy * DOOMGENERIC_RESX;
        for (int32_t x = 0; x < g_app.view_w; ++x) {
            dst[x] = src[src_x[x]] | 0xFF000000u;
        }
    }
}

void DG_DrawFrame(void) {
    doom_drain();
    if (g_app.phase != DOOM_GFX_READY || g_app.present_in_flight || g_app.quitting ||
        g_app.surface_stale || g_app.reattach_in_flight) {
        return;
    }
    doom_scale_frame();
    if (gfx_send(
            GFX_IPC_PRESENT_WINDOW, g_app.window_id, g_app.surface_id, 0, 0, on_present, NULL) ==
        0) {
        g_app.present_in_flight = 1;
        g_app.present_surface_id = g_app.surface_id;
    }
}

/* Doom sleeps only while it waits for the next tic, so the sleep is a plain
 * one: a message that arrives meanwhile stays queued until the drain after it,
 * which is soon enough for input Doom reads once per tic anyway. */
void DG_SleepMs(uint32_t ms) {
    (void)wasmos_sched_sleep_ms((int32_t)(ms > (uint32_t)INT32_MAX ? INT32_MAX : ms));
    doom_drain();
}

uint32_t DG_GetTicksMs(void) {
    return (uint32_t)wasmos_sched_ticks() * (1000u / (uint32_t)WASMOS_SCHED_TICK_HZ);
}

int DG_GetKey(int* pressed, unsigned char* key) {
    uint16_t entry;
    if (g_key_head == g_key_tail) {
        return 0;
    }
    entry = g_keys[g_key_head];
    g_key_head = (g_key_head + 1u) % DOOM_KEY_QUEUE;
    *pressed = (entry >> 8) & 1;
    *key = (unsigned char)(entry & 0xFFu);
    return 1;
}

static void on_title(void* user, const wasmos_ipc_message_t* reply) {
    (void)user;
    (void)reply;
    (void)wasmos_xfer_buffer_release(g_app.title_buffer);
    g_app.title_buffer = 0;
}

static void doom_send_title(void) {
    size_t len = strlen(g_app.pending_title);
    int32_t grant;
    if (g_app.phase != DOOM_GFX_READY || g_app.title_buffer != 0 || !g_app.title_pending ||
        len == 0) {
        return;
    }
    g_app.title_pending = 0;
    g_app.title_buffer = wasmos_xfer_buffer_acquire((int32_t)len);
    if (g_app.title_buffer <= 0) {
        g_app.title_buffer = 0;
        return;
    }
    grant =
        wasmos_xfer_buffer_write(g_app.title_buffer, g_app.pending_title, (int32_t)len, 0) == 0
            ? wasmos_xfer_buffer_borrow(g_app.gfx_ep, g_app.title_buffer, WASMOS_BUFFER_GRANT_READ)
            : -1;
    if (grant <= 0 || gfx_send(GFX_IPC_SET_WINDOW_TITLE,
                               g_app.window_id,
                               g_app.title_buffer,
                               grant,
                               (int32_t)len,
                               on_title,
                               NULL) != 0) {
        (void)wasmos_xfer_buffer_release(g_app.title_buffer);
        g_app.title_buffer = 0;
    }
}

void DG_SetWindowTitle(const char* title) {
    if (!title) {
        return;
    }
    (void)str_copy(g_app.pending_title, sizeof(g_app.pending_title), title);
    g_app.title_pending = 1;
    doom_send_title();
}

/* ------------------------------------------------------------------ shutdown */

static void on_destroy(void* user, const wasmos_ipc_message_t* reply) {
    (void)user;
    (void)reply;
    g_app.window_gone = 1;
}

/* Registered with I_AtExit (not on error), so it runs last on a normal quit,
 * after the engine's own exit functions. The window is destroyed first: a surface
 * that is a window's current buffer cannot be detached, and releasing a buffer
 * the compositor may still be compositing from is what the detach exists to
 * prevent. The surfaces, current and retired, are then simply released:
 * destroying the window ended the compositor's use of them. A compositor that never answers is
 * waited for for a bounded time; process exit then reclaims both. */
static void doom_shutdown(void) {
    if (g_app.window_id > 0 && g_app.gfx_ep >= 0 &&
        gfx_send(GFX_IPC_DESTROY_WINDOW, g_app.window_id, 0, 0, 0, on_destroy, NULL) == 0) {
        uint32_t deadline = DG_GetTicksMs() + 1000u;
        while (!g_app.window_gone && (int32_t)(deadline - DG_GetTicksMs()) > 0) {
            doom_park(DOOM_BRINGUP_PARK_MS);
        }
    }
    uint32_t retired = g_app.retired_count;
    if (g_app.window_gone) {
        for (uint32_t i = 0; i < g_app.retired_count; ++i) {
            (void)wasmos_xfer_buffer_unmap(g_app.retired[i].surface_id);
            (void)wasmos_xfer_buffer_release(g_app.retired[i].surface_id);
        }
    }
    g_app.retired_count = 0;
    if (g_app.surface_id > 0) {
        if (g_app.window_gone) {
            (void)wasmos_xfer_buffer_unmap(g_app.surface_id);
            (void)wasmos_xfer_buffer_release(g_app.surface_id);
        }
        g_app.surface_id = 0;
    }
    free(g_app.view_src_x);
    g_app.view_src_x = NULL;
    /* retired: surfaces still awaiting their detach when the quit began. */
    printf(
        "[doom] exit frames=%u retired=%u\n", (unsigned)g_app.frames_presented, (unsigned)retired);
    exit(0);
}

/* ---------------------------------------------------------------------- main */

/* Doom's argv with the WASMOS defaults appended for any the user did not give:
 * the IWAD on the game image and a zone size. */
static char** doom_build_argv(int argc, char** argv, int* out_argc) {
    static char* defaults[] = {"-iwad", DOOM_GAME_DIR "/" DOOM_DEFAULT_IWAD, "-mb", DOOM_ZONE_MB};
    char** out = (char**)malloc(sizeof(char*) * (size_t)(argc + 5));
    int n = 0;
    int has_iwad = 0;
    int has_mb = 0;
    if (!out) {
        *out_argc = argc;
        return argv;
    }
    for (int i = 0; i < argc; ++i) {
        g_app.keylog |= argv[i] && strcmp(argv[i], "-keylog") == 0;
        has_iwad |= argv[i] && strcmp(argv[i], "-iwad") == 0;
        has_mb |= argv[i] && strcmp(argv[i], "-mb") == 0;
        out[n++] = argv[i];
    }
    if (n == 0) {
        out[n++] = "doom";
    }
    if (!has_iwad && DOOM_DEFAULT_IWAD[0] != '\0') {
        out[n++] = defaults[0];
        out[n++] = defaults[1];
    }
    if (!has_mb) {
        out[n++] = defaults[2];
        out[n++] = defaults[3];
    }
    out[n] = NULL;
    *out_argc = n;
    return out;
}

int main(int argc, char** argv) {
    int doom_argc = 0;
    char** doom_argv;
    int32_t proc_ep = wasmos_startup_proc_endpoint();

    memset(&g_app, 0, sizeof(g_app));
    g_app.gfx_ep = -1;
    g_app.endpoint = wasmos_ipc_create_endpoint();
    if (g_app.endpoint < 0 || proc_ep < 0) {
        printf("[doom] no endpoint\n");
        return 1;
    }
    wasmos_sys_event_loop_init(&g_app.loop, g_app.endpoint, 1);
    /* The loop's select set is parked on by doom_park, never by poll(): without
     * it, poll() drains what is queued and returns. */
    g_app.select_id = g_app.loop.select_id;
    g_app.loop.select_id = -1;
    if (wasmos_gfx_events_init(&g_app.events, &g_app.loop, g_app.endpoint, on_gfx_event, NULL) !=
            0 ||
        wasmos_sys_event_set_default(&g_app.loop, on_other, NULL) != 0 ||
        wasmos_sys_svc_watch_set_init(&g_app.watches, &g_app.loop, proc_ep) != 0) {
        printf("[doom] event loop setup failed\n");
        return 1;
    }

    doom_start_chdir();
    g_app.phase = DOOM_GFX_AWAIT;
    if (wasmos_sys_svc_watch_start(&g_app.watches,
                                   &g_app.gfx_watch,
                                   "gfx",
                                   DOOM_GFX_AWAIT_MS,
                                   on_gfx_bound,
                                   on_gfx_await_failed,
                                   NULL) != 0) {
        printf("[doom] gfx watch failed\n");
        return 1;
    }
    while ((g_app.phase != DOOM_GFX_READY && g_app.phase != DOOM_GFX_FAILED) || !g_app.chdir_done) {
        doom_park(DOOM_BRINGUP_PARK_MS);
        wasmos_sys_svc_watch_set_expire(&g_app.watches);
    }
    if (g_app.phase == DOOM_GFX_FAILED) {
        return 1;
    }

    I_AtExit(doom_shutdown, false);
    doom_argv = doom_build_argv(argc, argv, &doom_argc);
    doomgeneric_Create(doom_argc, doom_argv);
    /* -fullscreen and -window choose the mode for this run only; the saved
     * choice changes only with the hotkey. */
    doom_load_port_config();
    g_app.fullscreen = g_app.fullscreen_cfg != 0;
    g_app.fullscreen_applied = -1;
    if (M_CheckParm("-fullscreen") > 0) {
        g_app.fullscreen = 1;
    }
    if (M_CheckParm("-window") > 0) {
        g_app.fullscreen = 0;
    }
    /* ENDOOM is a text-mode screen this build cannot draw (I_Endoom is
     * empty without ORIGCODE), and its exit function ends with exit(0), which
     * would skip doom_shutdown. */
    show_endoom = 0;
    g_app.engine_started = 1;
    for (;;) {
        doomgeneric_Tick();
        doom_drain();
        doom_send_title();
        doom_mode_apply();
        if (g_app.quitting) {
            I_Quit();
        }
    }
}
