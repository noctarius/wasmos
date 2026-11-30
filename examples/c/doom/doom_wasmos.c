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
 */
#include <stdint.h>

#include "doomgeneric.h"
#include "doomkeys.h"
#include "i_system.h"

#include "stdio.h"
#include "stdlib.h"
#include "string.h"
#include "wasmos/api.h"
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

typedef struct {
    wasmos_sys_event_loop_t loop;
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
    uint8_t* pixels;
    int present_in_flight;
    int present_error_reported;
    uint32_t frames_presented;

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

static void key_push(int pressed, unsigned char key) {
    uint32_t next = (g_key_tail + 1u) % DOOM_KEY_QUEUE;
    if (key == 0 || next == g_key_head) {
        return;
    }
    g_keys[g_key_tail] = (uint16_t)(((pressed ? 1u : 0u) << 8) | key);
    g_key_tail = next;
}

/* Raw set-1 scancode (the vt's decoder output, docs/architecture/19) to a Doom
 * key. Keys are mapped by POSITION, not by the character the active keymap
 * decoded: a press and its release must name the same key even when a
 * modifier changed in between, and Doom's bindings are positional anyway. */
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
        return KEY_FIRE; /* either Ctrl */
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
        return KEY_USE; /* Space */
    case 0x33:
        return KEY_STRAFE_L; /* ',' */
    case 0x34:
        return KEY_STRAFE_R; /* '.' */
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

/* ----------------------------------------------------------- the event loop */

static void doom_drain(void) {
    while (wasmos_sys_event_loop_poll(&g_app.loop, DOOM_DRAIN_BUDGET) == DOOM_DRAIN_BUDGET) {
    }
}

/* Park until a message arrives or `ms` elapse, then drain. A failed wait is
 * reported once and then degrades to a drain: the caller's own clock still
 * bounds the loop, and Doom only sleeps while it waits for time to pass. */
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
                    void (*on_reply)(void*, const wasmos_ipc_message_t*)) {
    return wasmos_sys_intent_send(
        &g_app.loop, g_app.gfx_ep, g_app.endpoint, opcode, a0, a1, a2, a3, on_reply, 0, NULL);
}

/* ------------------------------------------------------------- window bring-up */

static void on_attach(void* user, const wasmos_ipc_message_t* reply);

static void on_spec(void* user, const wasmos_ipc_message_t* reply) {
    int32_t status = gfx_status(reply);
    int32_t borrow;
    int32_t offset;
    (void)user;
    if (status != WASMOS_ERR_NONE) {
        doom_fail("surface spec", status);
        return;
    }
    g_app.stride = reply->arg1;
    g_app.surface_bytes = reply->arg2;
    if (g_app.stride < DOOMGENERIC_RESX * 4 ||
        g_app.surface_bytes < g_app.stride * DOOMGENERIC_RESY) {
        doom_fail("surface spec size", WASMOS_ERR_GFX_INVALID);
        return;
    }
    g_app.surface_id = wasmos_xfer_buffer_acquire(g_app.surface_bytes);
    if (g_app.surface_id <= 0) {
        doom_fail("surface acquire", g_app.surface_id);
        g_app.surface_id = 0;
        return;
    }
    /* READ is all the compositor needs: it composites from the surface and
     * never writes into it. */
    borrow = wasmos_xfer_buffer_borrow(g_app.gfx_ep, g_app.surface_id, WASMOS_BUFFER_GRANT_READ);
    offset = borrow > 0 ? wasmos_xfer_buffer_map(g_app.surface_id) : -1;
    if (borrow <= 0 || offset < 0) {
        doom_fail("surface borrow/map", borrow <= 0 ? borrow : offset);
        (void)wasmos_xfer_buffer_release(g_app.surface_id);
        g_app.surface_id = 0;
        return;
    }
    g_app.pixels = addr_cast(uint8_t*, offset);
    memset(g_app.pixels, 0, (size_t)g_app.surface_bytes);
    g_app.phase = DOOM_GFX_ATTACH;
    if (gfx_send(GFX_IPC_ATTACH_SURFACE, g_app.window_id, g_app.surface_id, borrow, 0, on_attach) !=
        0) {
        doom_fail("surface attach send", WASMOS_ERR_GFX_NO_REPLY);
    }
}

