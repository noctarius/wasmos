/* gfx_smoke - compositor and libui exercise, and the reference for how a C app
 * drives the gfx service.
 *
 * Two levels are demonstrated side by side. Three windows are created and
 * painted by hand at the raw protocol level (raw_window_t), and a fourth is a
 * pure libui component demo (label, button, checkbox, text input, list view
 * inside a panel) opened with ui_open and driven by ui_pump from this app's
 * own wait loop.
 *
 * TODO: the raw-protocol sequence below is a scripted test and waits for every
 * compositor reply (send_gfx is a blocking call); converting it is part of the
 * synchronous request/reply removal tracked in docs/TASKS.md.
 *
 * The raw painting sequence an app author has to get right:
 *   1. GFX_IPC_GET_SURFACE_SPEC reports the stride and byte size the surface
 *      must satisfy; the compositor allocates nothing;
 *   2. acquire a transfer buffer of at least that size, lend it READ to the
 *      compositor, map it, and register it with GFX_IPC_ATTACH_SURFACE;
 *   3. write ARGB32 pixels through that mapping — no write-back call, because
 *      the mapping IS the surface's frames on both runtimes;
 *   4. GFX_IPC_PRESENT_WINDOW to publish the buffer;
 *   5. on a resize event, attach a new surface at the new spec and withdraw the
 *      old one; a borrowed buffer is never mutated in place.
 * A damage rectangle rides inside the surface itself at ctx->damage_offset, so
 * it needs no second buffer and no grant: the compositor reads it through the
 * mapping it already holds.
 *
 * The run also asserts the refusal paths: presenting an unknown buffer id,
 * presenting after the window is destroyed, and releasing a buffer twice must
 * all be rejected.
 *
 * Prints "[test] gfx smoke app ok" on success; every failure exits with a
 * distinct GFX_SMOKE_E_* code so the failing stage is identifiable from the
 * status alone.
 *
 * While waiting it echoes every key event to serial, which is the observable
 * channel keyboard-delivery tests match on.
 *
 * Preconditions: the "gfx" and "font" services must be running, and the test
 * harness must close all three raw windows — the app does not exit until it has
 * seen a close request for each. */
#include <stdint.h>
#include "stdio.h"
#include "wasmos/api.h"
#include "wasmos/gfx_ipc.h"
#include "wasmos/ipc.h"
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

typedef struct {
    int32_t status;
    int32_t arg1;
    int32_t arg2;
    int32_t arg3;
} gfx_reply_t;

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
    GFX_SMOKE_E_EVENT_CLOSE = 32
};

/* One raw-protocol window: its id, the endpoint its events are pushed to (the
 * source of its CREATE_WINDOW), and the surface it currently lends. */
typedef struct {
    int32_t window_id;
    int32_t event_endpoint;
    int32_t buffer_id;
    int32_t borrow_id;
    uint8_t* mapped_base;
    int32_t stride_bytes;
    int32_t damage_offset; /* byte offset of the damage list inside the surface */
    int32_t width;
    int32_t height;
} raw_window_t;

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

static int send_gfx(int32_t gfx_ep, int32_t reply_ep, int32_t req_id, int32_t opcode, int32_t arg0,
                    int32_t arg1, int32_t arg2, int32_t arg3, gfx_reply_t* out) {
    wasmos_ipc_message_t resp;
    if (wasmos_ipc_call(gfx_ep, reply_ep, opcode, req_id, arg0, arg1, arg2, arg3, &resp) != 0) {
        return -1;
    }
    if (resp.type != GFX_IPC_RESP && resp.type != GFX_IPC_ERROR) {
        return -1;
    }
    if (out) {
        out->status = resp.arg0;
        out->arg1 = resp.arg1;
        out->arg2 = resp.arg2;
        out->arg3 = resp.arg3;
    }
    return 0;
}

/* Drain one compositor-pushed GFX_IPC_PUSH_EVENT from a window's event endpoint
 * into `out`, where arg1 is the GFX_EVENT_* type, arg2 the window id and arg3
 * the per-event payload. Never blocks: returns 0 once an event has been drained,
 * -1 when the endpoint is empty or the message is not a pushed event. */
