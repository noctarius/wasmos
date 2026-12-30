/* gfx_smoke - compositor and libui exercise, and the reference for how a C app
 * drives the gfx service.
 *
 * Two levels are demonstrated side by side. Three windows are created and
 * painted by hand at the raw protocol level (raw_window_t), and a fourth is a
 * pure libui component demo (label, button, checkbox, text input, list view
 * inside a panel) opened with ui_open and pumped from this app's loop.
 *
 * Nothing blocks, and one endpoint serves everything. One libsys event loop
 * (g_loop), on one endpoint, carries every request -- the service watch that
 * finds "gfx", and each compositor request as an intent -- and every window's
 * events: all three raw windows are created from that endpoint, so the
 * compositor pushes their events there, and each event names its window in
 * arg0 (docs/architecture/20-graphics-framebuffer-and-compositor.md, "Event
 * Routing"), keys included. A window runs at most one request chain at a time
 * (raw_window_t.then is where it continues), and the scripted sequence below
 * advances from those continuations.
 *
 * The raw painting sequence an app author has to get right:
 *   1. GFX_IPC_GET_SURFACE_SPEC reports the stride and byte size the surface
 *      must satisfy; the compositor allocates nothing;
 *   2. acquire a transfer buffer of at least that size, lend it READ to the
 *      compositor, map it, and register it with GFX_IPC_ATTACH_SURFACE;
 *   3. write ARGB32 pixels through that mapping — no write-back call, because
 *      the mapping IS the surface's frames;
 *   4. GFX_IPC_PRESENT_WINDOW to publish the buffer;
 *   5. on a resize event, attach a new surface at the new spec and withdraw the
 *      old one; a borrowed buffer is never mutated in place.
 * A damage rectangle rides inside the surface itself at win->damage_offset, so
 * it needs no second buffer and no grant: the compositor reads it through the
 * mapping it already holds.
 *
 * The run also asserts the refusal paths: presenting an unknown buffer id,
 * resizing after the window is destroyed, and detaching a surface twice must
 * all be rejected.
 *
 * Prints "[test] gfx smoke app ok" on success; every failure exits with a
 * distinct GFX_SMOKE_E_* code so the failing stage is identifiable from the
 * status alone.
 *
 * Once its windows are up it echoes every key event to serial, which is the
 * observable channel keyboard-delivery tests match on. It also reports where
 * pointer tests aim: the third raw window's content origin ("[test] gfx smoke
 * window 3 at X Y"), each raw window gaining focus ("[test] gfx smoke window N
 * focused"), the libui demo's content origin and the bounds of its button and
 * checkbox in window coordinates ("[test] libui demo at X Y button X Y W H
 * checkbox X Y W H"), and each click
 * of the button or the checkbox ("[test] libui demo click id=I n=N").
 *
 * Preconditions: the "gfx" and "font" services must come up, and the test
 * harness must close all three raw windows — the app does not exit until it has
 * seen a close request for each. */
#include <stdint.h>
#include "stdio.h"
#include "wasmos/api.h"
#include "wasmos/gfx_events.h"
#include "wasmos/gfx_ipc.h"
#include "wasmos/ipc.h"
#include "wasmos/libsys.h"
#include "wasmos/libui.h"
#include "wasmos/startup.h"
#include "wasmo_mascot_rgba.h"

/* Mirrors the WASMOS_TRACE Kconfig option (CONFIG_WASMOS_TRACE); can also be forced
 * locally by defining GFX_SMOKE_TRACE=1 on the compiler command line. */
#ifndef GFX_SMOKE_TRACE
#define GFX_SMOKE_TRACE WASMOS_TRACE
#endif

#define GFX_REQ_BASE 0x6A00
#define FBPP 4
#define PAGE_SIZE 4096
#define GFX_W 64
#define GFX_H 64
#define GFX_RESIZE_W 320
#define GFX_RESIZE_H 180
#define GFX_FRAME_COUNT 8
#define GFX2_W 220
#define GFX2_H 140
#define GFX3_W 560
#define GFX3_H 560

enum {
    GFX_SMOKE_E_SETUP = 11,
    GFX_SMOKE_E_NO_GFX = 12,
    GFX_SMOKE_E_CREATE = 13,
    GFX_SMOKE_E_ALLOC0 = 14,
    GFX_SMOKE_E_MAP0 = 15,
    GFX_SMOKE_E_PAINT0 = 16,
    GFX_SMOKE_E_PRESENT0 = 17,
    GFX_SMOKE_E_RESIZE = 18,
    GFX_SMOKE_E_UNMAP0 = 19,
    GFX_SMOKE_E_ALLOC1 = 20,
    GFX_SMOKE_E_MAP1 = 21,
    GFX_SMOKE_E_DAMAGE = 22,
    GFX_SMOKE_E_PAINT_LOOP = 23,
    GFX_SMOKE_E_PRESENT_LOOP = 24,
    GFX_SMOKE_E_INVALID_DENY = 25,
    GFX_SMOKE_E_RELEASE1 = 26,
    GFX_SMOKE_E_UNMAP1 = 27,
    GFX_SMOKE_E_RELEASE2 = 28,
    GFX_SMOKE_E_DESTROY = 29,
    GFX_SMOKE_E_POST_DESTROY = 30,
    GFX_SMOKE_E_EVENT_FOCUS = 31,
    GFX_SMOKE_E_EVENT_CLOSE = 32,
    GFX_SMOKE_E_LIBUI = 33
};

typedef struct raw_window raw_window_t;
typedef void (*raw_step_fn)(raw_window_t* win);

/* One raw-protocol window: its id, and the surface it currently lends. `then` is
 * where its request chain continues once the request in flight is answered,
 * with the answer in `reply`; NULL when none is in flight. */