static void on_attach(void* user, const wasmos_ipc_message_t* reply) {
    int32_t status = gfx_status(reply);
    (void)user;
    if (status != WASMOS_ERR_NONE) {
        doom_fail("surface attach", status);
        return;
    }
    g_app.phase = DOOM_GFX_READY;
    printf("[doom] window ready %dx%d stride=%d\n",
           DOOMGENERIC_RESX,
           DOOMGENERIC_RESY,
           (int)g_app.stride);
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
    if (gfx_send(GFX_IPC_GET_SURFACE_SPEC, g_app.window_id, 0, 0, 0, on_spec) != 0) {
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
    g_app.phase = DOOM_GFX_CREATE;
    if (gfx_send(GFX_IPC_CREATE_WINDOW,
                 DOOMGENERIC_RESX,
                 DOOMGENERIC_RESY,
                 (int32_t)GFX_IPC_ABI_MAGIC,
                 (int32_t)gfx_ipc_header_pack(GFX_IPC_ABI_VERSION, GFX_IPC_CREATE_WINDOW),
                 on_create) != 0) {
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

static void on_gfx_event(void* user, const wasmos_ipc_message_t* msg) {
    (void)user;
    switch (msg->arg1) {
    case GFX_EVENT_KEY: {
        /* arg2 = character | scancode << 8, arg3 = flags (bit0 down, bit1
         * extended); gfx_ipc.h. */
        uint32_t scancode = ((uint32_t)msg->arg2 >> 8) & 0xFFu;
        int pressed = (msg->arg3 & 1) != 0;
        int extended = (msg->arg3 & 2) != 0;
        unsigned char key = doom_key_from_scancode(scancode, extended);
        if (g_app.keylog) {
            printf("[doom] key sc=0x%02x doom=0x%02x %s\n",
                   (unsigned)scancode,
                   (unsigned)key,
                   pressed ? "down" : "up");
        }
        key_push(pressed, key);
        break;
    }
    case GFX_EVENT_CLOSE_REQUEST:
        if ((int32_t)msg->arg2 == g_app.window_id) {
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

/* ------------------------------------------------------------- doomgeneric API */

void DG_Init(void) {
    /* Bring-up happened in main() before the engine started; see the comment
     * at the top of this file. Nothing to do here. */
}

static void on_present(void* user, const wasmos_ipc_message_t* reply) {
    int32_t status = gfx_status(reply);
    (void)user;
    g_app.present_in_flight = 0;
    if (status != WASMOS_ERR_NONE) {
        if (!g_app.present_error_reported) {
            g_app.present_error_reported = 1;
            printf("[doom] present failed status=%d\n", (int)status);
        }
        return;
    }
    g_app.frames_presented++;
    if (g_app.frames_presented == 1 || g_app.frames_presented == 35u ||
        g_app.frames_presented % 350u == 0) {
        printf("[doom] frames presented %u\n", (unsigned)g_app.frames_presented);
    }
}

void DG_DrawFrame(void) {
    doom_drain();
    if (g_app.phase != DOOM_GFX_READY || g_app.present_in_flight || g_app.quitting) {
        return;
    }
    /* The surface stride is the compositor's to choose, and Doom leaves the
     * alpha byte zero: copy row by row and make every pixel opaque. */
    for (int y = 0; y < DOOMGENERIC_RESY; ++y) {
        const uint32_t* src = (const uint32_t*)DG_ScreenBuffer + (size_t)y * DOOMGENERIC_RESX;
        uint32_t* dst = (uint32_t*)(g_app.pixels + (size_t)y * (size_t)g_app.stride);
        for (int x = 0; x < DOOMGENERIC_RESX; ++x) {
            dst[x] = src[x] | 0xFF000000u;
        }
    }
    if (gfx_send(GFX_IPC_PRESENT_WINDOW, g_app.window_id, g_app.surface_id, 0, 0, on_present) ==
        0) {
        g_app.present_in_flight = 1;
    }
}

void DG_SleepMs(uint32_t ms) {
    doom_park(ms);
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
                               on_title) != 0) {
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
 * after Doom has saved its config. The window is destroyed first: a surface
 * that is a window's current buffer cannot be detached, and releasing a buffer
 * the compositor may still be compositing from is what the detach exists to
 * prevent. The surface is then simply released: destroying the window ended
 * the compositor's use of it. A compositor that never answers is waited for
 * for a bounded time; process exit then reclaims both. */
static void doom_shutdown(void) {
    if (g_app.window_id > 0 && g_app.gfx_ep >= 0 &&
        gfx_send(GFX_IPC_DESTROY_WINDOW, g_app.window_id, 0, 0, 0, on_destroy) == 0) {
        uint32_t deadline = DG_GetTicksMs() + 1000u;
        while (!g_app.window_gone && (int32_t)(deadline - DG_GetTicksMs()) > 0) {
            doom_park(DOOM_BRINGUP_PARK_MS);
        }
    }
    if (g_app.surface_id > 0) {
        if (g_app.window_gone) {
            (void)wasmos_xfer_buffer_unmap(g_app.surface_id);
            (void)wasmos_xfer_buffer_release(g_app.surface_id);
        }
        g_app.surface_id = 0;
    }
    printf("[doom] exit frames=%u\n", (unsigned)g_app.frames_presented);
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
    if (wasmos_sys_event_register(&g_app.loop, GFX_IPC_PUSH_EVENT, on_gfx_event, NULL) != 0 ||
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
    for (;;) {
        doomgeneric_Tick();
        doom_drain();
        doom_send_title();
        if (g_app.quitting) {
            I_Quit();
        }
    }
}