static int recv_gfx_event(int32_t event_ep, gfx_reply_t* out) {
    if (wasmos_ipc_drain(event_ep) <= 0) {
        return -1;
    }
    wasmos_ipc_message_t m;
    wasmos_ipc_message_read_last(&m);
    if (m.type != GFX_IPC_PUSH_EVENT) {
        return -1;
    }
    out->status = WASMOS_ERR_NONE;
    out->arg1 = (int32_t)m.arg1;
    out->arg2 = (int32_t)m.arg2;
    out->arg3 = (int32_t)m.arg3;
    return 0;
}

/* Attach a new surface of new_w x new_h to `win` and withdraw the one it lent
 * before: GET_SURFACE_SPEC, acquire + lend READ + map a buffer of that size
 * (plus the damage list past the pixels), ATTACH_SURFACE, then DETACH and
 * release the old one. A borrowed buffer is never resized in place. Returns 0
 * or the packed reason it failed, leaving the old surface in place. */
static int32_t raw_surface_attach(raw_window_t* win, int32_t gfx_ep, int32_t reply_ep, int32_t* req,
                                  int32_t new_w, int32_t new_h) {
    gfx_reply_t reply;
    if (send_gfx(gfx_ep,
                 reply_ep,
                 (*req)++,
                 GFX_IPC_GET_SURFACE_SPEC,
                 win->window_id,
                 0,
                 0,
                 0,
                 &reply) != 0) {
        return WASMOS_ERR_GFX_NO_REPLY;
    }
    if (reply.status != WASMOS_ERR_NONE) {
        return reply.status;
    }
    const int32_t stride = reply.arg1;
    const int32_t surface_bytes = reply.arg2;
    if (surface_bytes <= 0) {
        return WASMOS_ERR_GFX_IO;
    }
    const int32_t damage_bytes = UI_MAX_DAMAGE_RECTS * (int32_t)sizeof(gfx_rect_t);
    const int32_t buffer_id = wasmos_xfer_buffer_acquire(surface_bytes + damage_bytes);
    if (buffer_id <= 0) {
        return buffer_id < 0 ? buffer_id : WASMOS_ERR_XFER_BUFFER_INTERNAL;
    }
    const int32_t borrow_id =
        wasmos_xfer_buffer_borrow(gfx_ep, buffer_id, WASMOS_BUFFER_GRANT_READ);
    const int32_t mapped = borrow_id > 0 ? wasmos_xfer_buffer_map(buffer_id) : -1;
    if (borrow_id <= 0 || mapped < 0) {
        (void)wasmos_xfer_buffer_release(buffer_id);
        return borrow_id <= 0 ? (borrow_id < 0 ? borrow_id : WASMOS_ERR_XFER_BUFFER_INTERNAL)
                              : mapped;
    }
    if (send_gfx(gfx_ep,
                 reply_ep,
                 (*req)++,
                 GFX_IPC_ATTACH_SURFACE,
                 win->window_id,
                 buffer_id,
                 borrow_id,
                 0,
                 &reply) != 0 ||
        reply.status != WASMOS_ERR_NONE) {
        (void)wasmos_xfer_buffer_unmap(buffer_id);
        (void)wasmos_xfer_buffer_release(buffer_id);
        return reply.status != WASMOS_ERR_NONE ? reply.status : WASMOS_ERR_GFX_NO_REPLY;
    }
    if (win->buffer_id > 0) {
        (void)send_gfx(gfx_ep,
                       reply_ep,
                       (*req)++,
                       GFX_IPC_DETACH_SURFACE,
                       win->window_id,
                       win->buffer_id,
                       0,
                       0,
                       &reply);
        (void)wasmos_xfer_buffer_unmap(win->buffer_id);
        (void)wasmos_xfer_buffer_release(win->buffer_id);
    }
    win->buffer_id = buffer_id;
    win->borrow_id = borrow_id;
    win->mapped_base = ptr_cast(uint8_t, (uint32_t)mapped);
    win->stride_bytes = stride;
    win->damage_offset = surface_bytes;
    win->width = new_w;
    win->height = new_h;
    return 0;
}