struct raw_window {
    int32_t window_id;
    int32_t buffer_id;
    int32_t borrow_id;
    uint8_t* mapped_base;
    int32_t stride_bytes;
    int32_t damage_offset; /* byte offset of the damage list inside the surface */
    int32_t width;
    int32_t height;
    raw_step_fn then;
    wasmos_ipc_message_t reply;
    /* A surface exchange in progress: the size asked for, the buffer being
     * attached, the one it replaces, and where to go when it is done. */
    int32_t want_w, want_h;
    int32_t new_buffer, new_borrow, new_mapped, new_stride, new_damage;
    int32_t old_buffer;
    raw_step_fn attached;
    /* A title being set: the page lent for it. */
    int32_t title_buffer;
    int32_t attach_status; /* how the last surface exchange ended: 0 or a packed code */
    int32_t closed;
    int32_t close_pending;                        /* a close that arrived mid-chain */
    int32_t realloc_pending_w, realloc_pending_h; /* a resize that arrived mid-chain */
    uint32_t pattern_phase;
    int32_t logo; /* painted with the mascot rather than a pattern */
};

static raw_window_t g_ctx1;
static raw_window_t g_ctx2;
static raw_window_t g_ctx3;

/* Write a single full-window damage rect into the surface's own damage region.
 * It rides in the buffer this client already lent, so the compositor reads it
 * through the mapping it already holds -- no second buffer, borrow or grant.
 * Returns the byte offset the present should name. */
static int32_t write_full_damage_rect(raw_window_t* ctx, int32_t width, int32_t height) {
    if (!ctx || !ctx->mapped_base || ctx->damage_offset <= 0) {
        puts("[test] gfx smoke damage region missing");
        return -1;
    }
    gfx_rect_t* rect =
        ptr_cast(gfx_rect_t, addr_cast(uint32_t, ctx->mapped_base) + (uint32_t)ctx->damage_offset);
    rect->x = 0;
    rect->y = 0;
    rect->w = width;
    rect->h = height;
    return ctx->damage_offset;
}

/* GFX_IPC_ALLOC_SHARED_BUFFER always reports a packed stride of width * 4 bytes,
 * so the painters below recompute it and ignore the reported stride_bytes. A
 * compositor that ever returns a padded stride breaks that assumption and these
 * helpers would have to index by stride_bytes instead. */
static int fill_pattern(uint8_t* base, int32_t width, int32_t height, int32_t stride_bytes,
                        uint32_t phase) {
    (void)stride_bytes;
    const int32_t packed_stride = width * FBPP;
    for (int32_t y = 0; y < height; ++y) {
        uint32_t* row = (uint32_t*)(void*)(base + (y * packed_stride));
        for (int32_t x = 0; x < width; ++x) {
            uint32_t r = (uint32_t)((x + (int32_t)phase) & 0xFF);
            uint32_t g = (uint32_t)((y + (int32_t)(phase * 3u)) & 0xFF);
            uint32_t b = (uint32_t)((x + y + (int32_t)(phase * 5u)) & 0xFF);
            row[x] = (0xFFu << 24) | (r << 16) | (g << 8) | b;
        }
    }
    return 0;
}

static void fill_rect(uint8_t* base, int32_t width, int32_t height, int32_t stride_bytes, int32_t x,
                      int32_t y, int32_t w, int32_t h, uint32_t color) {
    (void)stride_bytes;
    const int32_t packed_stride = width * FBPP;
    if (w <= 0 || h <= 0)
        return;
    int32_t x0 = x < 0 ? 0 : x;
    int32_t y0 = y < 0 ? 0 : y;
    int32_t x1 = x + w;
    int32_t y1 = y + h;
    if (x1 > width)
        x1 = width;
    if (y1 > height)
        y1 = height;
    for (int32_t yy = y0; yy < y1; ++yy) {
        uint32_t* row = (uint32_t*)(void*)(base + (yy * packed_stride));
        for (int32_t xx = x0; xx < x1; ++xx) {
            row[xx] = color;
        }
    }
}

static int fill_wasmos_logo(uint8_t* base, int32_t width, int32_t height, int32_t stride_bytes) {
    const uint32_t bg = 0xFF171A22u;
    const int32_t mascot_src_w = WASMO_MASCOT_RGBA_WIDTH;
    const int32_t mascot_src_h = WASMO_MASCOT_RGBA_HEIGHT;
    const int32_t mascot_draw_w = 500;
    const int32_t mascot_draw_h = 500;
    fill_rect(base, width, height, stride_bytes, 0, 0, width, height, bg);
    const int32_t off_x = (width - mascot_draw_w) / 2;
    const int32_t off_y = (height - mascot_draw_h) / 2;
    for (int32_t y = 0; y < mascot_draw_h; ++y) {
        uint32_t* dst_row = (uint32_t*)(void*)(base + ((off_y + y) * (width * FBPP)));
        const int32_t sy = (y * mascot_src_h) / mascot_draw_h;
        const int32_t src_row_off = sy * mascot_src_w * 4;
        for (int32_t x = 0; x < mascot_draw_w; ++x) {
            const int32_t sx = (x * mascot_src_w) / mascot_draw_w;
            const int32_t i = src_row_off + (sx * 4);
            const uint32_t sr = wasmo_mascot_rgba[i + 0];
            const uint32_t sg = wasmo_mascot_rgba[i + 1];
            const uint32_t sb = wasmo_mascot_rgba[i + 2];
            const uint32_t sa = wasmo_mascot_rgba[i + 3];
            if (sa > 8u) {
                dst_row[off_x + x] = (0xFFu << 24) | (sr << 16) | (sg << 8) | sb;
            }
        }
    }

    return 0;
}

/* ---- the loop and its requests ---------------------------------------------- */

static wasmos_sys_event_loop_t g_loop;
static wasmos_sys_svc_watch_set_t g_watches;
static wasmos_sys_svc_watch_t g_gfx_watch;
static int32_t g_proc_endpoint = -1;
static int32_t g_reply_endpoint = -1;
static int32_t g_gfx_endpoint = -1;
/* Pulls the raw windows' events (wasmos/gfx_events.h). */
static wasmos_gfx_events_t g_events;
/* The exit status once the run is over; -1 while it goes on. */
static int32_t g_exit = -1;

static void fail(const char* marker, int32_t code) {
    puts(marker);
    if (g_exit < 0)
        g_exit = code;
}

static void on_gfx_reply(void* user, const wasmos_ipc_message_t* msg) {
    raw_window_t* win = (raw_window_t*)user;
    raw_step_fn then = win->then;
    win->reply = *msg;
    win->then = NULL;
    if (then && g_exit < 0)
        then(win);
}

/* Send a compositor request for `win` from `source`; `then` runs with the
 * answer in win->reply. 0, or -1 when it could not be sent. */
static int gfx_req(raw_window_t* win, int32_t source, int32_t opcode, int32_t a0, int32_t a1,
                   int32_t a2, int32_t a3, raw_step_fn then) {
    win->then = then;
    if (wasmos_sys_intent_send(
            &g_loop, g_gfx_endpoint, source, opcode, a0, a1, a2, a3, on_gfx_reply, win, NULL) !=
        0) {
        win->then = NULL;
        return -1;
    }
    return 0;
}

/* The answer's status: a GFX_IPC_RESP/ERROR carries it in arg0. */
static int32_t answer(const raw_window_t* win) {
    if (win->reply.type != GFX_IPC_RESP && win->reply.type != GFX_IPC_ERROR)
        return WASMOS_ERR_GFX_NO_REPLY;
    return win->reply.arg0;
}

static raw_window_t* window_by_id(int32_t window_id) {
    raw_window_t* wins[3] = {&g_ctx1, &g_ctx2, &g_ctx3};
    for (int i = 0; i < 3; ++i)
        if (window_id > 0 && wins[i]->window_id == window_id)
            return wins[i];
    return NULL;
}

/* ---- surface exchange ------------------------------------------------------- */

/* Attach a new surface of want_w x want_h and withdraw the one lent before:
 * GET_SURFACE_SPEC, acquire + lend READ + map a buffer of that size (plus the
 * damage list past the pixels), ATTACH_SURFACE, then DETACH and release the old
 * one. A borrowed buffer is never resized in place. `attached` runs at the end
 * with win->attach_status 0 or the packed reason, the old surface still in
 * place on failure. */
static void attach_end(raw_window_t* win, int32_t status) {
    win->attach_status = status;
    win->attached(win);
}

static void attach_on_detach(raw_window_t* win) {
    (void)wasmos_xfer_buffer_unmap(win->old_buffer);
    (void)wasmos_xfer_buffer_release(win->old_buffer);
    win->old_buffer = 0;
    attach_end(win, 0);
}

static void attach_on_attach(raw_window_t* win) {
    const int32_t st = answer(win);
    if (st != WASMOS_ERR_NONE) {
        (void)wasmos_xfer_buffer_unmap(win->new_buffer);
        (void)wasmos_xfer_buffer_release(win->new_buffer);
        attach_end(win, st);
        return;
    }
    win->old_buffer = win->buffer_id;
    win->buffer_id = win->new_buffer;
    win->borrow_id = win->new_borrow;
    win->mapped_base = ptr_cast(uint8_t, (uint32_t)win->new_mapped);
    win->stride_bytes = win->new_stride;
    win->damage_offset = win->new_damage;
    win->width = win->want_w;
    win->height = win->want_h;
    if (win->old_buffer > 0) {
        if (gfx_req(win,
                    g_reply_endpoint,
                    GFX_IPC_DETACH_SURFACE,
                    win->window_id,
                    win->old_buffer,
                    0,
                    0,
                    attach_on_detach) != 0)
            attach_on_detach(win);
        return;
    }
    attach_end(win, 0);
}

static void attach_on_spec(raw_window_t* win) {
    const int32_t st = answer(win);
    if (st != WASMOS_ERR_NONE) {
        attach_end(win, st);
        return;
    }
    const int32_t stride = win->reply.arg1;
    const int32_t surface_bytes = win->reply.arg2;
    if (surface_bytes <= 0) {
        attach_end(win, WASMOS_ERR_GFX_IO);
        return;
    }
    const int32_t damage_bytes = UI_MAX_DAMAGE_RECTS * (int32_t)sizeof(gfx_rect_t);
    const int32_t buffer_id = wasmos_xfer_buffer_acquire(surface_bytes + damage_bytes);
    if (buffer_id <= 0) {
        attach_end(win, buffer_id < 0 ? buffer_id : WASMOS_ERR_XFER_BUFFER_INTERNAL);
        return;
    }
    const int32_t borrow_id =
        wasmos_xfer_buffer_borrow(g_gfx_endpoint, buffer_id, WASMOS_BUFFER_GRANT_READ);
    const int32_t mapped = borrow_id > 0 ? wasmos_xfer_buffer_map(buffer_id) : -1;
    if (borrow_id <= 0 || mapped < 0) {
        (void)wasmos_xfer_buffer_release(buffer_id);
        attach_end(win,
                   borrow_id <= 0 ? (borrow_id < 0 ? borrow_id : WASMOS_ERR_XFER_BUFFER_INTERNAL)
                                  : mapped);
        return;
    }
    win->new_buffer = buffer_id;
    win->new_borrow = borrow_id;
    win->new_mapped = mapped;
    win->new_stride = stride;
    win->new_damage = surface_bytes;
    if (gfx_req(win,
                g_reply_endpoint,
                GFX_IPC_ATTACH_SURFACE,
                win->window_id,
                buffer_id,
                borrow_id,
                0,
                attach_on_attach) != 0) {
        (void)wasmos_xfer_buffer_unmap(buffer_id);
        (void)wasmos_xfer_buffer_release(buffer_id);
        attach_end(win, WASMOS_ERR_GFX_NO_REPLY);
    }
}