/* Create a w x h raw window whose events are pushed to a new endpoint of its
 * own, and attach its first surface. Returns 0, or -1 on any failure. */
static int raw_window_open(raw_window_t* win, int32_t gfx_ep, int32_t reply_ep, int32_t* req,
                           int32_t w, int32_t h) {
    gfx_reply_t reply;
    memset(win, 0, sizeof(*win));
    win->event_endpoint = wasmos_ipc_create_endpoint();
    if (win->event_endpoint < 0) {
        return -1;
    }
    /* Sent from the event endpoint, which makes it the window's owner endpoint:
     * the compositor pushes this window's events there. */
    if (send_gfx(gfx_ep,
                 win->event_endpoint,
                 (*req)++,
                 GFX_IPC_CREATE_WINDOW,
                 w,
                 h,
                 (int32_t)GFX_IPC_ABI_MAGIC,
                 (int32_t)gfx_ipc_header_pack(GFX_IPC_ABI_VERSION, GFX_IPC_CREATE_WINDOW),
                 &reply) != 0 ||
        reply.status != WASMOS_ERR_NONE || reply.arg1 <= 0) {
        return -1;
    }
    win->window_id = reply.arg1;
    return raw_surface_attach(win, gfx_ep, reply_ep, req, w, h) == 0 ? 0 : -1;
}

/* Set a raw window's title through a page this app owns and lends READ to the
 * compositor for the request. */
static void raw_set_title(raw_window_t* win, int32_t gfx_ep, int32_t reply_ep, int32_t* req,
                          const char* title) {
    gfx_reply_t reply;
    const int32_t len = (int32_t)strlen(title);
    const int32_t buffer_id = wasmos_xfer_buffer_acquire(PAGE_SIZE);
    if (buffer_id <= 0) {
        return;
    }
    const int32_t borrow_id =
        wasmos_xfer_buffer_borrow(gfx_ep, buffer_id, WASMOS_BUFFER_GRANT_READ);
    const int32_t mapped = borrow_id > 0 ? wasmos_xfer_buffer_map(buffer_id) : -1;
    if (mapped >= 0) {
        uint8_t* ptr = ptr_cast(uint8_t, (uint32_t)mapped);
        memcpy(ptr, title, (size_t)len);
        ptr[len] = '\0';
        (void)send_gfx(gfx_ep,
                       reply_ep,
                       (*req)++,
                       GFX_IPC_SET_WINDOW_TITLE,
                       win->window_id,
                       buffer_id,
                       borrow_id,
                       len,
                       &reply);
        (void)wasmos_xfer_buffer_unmap(buffer_id);
    }
    (void)wasmos_xfer_buffer_release(buffer_id);
}

static int poll_gfx_focus_event(int32_t event_ep, int32_t expected_window_id) {
    for (int i = 0; i < 96; ++i) {
        if (wasmos_ipc_select_one(event_ep) != 1) {
            continue; /* spurious wake */
        }
        wasmos_ipc_message_t m;
        wasmos_ipc_message_read_last(&m);
        if (m.type != GFX_IPC_PUSH_EVENT) {
            continue;
        }
        if (m.arg1 == GFX_EVENT_FOCUS_GAINED && (int32_t)m.arg2 == expected_window_id) {
            puts("[test] gfx smoke event focus-gained");
            return 0;
        }
    }
    return -1;
}