static void attach_start(raw_window_t* win, int32_t w, int32_t h, raw_step_fn attached) {
    win->want_w = w;
    win->want_h = h;
    win->attached = attached;
    if (gfx_req(win,
                g_reply_endpoint,
                GFX_IPC_GET_SURFACE_SPEC,
                win->window_id,
                0,
                0,
                0,
                attach_on_spec) != 0)
        attach_end(win, WASMOS_ERR_GFX_NO_REPLY);
}

/* ---- opening a raw window ---------------------------------------------------- */

/* Each window's title, and where its open continues. */
static const char* g_title[3];
static raw_step_fn g_opened[3];
static int win_index(raw_window_t* win) {
    return win == &g_ctx1 ? 0 : win == &g_ctx2 ? 1 : 2;
}

/* The title arrives through a page this app owns and lends READ to the
 * compositor for the request; released once it is answered. */
static void open_on_title(raw_window_t* win) {
    if (win->title_buffer > 0) {
        (void)wasmos_xfer_buffer_unmap(win->title_buffer);
        (void)wasmos_xfer_buffer_release(win->title_buffer);
        win->title_buffer = 0;
    }
    g_opened[win_index(win)](win);
}

static void open_on_attached(raw_window_t* win) {
    if (win->attach_status != 0) {
        g_opened[win_index(win)](win); /* the caller sees window_id but no surface */
        return;
    }
    const char* title = g_title[win_index(win)];
    const int32_t len = (int32_t)strlen(title);
    win->title_buffer = wasmos_xfer_buffer_acquire(PAGE_SIZE);
    const int32_t borrow_id =
        win->title_buffer > 0
            ? wasmos_xfer_buffer_borrow(g_gfx_endpoint, win->title_buffer, WASMOS_BUFFER_GRANT_READ)
            : -1;
    const int32_t mapped = borrow_id > 0 ? wasmos_xfer_buffer_map(win->title_buffer) : -1;
    if (mapped < 0) {
        open_on_title(win); /* untitled; the title is not what is under test */
        return;
    }
    uint8_t* ptr = ptr_cast(uint8_t, (uint32_t)mapped);
    memcpy(ptr, title, (size_t)len);
    ptr[len] = '\0';
    if (gfx_req(win,
                g_reply_endpoint,
                GFX_IPC_SET_WINDOW_TITLE,
                win->window_id,
                win->title_buffer,
                borrow_id,
                len,
                open_on_title) != 0)
        open_on_title(win);
}

static void open_on_create(raw_window_t* win) {
    if (answer(win) != WASMOS_ERR_NONE || win->reply.arg1 <= 0) {
        win->window_id = 0;
        g_opened[win_index(win)](win);
        return;
    }
    win->window_id = win->reply.arg1;
    attach_start(win, win->width, win->height, open_on_attached);
}

/* Create a w x h raw window from the loop's endpoint -- which makes that its
 * owner endpoint, for which its events are queued -- attach its first surface and
 * set its title. `opened` runs at the end; the window opened when window_id and
 * buffer_id are both set. */
static void open_start(raw_window_t* win, int32_t w, int32_t h, const char* title,
                       raw_step_fn opened) {
    memset(win, 0, sizeof(*win));
    win->width = w;
    win->height = h;
    g_title[win_index(win)] = title;
    g_opened[win_index(win)] = opened;
    if (gfx_req(win,
                g_reply_endpoint,
                GFX_IPC_CREATE_WINDOW,
                w,
                h,
                (int32_t)GFX_IPC_ABI_MAGIC,
                (int32_t)gfx_ipc_header_pack(GFX_IPC_ABI_VERSION, GFX_IPC_CREATE_WINDOW),
                open_on_create) != 0)
        opened(win);
}

static int window_opened(const raw_window_t* win) {
    return win->window_id > 0 && win->buffer_id > 0 && win->attach_status == 0;
}

static int present(raw_window_t* win, int32_t damage_count, int32_t damage_offset,
                   raw_step_fn then) {
    return gfx_req(win,
                   g_reply_endpoint,
                   GFX_IPC_PRESENT_WINDOW,
                   win->window_id,
                   win->buffer_id,
                   damage_count,
                   damage_offset,
                   then);
}

static void ui_demo_button_click(ui_context_t* ctx, int32_t component_id, void* user) {
    int32_t* click_count = (int32_t*)user;
    ui_component_t* root = ui_component_by_id(ctx, ctx->root_id);
    ui_component_t* label = ui_component_by_id(ctx, 2);
    ui_component_t* button = ui_component_by_id(ctx, 3);
    ui_component_t* checkbox = ui_component_by_id(ctx, 4);
    if (click_count) {
        (*click_count)++;
        printf("[test] libui demo click id=%d n=%d\n", (int)component_id, (int)*click_count);
    }
    if (root) {
        root->bg_color = (click_count && ((*click_count) & 1)) ? 0xFF253248u : 0xFF202833u;
    }
    if (label) {
        label->fg_color = (click_count && ((*click_count) & 1)) ? 0xFF9CE2FFu : 0xFFFFFFFFu;
    }
    if (button) {
        button->border_color = (click_count && ((*click_count) & 1)) ? 0xFF9CE2FFu : 0xFF536271u;
    }
    if (checkbox) {
        ui_component_set_text(ctx,
                              checkbox->id,
                              ui_component_get_checked(checkbox) ? "checkbox: on"
                                                                 : "checkbox: off");
    }
    ui_mark_dirty(ctx);
}

static ui_context_t g_libui_ctx;
static int32_t g_libui_click_count = 0;
static int32_t g_libui_button_id;
static int32_t g_libui_checkbox_id;
static int g_libui_located; /* the demo's position was asked for */

/* Where the demo is on screen, asked once its first frame was presented, so
 * the button's bounds are laid out. */
static void libui_demo_on_located(ui_context_t* ctx, int32_t status, int32_t x, int32_t y,
                                  void* user) {
    (void)user;
    const ui_component_t* b = ui_component_by_id(ctx, g_libui_button_id);
    const ui_component_t* cb = ui_component_by_id(ctx, g_libui_checkbox_id);
    if (status != WASMOS_ERR_NONE || !b || !cb) {
        printf("[test] libui demo locate failed: %s\n",
               wasmos_error_code_name((wasmos_error_code_t)status));
        return;
    }
    printf("[test] libui demo at %d %d button %d %d %d %d checkbox %d %d %d %d\n",
           (int)x,
           (int)y,
           (int)b->bounds.x,
           (int)b->bounds.y,
           (int)b->bounds.w,
           (int)b->bounds.h,
           (int)cb->bounds.x,
           (int)cb->bounds.y,
           (int)cb->bounds.w,
           (int)cb->bounds.h);
}

/* The demo window is open: its first frame is on its way. */
static void libui_demo_on_ready(ui_context_t* ctx, int32_t status, void* user) {
    (void)ctx;
    (void)user;
    if (status == WASMOS_ERR_NONE) {
        puts("[test] libui demo ready");
    } else {
        printf("[test] libui demo open failed: %s\n",
               wasmos_error_code_name((wasmos_error_code_t)status));
    }
}

static int start_libui_demo(int32_t proc_endpoint) {
    ui_context_t* ui = &g_libui_ctx;
    g_libui_click_count = 0;
    if (ui_open(ui, proc_endpoint, 520, 360, libui_demo_on_ready, NULL) != 0) {
        puts("[test] libui demo init failed");
        ui_destroy(ui);
        return -1;
    }
    (void)ui_window_set_title(ui, "libui demo");

    int32_t label = ui_component_create_label(ui);
    int32_t button = ui_component_create_button(ui);
    int32_t checkbox = ui_component_create_checkbox(ui);
    int32_t input = ui_component_create_text_input(ui);
    int32_t list = ui_component_create_list_view(ui);
    int32_t panel = ui_component_create_panel(ui);
    if (label < 0 || button < 0 || checkbox < 0 || input < 0 || list < 0 || panel < 0) {
        ui_destroy(ui);
        return -1;
    }
    ui_component_t* p = ui_component_by_id(ui, panel);
    ui_component_t* l = ui_component_by_id(ui, label);
    ui_component_t* b = ui_component_by_id(ui, button);
    ui_component_t* cb = ui_component_by_id(ui, checkbox);
    ui_component_t* ti = ui_component_by_id(ui, input);
    ui_component_t* lv = ui_component_by_id(ui, list);
    if (!p || !l || !b || !cb || !ti || !lv) {
        ui_destroy(ui);
        return -1;
    }
    p->preferred_h = 308;
    p->bg_color = 0xFF1A2230u;
    p->padding_px = 8;
    p->gap_px = 8;
    l->preferred_h = 28;
    l->bg_color = 0xFF2A3550u;
    b->preferred_h = 34;
    b->bg_color = 0xFF2A3550u;
    cb->preferred_h = 28;
    cb->bg_color = 0xFF243147u;
    cb->clickable = 1;
    ti->preferred_h = 30;
    ti->bg_color = 0xFF1D2838u;
    ti->border_color = 0xFF4C627D;
    ti->clickable = 1;
    lv->preferred_h = 92;
    lv->bg_color = 0xFF1A2534u;
    lv->border_color = 0xFF4C627D;
    lv->padding_px = 6;
    lv->gap_px = 4;
    (void)ui_component_list_append(ui, list, "list row 1");
    (void)ui_component_list_append(ui, list, "list row 2");
    (void)ui_component_list_append(ui, list, "list row 3");
    (void)ui_component_list_append(ui, list, "list row 4");
    (void)ui_component_list_append(ui, list, "list row 5");
    (void)ui_component_list_append(ui, list, "list row 6");
    (void)ui_component_list_append(ui, list, "list row 7");
    (void)ui_component_list_append(ui, list, "list row 8");
    ui_component_set_checked(ui, checkbox, 0);
    ui_component_set_text(ui, label, "libui component demo");
    ui_component_set_text(ui, button, "press me");
    ui_component_set_text(ui, checkbox, "checkbox: off");
    ui_component_set_text(ui, input, "type here");
    ui_component_set_button_action(ui, button, ui_demo_button_click, &g_libui_click_count);
    ui_component_set_button_action(ui, checkbox, ui_demo_button_click, &g_libui_click_count);
    g_libui_button_id = button;
    g_libui_checkbox_id = checkbox;
    g_libui_located = 0;
    (void)ui_component_append_child(ui, ui->root_id, panel);
    (void)ui_component_append_child(ui, panel, label);
    (void)ui_component_append_child(ui, panel, button);
    (void)ui_component_append_child(ui, panel, checkbox);
    (void)ui_component_append_child(ui, panel, input);
    (void)ui_component_append_child(ui, panel, list);
    ui_mark_dirty(ui);
    return 0;
}

/* Handle what the demo window's loop has queued and repaint, without parking:
 * this app's loop owns the wait. The demo's endpoint stays in that loop's
 * select set after the demo closes (a select set has no removal), so a closed
 * demo still has its queue emptied: an endpoint left holding messages keeps the
 * select ready, and the loop would spin on host calls, which are not
 * preempted, and starve every thread queued behind it. */
static int pump_libui_demo(void) {
    ui_context_t* ui = &g_libui_ctx;
    if (ui->event_endpoint <= 0)
        return 0;
    if (ui->close_requested) {
        (void)wasmos_sys_event_loop_drain(&ui->loop, 64);
        return 0;
    }
    if (ui_pump(ui) != 0)
        return -1;
    if (!g_libui_located && ui->presented_frames > 0) {
        g_libui_located = 1;
        const int32_t rc = ui_window_locate(ui, libui_demo_on_located, NULL);
        if (rc != WASMOS_ERR_NONE)
            printf("[test] libui demo locate failed: %s\n",
                   wasmos_error_code_name((wasmos_error_code_t)rc));
    }
    return 0;
}

static void stop_libui_demo(void) {
    ui_context_t* ui = &g_libui_ctx;
    if (ui->event_endpoint > 0) {
        ui_destroy(ui);
        puts("[test] libui demo done");
    }
}