static int poll_gfx_events_once(int32_t event_ep, int32_t* out_close_window_id) {
    gfx_reply_t ev;
    if (recv_gfx_event(event_ep, &ev) != 0) {
        return 0; /* nothing pending */
    }
    if (ev.arg1 == GFX_EVENT_KEY) {
        char msg[96];
        int n = snprintf(
            msg, sizeof(msg), "[test] gfx smoke event key sc=%d flags=%d\n", ev.arg2, ev.arg3);
        if (n > 0) {
            (void)putsn(msg, (size_t)n);
        }
    } else if (ev.arg1 == GFX_EVENT_FOCUS_GAINED) {
#if GFX_SMOKE_TRACE
        puts("[test] gfx smoke event focus-gained");
#endif
    } else if (ev.arg1 == GFX_EVENT_FOCUS_LOST) {
#if GFX_SMOKE_TRACE
        puts("[test] gfx smoke event focus-lost");
#endif
    } else if (ev.arg1 == GFX_EVENT_POINTER) {
        /* Pointer events arrive per motion sample; logging them would bury the
         * events the test actually asserts on. */
    } else if (ev.arg1 == GFX_EVENT_CLOSE_REQUEST) {
        puts("[test] gfx smoke event close-request");
        if (out_close_window_id) {
            *out_close_window_id = ev.arg2;
        }
        return 1;
    } else if (ev.arg1 == GFX_EVENT_RESIZE) {
        int32_t rw = (int32_t)(ev.arg3 & 0xFFFF);
        int32_t rh = (int32_t)((ev.arg3 >> 16) & 0xFFFF);
        char msg[128];
        int n = snprintf(
            msg, sizeof(msg), "[test] gfx smoke event resize win=%d w=%d h=%d\n", ev.arg2, rw, rh);
        if (n > 0) {
            (void)putsn(msg, (size_t)n);
        }
    }
    return 0;
}

static int handle_resize_realloc_logo(int32_t gfx_ep, int32_t reply_ep, int32_t* req,
                                      raw_window_t* ctx, int32_t new_w, int32_t new_h) {
    gfx_reply_t reply;
    if (new_w <= 0 || new_h <= 0) {
        return -1;
    }
    const int32_t alloc_rc = raw_surface_attach(ctx, gfx_ep, reply_ep, req, new_w, new_h);
    if (alloc_rc != 0) {
        printf("[test] gfx smoke resize3 alloc failed: %s\n",
               wasmos_error_code_name((wasmos_error_code_t)alloc_rc));
        return -1;
    }
    if (new_w >= 500 && new_h >= 500) {
        if (fill_wasmos_logo(ctx->mapped_base, new_w, new_h, ctx->stride_bytes) != 0) {
            return -1;
        }
    } else {
        if (fill_pattern(ctx->mapped_base, new_w, new_h, ctx->stride_bytes, 77u) != 0) {
            return -1;
        }
    }
    if (send_gfx(gfx_ep,
                 reply_ep,
                 (*req)++,
                 GFX_IPC_PRESENT_WINDOW,
                 ctx->window_id,
                 ctx->buffer_id,
                 0,
                 0,
                 &reply) != 0 ||
        reply.status != WASMOS_ERR_NONE) {
        puts("[test] gfx smoke resize3 present failed");
        return -1;
    }
    return 0;
}

static int handle_resize_realloc(int32_t gfx_ep, int32_t reply_ep, int32_t* req, raw_window_t* ctx,
                                 int32_t new_w, int32_t new_h, uint32_t phase) {
    gfx_reply_t reply;
    if (new_w <= 0 || new_h <= 0) {
        return -1;
    }
    const int32_t alloc_rc = raw_surface_attach(ctx, gfx_ep, reply_ep, req, new_w, new_h);
    if (alloc_rc != 0) {
        printf("[test] gfx smoke resize alloc failed: %s\n",
               wasmos_error_code_name((wasmos_error_code_t)alloc_rc));
        return -1;
    }
    if (fill_pattern(ctx->mapped_base, new_w, new_h, ctx->stride_bytes, phase) != 0) {
        puts("[test] gfx smoke resize paint failed");
        return -1;
    }
    if (send_gfx(gfx_ep,
                 reply_ep,
                 (*req)++,
                 GFX_IPC_PRESENT_WINDOW,
                 ctx->window_id,
                 ctx->buffer_id,
                 0,
                 0,
                 &reply) != 0 ||
        reply.status != WASMOS_ERR_NONE) {
        puts("[test] gfx smoke resize present failed");
        return -1;
    }
    return 0;
}