/* ---- the scripted sequence -------------------------------------------------- */

static int32_t g_frame;
static int32_t g_damage_offset;
static int g_w1_focused; /* window 1 has had its first FOCUS_GAINED */
static int g_focus_wait; /* the script waits for it */
static int g_waiting;    /* all three windows up: the event-driven phase */
static int g_libui_started;
static int g_detach_round; /* 0: withdraw the surfaces, 1: withdraw them again */
static int g_detach_index;

static void s1_focused(void);
static void s2_frame(raw_window_t* win);
static void s3_opened(raw_window_t* win);

static void s2_presented(raw_window_t* win) {
    if (answer(win) != WASMOS_ERR_NONE) {
        fail("[test] gfx smoke present-loop failed", GFX_SMOKE_E_PRESENT_LOOP);
        return;
    }
    g_frame++;
    s2_frame(win);
}

/* GFX_FRAME_COUNT frames into the resized surface, each with its damage
 * rectangle, then window 2. */
static void s2_frame(raw_window_t* win) {
    if (g_frame >= GFX_FRAME_COUNT) {
        puts("[test] gfx smoke visible done");
        open_start(&g_ctx2, GFX2_W, GFX2_H, "gfx smoke 2", s3_opened);
        return;
    }
    fill_pattern(
        win->mapped_base, GFX_RESIZE_W, GFX_RESIZE_H, win->stride_bytes, (uint32_t)g_frame + 2u);
    if (present(win, 1, g_damage_offset, s2_presented) != 0)
        fail("[test] gfx smoke present-loop failed", GFX_SMOKE_E_PRESENT_LOOP);
}

/* The surface is re-acquired at the new size rather than resized: a borrowed
 * buffer is never mutated, so a resize attaches a new one and withdraws the
 * old. */
static void s2_attached(raw_window_t* win) {
    if (win->attach_status != 0) {
        /* The reason, not just the fact: this failure is intermittent, so a log
         * line saying only that it happened cannot be acted on after the fact. */
        printf("[test] gfx smoke resize-alloc failed: %s\n",
               wasmos_error_code_name((wasmos_error_code_t)win->attach_status));
        if (g_exit < 0)
            g_exit = GFX_SMOKE_E_ALLOC1;
        return;
    }
    g_damage_offset = write_full_damage_rect(win, GFX_RESIZE_W, GFX_RESIZE_H);
    if (g_damage_offset < 0) {
        if (g_exit < 0)
            g_exit = GFX_SMOKE_E_DAMAGE;
        return;
    }
    puts("[test] gfx smoke visible start");
    g_frame = 0;
    s2_frame(win);
}

static void s2_resized(raw_window_t* win) {
    if (answer(win) != WASMOS_ERR_NONE) {
        fail("[test] gfx smoke resize failed", GFX_SMOKE_E_RESIZE);
        return;
    }
    attach_start(win, GFX_RESIZE_W, GFX_RESIZE_H, s2_attached);
}

/* Window 1 has the focus its first frame gave it: resize it. */
static void s1_focused(void) {
    if (gfx_req(&g_ctx1,
                g_reply_endpoint,
                GFX_IPC_RESIZE_WINDOW,
                g_ctx1.window_id,
                GFX_RESIZE_W,
                GFX_RESIZE_H,
                0,
                s2_resized) != 0)
        fail("[test] gfx smoke resize failed", GFX_SMOKE_E_RESIZE);
}

static void s1_presented(raw_window_t* win) {
    if (answer(win) != WASMOS_ERR_NONE) {
        fail("[test] gfx smoke present1 failed", GFX_SMOKE_E_PRESENT0);
        return;
    }
    /* The first frame focuses the window; the event and this answer arrive on
     * different endpoints, so either may come first. */
    if (g_w1_focused) {
        s1_focused();
    } else {
        g_focus_wait = 1;
    }
}

static void s1_opened(raw_window_t* win) {
    if (!window_opened(win)) {
        fail("[test] gfx smoke create failed", GFX_SMOKE_E_CREATE);
        return;
    }
    win->pattern_phase = 90u; /* what a later resize repaints with */
    fill_pattern(win->mapped_base, GFX_W, GFX_H, win->stride_bytes, 1);
    if (present(win, 0, 0, s1_presented) != 0)
        fail("[test] gfx smoke present1 failed", GFX_SMOKE_E_PRESENT0);
}

static void s4_located(raw_window_t* win) {
    if (answer(win) == WASMOS_ERR_NONE) {
        printf("[test] gfx smoke window 3 at %d %d\n", (int)win->reply.arg1, (int)win->reply.arg2);
    } else {
        printf("[test] gfx smoke window 3 locate failed: %s\n",
               wasmos_error_code_name((wasmos_error_code_t)answer(win)));
    }
    if (start_libui_demo(g_proc_endpoint) != 0) {
        fail("[test] libui demo failed", GFX_SMOKE_E_LIBUI);
        return;
    }
    g_libui_started = 1;
    /* The demo's own loop drains its endpoint (pump_libui_demo); in this
     * loop's select set it only wakes the park, and the bounded park keeps the
     * demo's text hold turning. */
    (void)wasmos_ipc_select_add(g_loop.select_id, g_libui_ctx.event_endpoint);
    g_loop.poll_timeout_ms = 200;
    g_waiting = 1;
    puts("[test] gfx smoke waiting close-request x3");
}

/* All three windows are up: report where the third one is, then open the
 * libui demo. */
static void s4_presented(raw_window_t* win) {
    if (answer(win) != WASMOS_ERR_NONE) {
        fail("[test] gfx smoke present3 failed", GFX_SMOKE_E_PRESENT_LOOP);
        return;
    }
    if (gfx_req(win,
                g_reply_endpoint,
                GFX_IPC_GET_WINDOW_POSITION,
                win->window_id,
                0,
                0,
                0,
                s4_located) != 0) {
        win->reply.type = 0; /* no answer: s4_located reports the failure */
        s4_located(win);
    }
}

static void s4_opened(raw_window_t* win) {
    if (!window_opened(win)) {
        fail("[test] gfx smoke create3 failed", GFX_SMOKE_E_CREATE);
        return;
    }
    win->logo = 1;
    fill_wasmos_logo(win->mapped_base, GFX3_W, GFX3_H, win->stride_bytes);
    if (present(win, 0, 0, s4_presented) != 0)
        fail("[test] gfx smoke present3 failed", GFX_SMOKE_E_PRESENT_LOOP);
}

static void s3_presented(raw_window_t* win) {
    if (answer(win) != WASMOS_ERR_NONE) {
        fail("[test] gfx smoke present2 failed", GFX_SMOKE_E_PRESENT_LOOP);
        return;
    }
    open_start(&g_ctx3, GFX3_W, GFX3_H, "gfx smoke 3", s4_opened);
}

static void s3_opened(raw_window_t* win) {
    if (!window_opened(win)) {
        fail("[test] gfx smoke create2 failed", GFX_SMOKE_E_CREATE);
        return;
    }
    win->pattern_phase = 120u;
    fill_pattern(win->mapped_base, GFX2_W, GFX2_H, win->stride_bytes, 42u);
    if (present(win, 0, 0, s3_presented) != 0)
        fail("[test] gfx smoke present2 failed", GFX_SMOKE_E_PRESENT_LOOP);
}

/* ---- the refusals, once every window is closed -------------------------------- */

static void detach_next(raw_window_t* unused);

static void detach_done(raw_window_t* win) {
    if (g_detach_round == 0 && answer(win) != WASMOS_ERR_NONE) {
        fail("[test] gfx smoke detach failed", GFX_SMOKE_E_RELEASE1);
        return;
    }
    /* A second detach of a buffer this client no longer lends must be
     * rejected, which is what stops a stale id reaching the compositor's slot
     * table. */
    if (g_detach_round == 1 && answer(win) != WASMOS_ERR_GFX_INVALID) {
        fail("[test] gfx smoke detach deny failed", GFX_SMOKE_E_RELEASE2);
        return;
    }
    detach_next(win);
}

static void detach_next(raw_window_t* unused) {
    (void)unused;
    raw_window_t* wins[3] = {&g_ctx1, &g_ctx2, &g_ctx3};
    if (g_detach_index == 3) {
        if (g_detach_round == 1) {
            puts("[test] gfx smoke app ok");
            puts("[test] gfx smoke main done");
            g_exit = 0;
            return;
        }
        g_detach_round = 1;
        g_detach_index = 0;
    }
    raw_window_t* win = wins[g_detach_index++];
    if (gfx_req(win,
                g_reply_endpoint,
                GFX_IPC_DETACH_SURFACE,
                win->window_id,
                win->buffer_id,
                0,
                0,
                detach_done) != 0)
        fail("[test] gfx smoke detach failed", GFX_SMOKE_E_RELEASE1);
}

static void deny_resized(raw_window_t* win) {
    if (answer(win) != WASMOS_ERR_GFX_INVALID) {
        fail("[test] gfx smoke post-destroy deny failed", GFX_SMOKE_E_POST_DESTROY);
        return;
    }
    /* Withdraw each surface, then assert the refusal of a second withdrawal. */
    g_detach_round = 0;
    g_detach_index = 0;
    detach_next(win);
}

static void deny_presented(raw_window_t* win) {
    if (answer(win) != WASMOS_ERR_GFX_INVALID) {
        fail("[test] gfx smoke invalid-buffer deny failed", GFX_SMOKE_E_INVALID_DENY);
        return;
    }
    if (gfx_req(win,
                g_reply_endpoint,
                GFX_IPC_RESIZE_WINDOW,
                win->window_id,
                200,
                120,
                0,
                deny_resized) != 0)
        fail("[test] gfx smoke post-destroy deny failed", GFX_SMOKE_E_POST_DESTROY);
}

static void deny_start(void) {
    if (gfx_req(&g_ctx1,
                g_reply_endpoint,
                GFX_IPC_PRESENT_WINDOW,
                g_ctx1.window_id,
                g_ctx1.buffer_id + 1,
                0,
                0,
                deny_presented) != 0)
        fail("[test] gfx smoke invalid-buffer deny failed", GFX_SMOKE_E_INVALID_DENY);
}

/* ---- the event-driven phase ---------------------------------------------------- */

static void chain_idle(raw_window_t* win);

static void close_done(raw_window_t* win) {
    if (answer(win) != WASMOS_ERR_NONE) {
        char msg[64];
        snprintf(msg, sizeof(msg), "[test] gfx smoke destroy%d failed", win_index(win) + 1);
        fail(msg, GFX_SMOKE_E_DESTROY);
        return;
    }
    win->closed = 1;
    if (g_ctx1.closed && g_ctx2.closed && g_ctx3.closed) {
        deny_start();
    }
}

static void close_start(raw_window_t* win) {
    win->close_pending = 0;
    if (gfx_req(
            win, g_reply_endpoint, GFX_IPC_DESTROY_WINDOW, win->window_id, 0, 0, 0, close_done) !=
        0) {
        char msg[64];
        snprintf(msg, sizeof(msg), "[test] gfx smoke destroy%d failed", win_index(win) + 1);
        fail(msg, GFX_SMOKE_E_DESTROY);
    }
}

static void realloc_presented(raw_window_t* win) {
    if (answer(win) != WASMOS_ERR_NONE) {
        puts(win->logo ? "[test] gfx smoke resize3 present failed"
                       : "[test] gfx smoke resize present failed");
    }
    chain_idle(win);
}