static void ui_demo_button_click(ui_context_t* ctx, int32_t component_id, void* user) {
    (void)component_id;
#if GFX_SMOKE_TRACE
    puts("[dbg-libui] on_click fired");
#endif
    int32_t* click_count = (int32_t*)user;
    ui_component_t* root = ui_component_by_id(ctx, ctx->root_id);
    ui_component_t* label = ui_component_by_id(ctx, 2);
    ui_component_t* button = ui_component_by_id(ctx, 3);
    ui_component_t* checkbox = ui_component_by_id(ctx, 4);
    if (click_count) {
        (*click_count)++;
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
 * this app's own wait loop owns the wait. The demo's endpoint stays in that
 * loop's select set after the demo closes (a select set has no removal), so a
 * closed demo still has its queue emptied: an endpoint left holding messages
 * keeps the select ready, and the wait loop would spin on host calls, which
 * are not preempted, and starve every thread queued behind it. */
static int pump_libui_demo(void) {
    ui_context_t* ui = &g_libui_ctx;
    if (ui->event_endpoint <= 0)
        return 0;
    if (ui->close_requested) {
        (void)wasmos_sys_event_loop_drain(&ui->loop, 64);
        return 0;
    }
    return ui_pump(ui) != 0 ? -1 : 0;
}

static void stop_libui_demo(void) {
    ui_context_t* ui = &g_libui_ctx;
    if (ui->event_endpoint > 0) {
        ui_destroy(ui);
        puts("[test] libui demo done");
    }
}

int main(int argc, char** argv) {
    (void)argc;
    (void)argv;
    puts("[test] gfx smoke main start");

    int32_t proc_endpoint = wasmos_startup_arg(0);
    int32_t reply_ep = wasmos_ipc_create_endpoint();
    int32_t gfx_ep = -1;
    int32_t req = GFX_REQ_BASE;
    gfx_reply_t reply;
    int32_t damage_offset;
    int32_t libui_started = 0;

    if (proc_endpoint <= 0 || reply_ep < 0) {
        puts("[test] gfx smoke setup failed");
        return GFX_SMOKE_E_SETUP;
    }

    for (int spins = 0; spins < 2048; ++spins) {
        gfx_ep = wasmos_svc_lookup(proc_endpoint, reply_ep, "gfx", req++);
        if (gfx_ep >= 0) {
            break;
        }
        (void)wasmos_sched_yield();
    }
    if (gfx_ep < 0) {
        puts("[test] gfx smoke no-gfx");
        return GFX_SMOKE_E_NO_GFX;
    }

    /* --- win1: open, then the raw resize test sequence --- */
    if (raw_window_open(&g_ctx1, gfx_ep, reply_ep, &req, GFX_W, GFX_H) != 0) {
        puts("[test] gfx smoke create failed");
        return GFX_SMOKE_E_CREATE;
    }
    raw_set_title(&g_ctx1, gfx_ep, reply_ep, &req, "gfx smoke 1");

    if (fill_pattern(g_ctx1.mapped_base, GFX_W, GFX_H, g_ctx1.stride_bytes, 1) != 0) {
        puts("[test] gfx smoke paint1 failed");
        return GFX_SMOKE_E_PAINT0;
    }

    if (send_gfx(gfx_ep,
                 reply_ep,
                 req++,
                 GFX_IPC_PRESENT_WINDOW,
                 g_ctx1.window_id,
                 g_ctx1.buffer_id,
                 0,
                 0,
                 &reply) != 0 ||
        reply.status != WASMOS_ERR_NONE) {
        puts("[test] gfx smoke present1 failed");
        return GFX_SMOKE_E_PRESENT0;
    }
    if (poll_gfx_focus_event(g_ctx1.event_endpoint, g_ctx1.window_id) != 0) {
        puts("[test] gfx smoke event focus missing");
        return GFX_SMOKE_E_EVENT_FOCUS;
    }

    if (send_gfx(gfx_ep,
                 reply_ep,
                 req++,
                 GFX_IPC_RESIZE_WINDOW,
                 g_ctx1.window_id,
                 GFX_RESIZE_W,
                 GFX_RESIZE_H,
                 0,
                 &reply) != 0 ||
        reply.status != WASMOS_ERR_NONE) {
        puts("[test] gfx smoke resize failed");
        return GFX_SMOKE_E_RESIZE;
    }
    /* The surface is re-acquired at the new size rather than resized: a borrowed
     * buffer is never mutated, so a resize attaches a new one and withdraws the
     * old. raw_surface_attach does the whole exchange. */
    const int32_t alloc_rc =
        raw_surface_attach(&g_ctx1, gfx_ep, reply_ep, &req, GFX_RESIZE_W, GFX_RESIZE_H);
    if (alloc_rc != 0) {
        /* The reason, not just the fact: this failure is intermittent, so a log
         * line saying only that it happened cannot be acted on after the fact. */
        printf("[test] gfx smoke resize-alloc failed: %s\n",
               wasmos_error_code_name((wasmos_error_code_t)alloc_rc));
        return GFX_SMOKE_E_ALLOC1;
    }

    damage_offset = write_full_damage_rect(&g_ctx1, GFX_RESIZE_W, GFX_RESIZE_H);
    if (damage_offset < 0) {
        return GFX_SMOKE_E_DAMAGE;
    }

    puts("[test] gfx smoke visible start");
    for (uint32_t frame = 0; frame < GFX_FRAME_COUNT; ++frame) {
        if (fill_pattern(
                g_ctx1.mapped_base, GFX_RESIZE_W, GFX_RESIZE_H, g_ctx1.stride_bytes, frame + 2u) !=
            0) {
            puts("[test] gfx smoke paint-loop failed");
            return GFX_SMOKE_E_PAINT_LOOP;
        }
        if (send_gfx(gfx_ep,
                     reply_ep,
                     req++,
                     GFX_IPC_PRESENT_WINDOW,
                     g_ctx1.window_id,
                     g_ctx1.buffer_id,
                     1,
                     damage_offset,
                     &reply) != 0 ||
            reply.status != WASMOS_ERR_NONE) {
            puts("[test] gfx smoke present-loop failed");
            return GFX_SMOKE_E_PRESENT_LOOP;
        }
        (void)poll_gfx_events_once(g_ctx1.event_endpoint, 0);
        (void)wasmos_sched_yield();
    }
    puts("[test] gfx smoke visible done");

    /* --- win2: open + paint + present --- */
    if (raw_window_open(&g_ctx2, gfx_ep, reply_ep, &req, GFX2_W, GFX2_H) != 0) {
        puts("[test] gfx smoke create2 failed");
        return GFX_SMOKE_E_CREATE;
    }
    raw_set_title(&g_ctx2, gfx_ep, reply_ep, &req, "gfx smoke 2");

    if (fill_pattern(g_ctx2.mapped_base, GFX2_W, GFX2_H, g_ctx2.stride_bytes, 42u) != 0) {
        puts("[test] gfx smoke paint2 failed");
        return GFX_SMOKE_E_PAINT_LOOP;
    }
    if (send_gfx(gfx_ep,
                 reply_ep,
                 req++,
                 GFX_IPC_PRESENT_WINDOW,
                 g_ctx2.window_id,
                 g_ctx2.buffer_id,
                 0,
                 0,
                 &reply) != 0 ||
        reply.status != WASMOS_ERR_NONE) {
        puts("[test] gfx smoke present2 failed");
        return GFX_SMOKE_E_PRESENT_LOOP;
    }

    /* --- win3: open + paint + present --- */
    if (raw_window_open(&g_ctx3, gfx_ep, reply_ep, &req, GFX3_W, GFX3_H) != 0) {
        puts("[test] gfx smoke create3 failed");
        return GFX_SMOKE_E_CREATE;
    }
    raw_set_title(&g_ctx3, gfx_ep, reply_ep, &req, "gfx smoke 3");

    if (fill_wasmos_logo(g_ctx3.mapped_base, GFX3_W, GFX3_H, g_ctx3.stride_bytes) != 0) {
        puts("[test] gfx smoke paint3 failed");
        return GFX_SMOKE_E_PAINT_LOOP;
    }
    if (send_gfx(gfx_ep,
                 reply_ep,
                 req++,
                 GFX_IPC_PRESENT_WINDOW,
                 g_ctx3.window_id,
                 g_ctx3.buffer_id,
                 0,
                 0,
                 &reply) != 0 ||
        reply.status != WASMOS_ERR_NONE) {
        puts("[test] gfx smoke present3 failed");
        return GFX_SMOKE_E_PRESENT_LOOP;
    }

    if (start_libui_demo(proc_endpoint) != 0) {
        puts("[test] libui demo failed");
        return 33;
    }
    libui_started = 1;

    puts("[test] gfx smoke waiting close-request x3");
    int closed1 = 0;
    int closed2 = 0;
    int closed3 = 0;
    // Block on the three windows' event endpoints (plus the libui demo window)
    // rather than polling; the compositor pushes events. The timeout only bounds
    // the idle sleep.
    int32_t evsel = wasmos_ipc_select_create();
    if (evsel >= 0) {
        (void)wasmos_ipc_select_add(evsel, g_ctx1.event_endpoint);
        (void)wasmos_ipc_select_add(evsel, g_ctx2.event_endpoint);
        (void)wasmos_ipc_select_add(evsel, g_ctx3.event_endpoint);
        if (libui_started) {
            (void)wasmos_ipc_select_add(evsel, g_libui_ctx.event_endpoint);
        }
    }
    const int32_t win_eps[3] = {
        g_ctx1.event_endpoint, g_ctx2.event_endpoint, g_ctx3.event_endpoint};
    while (!closed1 || !closed2 || !closed3) {
        (void)wasmos_ipc_select_wait_timeout(evsel, 200);
        for (int wi = 0; wi < 3; ++wi) {
            gfx_reply_t ev = {0};
            while (recv_gfx_event(win_eps[wi], &ev) == 0) {
                if (ev.arg1 == GFX_EVENT_CLOSE_REQUEST) {
                    const int32_t close_id = ev.arg2;
                    puts("[test] gfx smoke event close-request");
                    if (!closed1 && close_id == g_ctx1.window_id) {
                        if (send_gfx(gfx_ep,
                                     reply_ep,
                                     req++,
                                     GFX_IPC_DESTROY_WINDOW,
                                     g_ctx1.window_id,
                                     0,
                                     0,
                                     0,
                                     &reply) != 0 ||
                            reply.status != WASMOS_ERR_NONE) {
                            puts("[test] gfx smoke destroy1 failed");
                            return GFX_SMOKE_E_DESTROY;
                        }
                        closed1 = 1;
                    } else if (!closed2 && close_id == g_ctx2.window_id) {
                        if (send_gfx(gfx_ep,
                                     reply_ep,
                                     req++,
                                     GFX_IPC_DESTROY_WINDOW,
                                     g_ctx2.window_id,
                                     0,
                                     0,
                                     0,
                                     &reply) != 0 ||
                            reply.status != WASMOS_ERR_NONE) {
                            puts("[test] gfx smoke destroy2 failed");
                            return GFX_SMOKE_E_DESTROY;
                        }
                        closed2 = 1;
                    } else if (!closed3 && close_id == g_ctx3.window_id) {
                        if (send_gfx(gfx_ep,
                                     reply_ep,
                                     req++,
                                     GFX_IPC_DESTROY_WINDOW,
                                     g_ctx3.window_id,
                                     0,
                                     0,
                                     0,
                                     &reply) != 0 ||
                            reply.status != WASMOS_ERR_NONE) {
                            puts("[test] gfx smoke destroy3 failed");
                            return GFX_SMOKE_E_DESTROY;
                        }
                        closed3 = 1;
                    }
                } else if (ev.arg1 == GFX_EVENT_KEY) {
                    /* Echo key events to serial so keyboard-delivery tests have
                     * an observable channel. This loop is the only place that
                     * can carry it: the animation phase, and with it
                     * poll_gfx_events_once, has already finished by the time a
                     * test is able to inject keys. */
                    char kmsg[96];
                    int kn = snprintf(kmsg,
                                      sizeof(kmsg),
                                      "[test] gfx smoke event key sc=%d flags=%d\n",
                                      ev.arg2,
                                      ev.arg3);
                    if (kn > 0) {
                        (void)putsn(kmsg, (size_t)kn);
                    }
                } else if (ev.arg1 == GFX_EVENT_RESIZE) {
                    const int32_t rw = (int32_t)(ev.arg3 & 0xFFFF);
                    const int32_t rh = (int32_t)((ev.arg3 >> 16) & 0xFFFF);
                    if (ev.arg2 == g_ctx1.window_id && !closed1) {
                        (void)handle_resize_realloc(gfx_ep, reply_ep, &req, &g_ctx1, rw, rh, 90u);
                    } else if (ev.arg2 == g_ctx2.window_id && !closed2) {
                        (void)handle_resize_realloc(gfx_ep, reply_ep, &req, &g_ctx2, rw, rh, 120u);
                    } else if (ev.arg2 == g_ctx3.window_id && !closed3) {
                        (void)handle_resize_realloc_logo(gfx_ep, reply_ep, &req, &g_ctx3, rw, rh);
                    }
                }
            }
        }
        if (libui_started && pump_libui_demo() != 0) {
            puts("[test] libui demo pump failed");
            return 33;
        }
    }

    if (send_gfx(gfx_ep,
                 reply_ep,
                 req++,
                 GFX_IPC_PRESENT_WINDOW,
                 g_ctx1.window_id,
                 g_ctx1.buffer_id + 1,
                 0,
                 0,
                 &reply) != 0 ||
        reply.status != WASMOS_ERR_GFX_INVALID) {
        puts("[test] gfx smoke invalid-buffer deny failed");
        return GFX_SMOKE_E_INVALID_DENY;
    }
    if (send_gfx(gfx_ep,
                 reply_ep,
                 req++,
                 GFX_IPC_RESIZE_WINDOW,
                 g_ctx1.window_id,
                 200,
                 120,
                 0,
                 &reply) != 0 ||
        reply.status != WASMOS_ERR_GFX_INVALID) {
        puts("[test] gfx smoke post-destroy deny failed");
        return GFX_SMOKE_E_POST_DESTROY;
    }

    /* Withdraw each surface, then assert the refusal: a second detach of a
     * buffer this client no longer lends must be rejected, which is what stops
     * a stale id reaching the compositor's slot table. */
    const int32_t detached[3] = {g_ctx1.buffer_id, g_ctx2.buffer_id, g_ctx3.buffer_id};
    const int32_t detach_wins[3] = {g_ctx1.window_id, g_ctx2.window_id, g_ctx3.window_id};
    for (int32_t i = 0; i < 3; ++i) {
        if (send_gfx(gfx_ep,
                     reply_ep,
                     req++,
                     GFX_IPC_DETACH_SURFACE,
                     detach_wins[i],
                     detached[i],
                     0,
                     0,
                     &reply) != 0 ||
            reply.status != WASMOS_ERR_NONE) {
            puts("[test] gfx smoke detach failed");
            return GFX_SMOKE_E_RELEASE1;
        }
    }
    for (int32_t i = 0; i < 3; ++i) {
        if (send_gfx(gfx_ep,
                     reply_ep,
                     req++,
                     GFX_IPC_DETACH_SURFACE,
                     detach_wins[i],
                     detached[i],
                     0,
                     0,
                     &reply) != 0 ||
            reply.status != WASMOS_ERR_GFX_INVALID) {
            puts("[test] gfx smoke detach deny failed");
            return GFX_SMOKE_E_RELEASE2;
        }
    }

    puts("[test] gfx smoke app ok");
    puts("[test] gfx smoke main done");
    if (libui_started)
        stop_libui_demo();
    return 0;
}