static void realloc_attached(raw_window_t* win) {
    if (win->attach_status != 0) {
        printf(win->logo ? "[test] gfx smoke resize3 alloc failed: %s\n"
                         : "[test] gfx smoke resize alloc failed: %s\n",
               wasmos_error_code_name((wasmos_error_code_t)win->attach_status));
        chain_idle(win);
        return;
    }
    if (win->logo && win->width >= 500 && win->height >= 500) {
        fill_wasmos_logo(win->mapped_base, win->width, win->height, win->stride_bytes);
    } else {
        fill_pattern(win->mapped_base,
                     win->width,
                     win->height,
                     win->stride_bytes,
                     win->logo ? 77u : win->pattern_phase);
    }
    if (present(win, 0, 0, realloc_presented) != 0) {
        realloc_presented(win);
    }
}

static void realloc_start(raw_window_t* win, int32_t w, int32_t h) {
    win->realloc_pending_w = 0;
    win->realloc_pending_h = 0;
    attach_start(win, w, h, realloc_attached);
}

/* A window's chain is done: a close or a resize that arrived meanwhile goes
 * next. */
static void chain_idle(raw_window_t* win) {
    if (win->close_pending) {
        close_start(win);
    } else if (win->realloc_pending_w > 0 && !win->closed) {
        realloc_start(win, win->realloc_pending_w, win->realloc_pending_h);
    }
}

/* Every fetched event of a raw window: window_id names the window. */
static void on_gfx_event(void* user, const gfx_event_record_t* ev) {
    (void)user;
    raw_window_t* win = window_by_id(ev->window_id);
    if (!win)
        return;
    const int32_t type = ev->event_type;
    const int32_t a2 = ev->arg1;
    const int32_t a3 = ev->arg2;
    if (type == GFX_EVENT_KEY) {
        /* arg1 = code point, arg2 = flags, arg3 = scancode (gfx_ipc.h). */
        char kmsg[96];
        int kn = snprintf(kmsg,
                          sizeof(kmsg),
                          "[test] gfx smoke event key cp=%d sc=%d flags=%d\n",
                          ev->arg1,
                          ev->arg3,
                          ev->arg2);
        if (kn > 0)
            (void)putsn(kmsg, (size_t)kn);
    } else if (type == GFX_EVENT_FOCUS_GAINED) {
        printf("[test] gfx smoke window %d focused\n", win_index(win) + 1);
        if (win == &g_ctx1 && !g_w1_focused) {
            g_w1_focused = 1;
            puts("[test] gfx smoke event focus-gained");
            if (g_focus_wait) {
                g_focus_wait = 0;
                s1_focused();
            }
        }
    } else if (type == GFX_EVENT_FOCUS_LOST) {
#if GFX_SMOKE_TRACE
        puts("[test] gfx smoke event focus-lost");
#endif
    } else if (type == GFX_EVENT_CLOSE_REQUEST) {
        puts("[test] gfx smoke event close-request");
        if (g_waiting && !win->closed && a2 == win->window_id) {
            if (win->then) {
                win->close_pending = 1;
            } else {
                close_start(win);
            }
        }
    } else if (type == GFX_EVENT_RESIZE) {
        const int32_t rw = a3 & 0xFFFF;
        const int32_t rh = (a3 >> 16) & 0xFFFF;
        char rmsg[128];
        int rn = snprintf(
            rmsg, sizeof(rmsg), "[test] gfx smoke event resize win=%d w=%d h=%d\n", a2, rw, rh);
        if (rn > 0)
            (void)putsn(rmsg, (size_t)rn);
        if (g_waiting && !win->closed && rw > 0 && rh > 0) {
            if (win->then) {
                win->realloc_pending_w = rw;
                win->realloc_pending_h = rh;
            } else {
                realloc_start(win, rw, rh);
            }
        }
    }
    /* Pointer events arrive per motion sample; logging them would bury the
     * events the tests assert on. */
}

static void on_gfx_bound(void* user, wasmos_sys_svc_watch_t* watch, int32_t endpoint) {
    (void)user;
    wasmos_sys_svc_watch_stop(watch);
    g_gfx_endpoint = endpoint;
    if (wasmos_gfx_events_bind(&g_events, endpoint) != 0) {
        fail("[test] gfx smoke no-gfx", GFX_SMOKE_E_NO_GFX);
        return;
    }
    open_start(&g_ctx1, GFX_W, GFX_H, "gfx smoke 1", s1_opened);
}

static void on_gfx_watch_failed(void* user, wasmos_sys_svc_watch_t* watch, int32_t status) {
    (void)user;
    (void)watch;
    (void)status;
    fail("[test] gfx smoke no-gfx", GFX_SMOKE_E_NO_GFX);
}

int main(int argc, char** argv) {
    (void)argc;
    (void)argv;
    puts("[test] gfx smoke main start");

    g_proc_endpoint = wasmos_startup_arg(0);
    g_reply_endpoint = wasmos_ipc_create_endpoint();
    if (g_proc_endpoint <= 0 || g_reply_endpoint < 0) {
        puts("[test] gfx smoke setup failed");
        return GFX_SMOKE_E_SETUP;
    }
    wasmos_sys_event_loop_init(&g_loop, g_reply_endpoint, GFX_REQ_BASE);
    g_ctx1.attached = g_ctx2.attached = g_ctx3.attached = NULL;
    if (wasmos_gfx_events_init(&g_events, &g_loop, g_reply_endpoint, on_gfx_event, NULL) != 0 ||
        wasmos_sys_svc_watch_set_init(&g_watches, &g_loop, g_proc_endpoint) != 0 ||
        wasmos_sys_svc_watch_start(
            &g_watches, &g_gfx_watch, "gfx", 0, on_gfx_bound, on_gfx_watch_failed, NULL) != 0) {
        puts("[test] gfx smoke setup failed");
        return GFX_SMOKE_E_SETUP;
    }

    while (g_exit < 0) {
        (void)wasmos_sys_event_loop_poll(&g_loop, 32);
        if (g_libui_started && pump_libui_demo() != 0) {
            fail("[test] libui demo pump failed", GFX_SMOKE_E_LIBUI);
        }
    }
    if (g_libui_started)
        stop_libui_demo();
    return g_exit;
}
